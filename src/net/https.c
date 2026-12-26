#include "https.h"
#include "diagnostics.h"
#include "psp_net.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <pspkernel.h>
#include <pspnet_inet.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/ssl.h>

#if !defined(MBEDTLS_HAVE_TIME_DATE) || !defined(MBEDTLS_SSL_PROTO_TLS1_2)
#error Hikari requires mbedTLS with X.509 date checks and TLS 1.2
#endif
#if defined(MBEDTLS_PLATFORM_TIME_ALT) || defined(MBEDTLS_PLATFORM_TIME_MACRO)
#error Hikari expects this mbedTLS build to call the wrapped time() directly
#endif

#define API_HOST "api-s.anixsekai.com"

enum { TLS_TIMEOUT_US = 20000000, HTTP_TIMEOUT_US = 60000000, ASSET_TIMEOUT_US = 8000000 };

extern const char hikari_api_ca_pem[];

typedef struct {
    int fd;
    uint64_t deadline_us;
    mbedtls_ssl_context ssl;
} Connection;

static int send_data(void *context, const unsigned char *buffer, size_t length)
{
    Connection *connection = context;
    int rc = (int)sceNetInetSend(connection->fd, buffer, length, 0);
    if (rc > 0)
        return rc;
    if (rc < 0) {
        int error = sceNetInetGetErrno();
        if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR)
            return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

static int receive_data(void *context, unsigned char *buffer, size_t length)
{
    Connection *connection = context;
    int rc = (int)sceNetInetRecv(connection->fd, buffer, length, 0);
    if (rc >= 0)
        return rc;
    int error = sceNetInetGetErrno();
    if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR)
        return MBEDTLS_ERR_SSL_WANT_READ;
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

/* Positive: retry the same mbedTLS operation. Zero: operation finished. */
static int retry_io(Connection *connection, int *result)
{
    if (*result != MBEDTLS_ERR_SSL_WANT_READ && *result != MBEDTLS_ERR_SSL_WANT_WRITE)
        return 0;
    int rc = psp_net_wait(connection->fd,
                          *result == MBEDTLS_ERR_SSL_WANT_READ ? SCE_NET_INET_POLLIN : SCE_NET_INET_POLLOUT,
                          connection->deadline_us);
    if (rc == 0)
        return 1;
    *result = rc == -ETIMEDOUT ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_NET_POLL_FAILED;
    return 0;
}

static int read_https(void *context, unsigned char *buffer, size_t capacity)
{
    Connection *connection = context;
    int rc;
    do {
        if ((uint64_t)sceKernelGetSystemTimeWide() >= connection->deadline_us)
            return MBEDTLS_ERR_SSL_TIMEOUT;
        rc = mbedtls_ssl_read(&connection->ssl, buffer, capacity);
    } while (retry_io(connection, &rc));
    return rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ? 0 : rc;
}

enum { FORM, JSON, SEARCH_JSON, IMAGE, PROVIDER_PAGE };

static int request_https(const char *host, const char *path, const char *form, int kind,
                         HttpResponse *response, char *body, size_t capacity,
                         char *diagnostic, size_t diagnostic_size)
{
    *response = (HttpResponse){0};

    struct in_addr address;
    int rc = psp_net_resolve(host, &address);
    if (rc < 0) {
        snprintf(diagnostic, diagnostic_size, "API DNS failed: 0x%08X", (unsigned int)rc);
        return rc;
    }
    Connection connection = { .fd = psp_net_connect(address, 443) };
    if (connection.fd < 0) {
        snprintf(diagnostic, diagnostic_size, "API TCP connect failed: %d", connection.fd);
        return connection.fd;
    }

    mbedtls_ssl_config config;
    mbedtls_x509_crt ca;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_ssl_init(&connection.ssl);
    mbedtls_ssl_config_init(&config);
    mbedtls_x509_crt_init(&ca);
    mbedtls_ctr_drbg_init(&drbg);
    char request[4096];

    const char *phase = "TLS KIRK seed";
    rc = mbedtls_ctr_drbg_seed(&drbg, psp_net_entropy, NULL, NULL, 0);
    if (rc != 0)
        goto tls_error;
    phase = "TLS trust store";
    rc = mbedtls_x509_crt_parse(&ca, (const unsigned char *)hikari_api_ca_pem,
                                strlen(hikari_api_ca_pem) + 1);
    if (rc != 0)
        goto tls_error;

    phase = "TLS setup";
    rc = mbedtls_ssl_config_defaults(&config, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0)
        goto tls_error;
    mbedtls_ssl_conf_min_version(&config, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
    mbedtls_ssl_conf_authmode(&config, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&config, &ca, NULL);
    mbedtls_ssl_conf_rng(&config, mbedtls_ctr_drbg_random, &drbg);
    rc = mbedtls_ssl_setup(&connection.ssl, &config);
    if (rc == 0)
        rc = mbedtls_ssl_set_hostname(&connection.ssl, host);
    if (rc != 0)
        goto tls_error;
    mbedtls_ssl_set_bio(&connection.ssl, &connection, send_data, receive_data, NULL);
    diagnostics_sample_heap();

    phase = "TLS handshake";
    connection.deadline_us = sceKernelGetSystemTimeWide() + (kind >= IMAGE ? ASSET_TIMEOUT_US : TLS_TIMEOUT_US);
    do {
        rc = mbedtls_ssl_handshake(&connection.ssl);
    } while (retry_io(&connection, &rc));
    if (rc != 0) {
        if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
            uint32_t flags = mbedtls_ssl_get_verify_result(&connection.ssl);
            snprintf(diagnostic, diagnostic_size, "TLS certificate rejected (flags 0x%08X)",
                     (unsigned int)flags);
            goto done;
        }
        goto tls_error;
    }

    phase = "HTTPS request write";
    char content_headers[128] = "";
    size_t form_length = form != NULL ? strlen(form) : 0;
    if (form != NULL)
        snprintf(content_headers, sizeof(content_headers),
                  "Content-Type: %s\r\nContent-Length: %zu\r\n%s",
                  kind == FORM ? "application/x-www-form-urlencoded" : "application/json", form_length,
                  kind == SEARCH_JSON ? "API-Version: v2\r\n" : "");
    int request_length = snprintf(request, sizeof(request),
         "%s %s HTTP/1.1\r\nHost: %s\r\nAccept: %s\r\n"
         "Accept-Encoding: identity\r\nUser-Agent: Hikari/0.3.0 (PSP)\r\n"
        "Connection: close\r\n%s\r\n%s", form != NULL ? "POST" : "GET", path,
          host, kind == IMAGE ? "image/jpeg" : kind == PROVIDER_PAGE ? "text/html" : "application/json",
          content_headers, form != NULL ? form : "");
    if (request_length < 0 || (size_t)request_length >= sizeof(request)) {
        snprintf(diagnostic, diagnostic_size, "HTTPS request exceeds size limit");
        rc = -E2BIG;
        goto done;
    }
    connection.deadline_us = sceKernelGetSystemTimeWide() + (kind >= IMAGE ? ASSET_TIMEOUT_US : HTTP_TIMEOUT_US);
    size_t offset = 0;
    while (offset < (size_t)request_length) {
        do {
            rc = mbedtls_ssl_write(&connection.ssl, (const unsigned char *)request + offset,
                                   (size_t)request_length - offset);
        } while (retry_io(&connection, &rc));
        if (rc <= 0)
            goto tls_error;
        offset += (size_t)rc;
    }

    phase = "HTTPS response read";
    connection.deadline_us = sceKernelGetSystemTimeWide() + (kind >= IMAGE ? ASSET_TIMEOUT_US : HTTP_TIMEOUT_US);
    const char *message = http_read_response(read_https, &connection, response, body, capacity, &rc);
    if (rc < 0)
        goto tls_error;
    if (message != NULL) {
        snprintf(diagnostic, diagnostic_size, "%s", message);
        rc = -EPROTO;
        goto done;
    }
    diagnostic[0] = '\0';
    goto done;

tls_error: {
        char details[96];
        mbedtls_strerror(rc, details, sizeof(details));
        snprintf(diagnostic, diagnostic_size, "%s: %s", phase, details);
        if (rc >= 0)
            rc = -EIO;
    }
done:
    diagnostics_sample_heap();
    mbedtls_platform_zeroize(request, sizeof(request));
    sceNetInetClose(connection.fd);
    mbedtls_ssl_free(&connection.ssl);
    mbedtls_ssl_config_free(&config);
    mbedtls_x509_crt_free(&ca);
    mbedtls_ctr_drbg_free(&drbg);
    return rc;
}

int https_api_request(const char *path, const char *form, HttpResponse *response,
                      char *body, size_t capacity, char *diagnostic, size_t diagnostic_size)
{
    return request_https(API_HOST, path, form, FORM, response, body, capacity, diagnostic, diagnostic_size);
}

int https_api_search(const char *path, const char *json, HttpResponse *response,
                     char *body, size_t capacity, char *diagnostic, size_t diagnostic_size)
{
    return request_https(API_HOST, path, json, SEARCH_JSON, response, body, capacity, diagnostic, diagnostic_size);
}

int https_api_post(const char *path, const char *json, HttpResponse *response,
                   char *body, size_t capacity, char *diagnostic, size_t diagnostic_size)
{
    return request_https(API_HOST, path, json, JSON, response, body, capacity, diagnostic, diagnostic_size);
}

int https_image_request(const char *url, HttpResponse *response, char *body, size_t capacity,
                        char *diagnostic, size_t diagnostic_size)
{
    static const char *const hosts[] = { "s.anixmirai.com", "s3.anixmirai.com" };
    *response = (HttpResponse){0};
    if (strncmp(url, "https://", 8) == 0) {
        const char *authority = url + 8;
        for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
            size_t length = strlen(hosts[i]);
            if (strncmp(authority, hosts[i], length) != 0 || authority[length] != '/') continue;
            const char *path = authority + length;
            if (strlen(path) > 1024 || strcspn(path, "\r\n\t #\\") != strlen(path)) break;
            return request_https(hosts[i], path, NULL, IMAGE, response, body, capacity, diagnostic, diagnostic_size);
        }
    }
    snprintf(diagnostic, diagnostic_size, "Unsupported image host or URL");
    return -EINVAL;
}

int https_libria_page(const char *url, HttpResponse *response, char *body, size_t capacity,
                      char *diagnostic, size_t diagnostic_size)
{
    static const char host[] = "anixart.libria.fun";
    static const char prefix[] = "https://anixart.libria.fun/public/iframe.php?";
    *response = (HttpResponse){0};
    if (strncmp(url, prefix, sizeof(prefix) - 1) || strpbrk(url, "\r\n\t #\\")) {
        snprintf(diagnostic, diagnostic_size, "Unsupported provider URL");
        return -EINVAL;
    }
    return request_https(host, url + 8 + sizeof(host) - 1, NULL, PROVIDER_PAGE,
                         response, body, capacity, diagnostic, diagnostic_size);
}
