#include "https.h"
#include "native_hls.h"
#include "log.h"
#include "power_state.h"
#include <stdlib.h>
#include <stdatomic.h>
#include "diagnostics.h"
#include "psp_net.h"

#include <errno.h>
#include <arpa/inet.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <pspkernel.h>
#include <pspnet_apctl.h>
#include <pspnet_inet.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/asn1.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>

#if !defined(MBEDTLS_HAVE_TIME_DATE) || !defined(MBEDTLS_SSL_PROTO_TLS1_2)
#error Hikari requires mbedTLS with X.509 date checks and TLS 1.2
#endif
#if defined(MBEDTLS_PLATFORM_TIME_ALT) || defined(MBEDTLS_PLATFORM_TIME_MACRO)
#error Hikari expects this mbedTLS build to call the wrapped time() directly
#endif

#define API_HOST "api-s.anixsekai.com"

enum { TLS_TIMEOUT_US = 20000000, HTTP_TIMEOUT_US = 60000000, ASSET_TIMEOUT_US = 8000000 };

extern const char hikari_api_ca_pem[], hikari_media_ca_pem[];

typedef struct {
    int fd;
    atomic_int cancelled;
    int (*interrupt)(void *);
    void *interrupt_context;
    int media, peer_eof;
    uint64_t deadline_us, request_deadline_us;
    mbedtls_ssl_context ssl;
} Connection;

static int interrupted(Connection *connection)
{
    if (power_state_exit_requested() || power_state_network_changed()) return 1;
    if (!atomic_load(&connection->cancelled) && connection->interrupt &&
        connection->interrupt(connection->interrupt_context)) atomic_store(&connection->cancelled, 1);
    return atomic_load(&connection->cancelled);
}

static int request_timed_out(const Connection *connection)
{
    return connection->request_deadline_us &&
        (uint64_t)sceKernelGetSystemTimeWide() >= connection->request_deadline_us;
}

static int interrupt_connection(void *context)
{
    Connection *connection = context;
    return interrupted(connection) || request_timed_out(connection);
}

static uint64_t io_deadline(const Connection *connection)
{
    uint64_t deadline = connection->deadline_us;
    if (connection->request_deadline_us && connection->request_deadline_us < deadline)
        deadline = connection->request_deadline_us;
    return deadline;
}

static int send_data(void *context, const unsigned char *buffer, size_t length)
{
    Connection *connection = context;
    if (request_timed_out(connection)) return MBEDTLS_ERR_SSL_TIMEOUT;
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
    if (request_timed_out(connection)) return MBEDTLS_ERR_SSL_TIMEOUT;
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
    int rc;
    do {
        if (interrupted(connection)) {
            *result = MBEDTLS_ERR_NET_POLL_FAILED;
            return 0;
        }
        uint64_t deadline = io_deadline(connection);
        uint64_t now = sceKernelGetSystemTimeWide();
        if (now >= deadline) {
            *result = MBEDTLS_ERR_SSL_TIMEOUT;
            return 0;
        }
        uint64_t until = now + 100000;
        if (until > deadline) until = deadline;
        rc = psp_net_wait(connection->fd,
                          *result == MBEDTLS_ERR_SSL_WANT_READ ? SCE_NET_INET_POLLIN : SCE_NET_INET_POLLOUT, until);
    } while (rc == -ETIMEDOUT && (uint64_t)sceKernelGetSystemTimeWide() < io_deadline(connection));
    if (rc == 0)
        return 1;
    *result = rc == -ETIMEDOUT ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_NET_POLL_FAILED;
    return 0;
}

static int read_https(void *context, unsigned char *buffer, size_t capacity)
{
    Connection *connection = context;
    int rc;
    /* Media transfers use an inactivity limit. Hub control requests retain
       their total budget across connection setup, writes and partial reads. */
    if (connection->media && !connection->request_deadline_us)
        connection->deadline_us = sceKernelGetSystemTimeWide() + ASSET_TIMEOUT_US;
    do {
        if (interrupted(connection)) return MBEDTLS_ERR_NET_POLL_FAILED;
        if ((uint64_t)sceKernelGetSystemTimeWide() >= io_deadline(connection))
            return MBEDTLS_ERR_SSL_TIMEOUT;
        rc = mbedtls_ssl_read(&connection->ssl, buffer, capacity);
    } while (retry_io(connection, &rc));
    if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
        connection->peer_eof = 1;
        return 0;
    }
    return rc;
}

enum { IMAGE = API_JSON + 1, PROVIDER_PAGE };

struct MediaConnection {
    Connection connection;
    mbedtls_ssl_config config;
    mbedtls_x509_crt ca;
    mbedtls_ctr_drbg_context drbg;
    char host[256];
    const char *hub_host, *hub_ca;
    int public_hub, discover_hub;
    struct in_addr public_ip;
    char hub_pin[65];
    char viewer[33];
};

enum { API_IDLE_US = 30000000, API_LIFETIME_US = 120000000, API_REQUEST_LIMIT = 32 };
static MediaConnection api_session = { .connection.fd = -1 };
static uint64_t api_opened_us, api_last_used_us;
static unsigned int api_requests;

static int hub_fingerprint(const mbedtls_x509_crt *certificate, char hex[65])
{
    unsigned char digest[32];
    if (mbedtls_sha256_ret(certificate->raw.p, certificate->raw.len, digest, 0)) return -1;
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    return 0;
}

static int verify_hub(void *context, mbedtls_x509_crt *certificate, int depth, uint32_t *flags)
{
    const MediaConnection *media = context;
    if (depth) return 0;
    char actual[65];
    if (hub_fingerprint(certificate, actual) || (!media->discover_hub && strcmp(actual, media->hub_pin)) ||
        (media->discover_hub && (certificate->next || certificate->issuer_raw.len != certificate->subject_raw.len ||
         memcmp(certificate->issuer_raw.p, certificate->subject_raw.p, certificate->issuer_raw.len)))) {
        *flags |= MBEDTLS_X509_BADCERT_NOT_TRUSTED;
        return 0;
    }
    /* LAN discovery checks the private address; later connections require its saved certificate. */
    *flags &= ~MBEDTLS_X509_BADCERT_NOT_TRUSTED;
    if (!media->discover_hub) *flags &= ~MBEDTLS_X509_BADCERT_CN_MISMATCH;
    return 0;
}

static int verify_public_ip(void *context, mbedtls_x509_crt *certificate, int depth, uint32_t *flags)
{
    const struct in_addr *address = context;
    if (depth) return 0;
    /* mbedTLS 2.28 validates DNS names but does not match the iPAddress SAN. */
    for (const mbedtls_x509_sequence *san = &certificate->subject_alt_names; san; san = san->next) {
        if (san->buf.tag == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_IP_ADDRESS) &&
            san->buf.len == sizeof(address->s_addr) && !memcmp(san->buf.p, &address->s_addr, san->buf.len)) {
            *flags &= ~MBEDTLS_X509_BADCERT_CN_MISMATCH;
            return 0;
        }
    }
    *flags |= MBEDTLS_X509_BADCERT_CN_MISMATCH;
    return 0;
}

static void disconnect(MediaConnection *session)
{
    if (session->connection.fd < 0) return;
    sceNetInetClose(session->connection.fd);
    mbedtls_ssl_free(&session->connection.ssl);
    mbedtls_ssl_config_free(&session->config);
    mbedtls_x509_crt_free(&session->ca);
    mbedtls_ctr_drbg_free(&session->drbg);
    session->connection.fd = -1;
    session->host[0] = 0;
}

void https_api_close(void)
{
    disconnect(&api_session);
    api_requests = 0;
}

void https_api_interrupt_with(int (*interrupt)(void *), void *context)
{
    api_session.connection.interrupt = interrupt;
    api_session.connection.interrupt_context = context;
    atomic_store(&api_session.connection.cancelled, 0);
}

void https_api_maintain(void)
{
    if (api_session.connection.fd < 0) return;
    uint64_t now = sceKernelGetSystemTimeWide();
    int state;
    if (now - api_last_used_us >= API_IDLE_US || now - api_opened_us >= API_LIFETIME_US ||
        sceNetApctlGetState(&state) < 0 || state != PSP_NET_APCTL_STATE_GOT_IP)
        https_api_close();
}

static void close_stale_api(void)
{
    https_api_maintain();
    if (api_session.connection.fd < 0) return;
    SceNetInetPollfd socket = { .fd = api_session.connection.fd, .events = SCE_NET_INET_POLLIN };
    /* No response should be pending between requests. Readability can also mean EOF. */
    if (mbedtls_ssl_check_pending(&api_session.connection.ssl) || sceNetInetPoll(&socket, 1, 0) != 0)
        https_api_close();
}

static int connect_tls(MediaConnection *session, const char *host, int timeout,
                       char *diagnostic, size_t diagnostic_size)
{
    struct in_addr address;
    int numeric = session->hub_host && inet_aton(host, &address);
    int rc = 0;
    if (!numeric) rc = session->hub_host && !session->public_hub ? -EINVAL : psp_net_resolve(host, &address);
    if (rc < 0) {
        snprintf(diagnostic, diagnostic_size, "Host resolution failed: 0x%08X", (unsigned int)rc);
        return rc;
    }
    session->connection.fd = psp_net_connect(address, session->hub_host && !session->public_hub ? 8443 : 443,
                                              interrupt_connection, &session->connection);
    if (session->connection.fd < 0) {
        snprintf(diagnostic, diagnostic_size, "TCP connect failed: %d", session->connection.fd);
        return session->connection.fd;
    }

    mbedtls_ssl_init(&session->connection.ssl);
    mbedtls_ssl_config_init(&session->config);
    mbedtls_x509_crt_init(&session->ca);
    mbedtls_ctr_drbg_init(&session->drbg);

    const char *phase = "TLS KIRK seed";
    rc = mbedtls_ctr_drbg_seed(&session->drbg, psp_net_entropy, NULL, NULL, 0);
    if (rc != 0)
        goto tls_error;
    phase = "TLS trust store";
    const char *ca = session->hub_host && !session->public_hub ? session->hub_ca : hikari_api_ca_pem;
    if (ca) {
        rc = mbedtls_x509_crt_parse(&session->ca, (const unsigned char *)ca, strlen(ca) + 1);
        if (rc != 0) goto tls_error;
        if (session->hub_host && !session->public_hub && !session->hub_pin[0]) {
            rc = hub_fingerprint(&session->ca, session->hub_pin);
            if (rc) goto tls_error;
        }
    }

    if (session->connection.media && (!session->hub_host || session->public_hub)) {
        hikari_log("Video TLS host: %s", host);
        rc = mbedtls_x509_crt_parse(&session->ca, (const unsigned char *)hikari_media_ca_pem,
                                   strlen(hikari_media_ca_pem) + 1);
        if (rc) goto tls_error;
    }
    phase = "TLS setup";
    rc = mbedtls_ssl_config_defaults(&session->config, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0)
        goto tls_error;
    mbedtls_ssl_conf_min_version(&session->config, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
    mbedtls_ssl_conf_authmode(&session->config, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&session->config, &session->ca, NULL);
    if (session->hub_host && !session->public_hub) mbedtls_ssl_conf_verify(&session->config, verify_hub, session);
    else if (session->public_hub && numeric) {
        session->public_ip = address;
        mbedtls_ssl_conf_verify(&session->config, verify_public_ip, &session->public_ip);
    }
    mbedtls_ssl_conf_rng(&session->config, mbedtls_ctr_drbg_random, &session->drbg);
    rc = mbedtls_ssl_setup(&session->connection.ssl, &session->config);
    if (rc == 0)
        rc = mbedtls_ssl_set_hostname(&session->connection.ssl, host);
    if (rc != 0)
        goto tls_error;
    mbedtls_ssl_set_bio(&session->connection.ssl, &session->connection, send_data, receive_data, NULL);
    diagnostics_sample_heap();

    phase = "TLS handshake";
    session->connection.deadline_us = sceKernelGetSystemTimeWide() + (timeout);
    do {
        rc = mbedtls_ssl_handshake(&session->connection.ssl);
    } while (retry_io(&session->connection, &rc));
    if (rc != 0) {
        if (session->connection.media) hikari_log("Video TLS state=%d", session->connection.ssl.state);
        if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
            uint32_t flags = mbedtls_ssl_get_verify_result(&session->connection.ssl);
            snprintf(diagnostic, diagnostic_size, "TLS certificate rejected (flags 0x%08X)",
                     (unsigned int)flags);
            return rc;
        }
        goto tls_error;
    }

    return 0;
tls_error: {
        char details[96];
        mbedtls_strerror(rc, details, sizeof(details));
        snprintf(diagnostic, diagnostic_size, "%s: %s", phase, details);
        if (rc >= 0)
            rc = -EIO;
    }
    return rc;
}

static int write_request(Connection *connection, const char *request, size_t request_length)
{
    int rc;
    size_t offset = 0;
    while (offset < (size_t)request_length) {
        do {
            if (interrupted(connection)) return MBEDTLS_ERR_NET_POLL_FAILED;
            if ((uint64_t)sceKernelGetSystemTimeWide() >= io_deadline(connection))
                return MBEDTLS_ERR_SSL_TIMEOUT;
            rc = mbedtls_ssl_write(&connection->ssl, (const unsigned char *)request + offset,
                                   (size_t)request_length - offset);
        } while (retry_io(connection, &rc));
        if (rc <= 0)
            return rc < 0 ? rc : -EIO;
        offset += (size_t)rc;
    }

    return 0;
}

static int request_https(const char *host, const char *path, const char *form, int kind,
                         HttpResponse *response, char *body, size_t capacity,
                         char *diagnostic, size_t diagnostic_size, int (*interrupt)(void *), void *context)
{
    *response = (HttpResponse){0};

    int api = kind < IMAGE;
    MediaConnection asset = { .connection = { .fd = -1, .interrupt = interrupt, .interrupt_context = context } };
    MediaConnection *session = api ? &api_session : &asset;
    Connection *connection = &session->connection;
    char request[4096];
    const char *phase = "HTTPS request write";
    char content_headers[128] = "";
    size_t form_length = form != NULL ? strlen(form) : 0;
    if (form != NULL)
        snprintf(content_headers, sizeof(content_headers),
                  "Content-Type: %s\r\nContent-Length: %zu\r\n%s",
                  kind == API_FORM || kind == API_READ ? "application/x-www-form-urlencoded" : "application/json",
                  form_length, kind == API_SEARCH_JSON ? "API-Version: v2\r\n" : "");
    int request_length = snprintf(request, sizeof(request),
         "%s %s HTTP/1.1\r\nHost: %s\r\nAccept: %s\r\n"
         "Accept-Encoding: identity\r\nUser-Agent: Hikari/" HIKARI_VERSION " (PSP)\r\n"
         "Connection: %s\r\n%s\r\n%s", form != NULL ? "POST" : "GET", path,
          host, kind == IMAGE ? "image/jpeg" : kind == PROVIDER_PAGE ? "text/html" : "application/json",
          api ? "keep-alive" : "close", content_headers, form != NULL ? form : "");
    if (request_length < 0 || (size_t)request_length >= sizeof(request)) {
        snprintf(diagnostic, diagnostic_size, "HTTPS request exceeds size limit");
        mbedtls_platform_zeroize(request, sizeof(request));
        return -E2BIG;
    }

    uint64_t started = sceKernelGetSystemTimeWide();
    if (api) close_stale_api();
    int reused = connection->fd >= 0;
    int retried = 0;
    int timeout = api ? HTTP_TIMEOUT_US : ASSET_TIMEOUT_US;
    int rc;
    for (;;) {
        if (interrupted(connection)) {
            snprintf(diagnostic, diagnostic_size, "HTTPS request cancelled");
            rc = -ECANCELED;
            break;
        }
        if (connection->fd < 0) {
            rc = connect_tls(session, host, api ? TLS_TIMEOUT_US : ASSET_TIMEOUT_US,
                             diagnostic, diagnostic_size);
            if (rc) break;
            if (api) api_opened_us = sceKernelGetSystemTimeWide();
        }
        connection->peer_eof = 0;
        connection->deadline_us = sceKernelGetSystemTimeWide() + timeout;
        rc = interrupted(connection) ? MBEDTLS_ERR_NET_POLL_FAILED :
             write_request(connection, request, request_length);
        const char *message = NULL;
        if (!rc) {
            phase = "HTTPS response read";
            connection->deadline_us = sceKernelGetSystemTimeWide() + timeout;
            message = http_read_response(read_https, connection, response, body, capacity, &rc);
        }
        if (reused && !retried && kind == API_READ && !form && !response->status && !interrupted(connection) &&
            (rc < 0 || connection->peer_eof)) {
            https_api_close();
            retried = 1;
            phase = "HTTPS request write";
            continue;
        }
        if (rc < 0) {
            char details[96];
            mbedtls_strerror(rc, details, sizeof(details));
            snprintf(diagnostic, diagnostic_size, "%s: %s", phase, details);
        } else if (message) {
            snprintf(diagnostic, diagnostic_size, "%s", message);
            rc = -EPROTO;
        } else diagnostic[0] = '\0';
        break;
    }
    diagnostics_sample_heap();
    mbedtls_platform_zeroize(request, sizeof(request));
    if (api) {
        api_last_used_us = sceKernelGetSystemTimeWide();
        hikari_log("API HTTPS: %s, %u ms", retried ? "reconnected" : reused ? "reused" : "new",
                   (unsigned int)((api_last_used_us - started) / 1000));
        if (rc || !response->reusable || ++api_requests >= API_REQUEST_LIMIT) https_api_close();
    } else disconnect(session);
    return rc;
}

int https_api_request(ApiRequest kind, const char *path, const char *form, HttpResponse *response,
                      char *body, size_t capacity, char *diagnostic, size_t diagnostic_size)
{
    return request_https(API_HOST, path, form, kind, response, body, capacity, diagnostic, diagnostic_size, NULL, NULL);
}

int https_image_request(const char *url, HttpResponse *response, char *body, size_t capacity,
                         char *diagnostic, size_t diagnostic_size, int (*interrupt)(void *), void *context)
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
            return request_https(hosts[i], path, NULL, IMAGE, response, body, capacity,
                                 diagnostic, diagnostic_size, interrupt, context);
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
                          response, body, capacity, diagnostic, diagnostic_size, NULL, NULL);
}

MediaConnection *https_media_create(void)
{
    MediaConnection *media = calloc(1, sizeof(*media));
    if (media) { media->connection.fd = -1; media->connection.media = 1; }
    return media;
}

MediaConnection *https_media_create_hub(const char *host, const char *certificate, const char *fingerprint, int public_tls)
{
    MediaConnection *media = https_media_create();
    if (media) {
        media->hub_host = host;
        media->hub_ca = certificate;
        media->public_hub = public_tls;
        if (fingerprint) snprintf(media->hub_pin, sizeof(media->hub_pin), "%s", fingerprint);
    }
    return media;
}

static int hub_post(MediaConnection *media, const char *path, const char *key, const char *body, HttpSink sink,
                    void *context, size_t limit, HttpResponse *response, int timeout)
{
    char diagnostic[160], request[1024], authorization[96] = "", viewer[56] = "";
    *response = (HttpResponse){0};
    disconnect(media);
    int rc = -1;
    uint64_t deadline = sceKernelGetSystemTimeWide() + timeout;
    media->connection.request_deadline_us = deadline;
    if (interrupted(&media->connection)) goto done;
    if (connect_tls(media, media->hub_host, timeout, diagnostic, sizeof(diagnostic))) {
        hikari_log("Home hub TLS: %s", diagnostic);
        disconnect(media);
        goto done;
    }
    if (key && *key) snprintf(authorization, sizeof(authorization), "Authorization: Bearer %s\r\n", key);
    if (media->viewer[0]) snprintf(viewer, sizeof(viewer), "X-Hikari-Viewer: %s\r\n", media->viewer);
    int n = snprintf(request, sizeof(request), "POST %s HTTP/1.1\r\nHost: %s%s\r\n"
                     "%s%sContent-Type: text/plain\r\n"
                     "Content-Length: %u\r\nConnection: close\r\n\r\n%s",
                     path, media->hub_host, media->public_hub ? "" : ":8443", authorization, viewer, (unsigned)strlen(body), body);
    int io = 0;
    media->connection.deadline_us = deadline;
    if (n > 0 && n < (int)sizeof(request) && !write_request(&media->connection, request, n) &&
        !http_stream_response(read_https, &media->connection, response, sink, context, limit, NULL, &io) &&
        response->status == 200 && (uint64_t)sceKernelGetSystemTimeWide() < deadline) rc = 0;
    if (rc) hikari_log("Home hub request failed: HTTP %d", response->status);
done:
    media->connection.request_deadline_us = 0;
    mbedtls_platform_zeroize(request, sizeof(request));
    mbedtls_platform_zeroize(authorization, sizeof(authorization));
    return rc;
}

int https_hub_submit(MediaConnection *media, const char *key, const char *source, HttpSink sink,
                     void *context, size_t limit, HttpResponse *response, char viewer[33])
{
    unsigned char random[16];
    if (psp_net_entropy(NULL, random, sizeof(random))) return -1;
    for (size_t i = 0; i < sizeof(random); ++i) snprintf(viewer + i * 2, 3, "%02x", random[i]);
    memcpy(media->viewer, viewer, 33);
    int rc = hub_post(media, "/jobs", key, source, sink, context, limit, response, ASSET_TIMEOUT_US);
    disconnect(media);
    return rc;
}

void https_hub_release(MediaConnection *media, const char *key, const char *playlist, const char viewer[33])
{
    char path[64];
    snprintf(path, sizeof(path), "%.38s/cancel", playlist);
    memcpy(media->viewer, viewer, 33);
    atomic_store(&media->connection.cancelled, 0);
    https_media_set_interrupt(media, NULL, NULL);
    HttpResponse response;
    hub_post(media, path, key, "", NULL, NULL, 0, &response, 1000000);
    disconnect(media);
}

static int collect_pairing(void *context, const unsigned char *bytes, size_t length)
{
    char **cursor = context;
    memcpy(*cursor, bytes, length);
    *cursor += length;
    return 0;
}

int https_hub_pair(const char *host, int public_tls, const char *credential, char key[65], char fingerprint[65])
{
    MediaConnection *media = https_media_create_hub(host, NULL, NULL, public_tls);
    if (!media) return -1;
    media->discover_hub = !public_tls;
    char output[65], *cursor = output;
    HttpResponse response;
    int full_key = strlen(credential) == 64;
    int code = !full_key && *credential;
    int rc = hub_post(media, code ? "/pair" : "/check", full_key ? credential : NULL,
                      code ? credential : "", collect_pairing, &cursor, sizeof(output) - 1, &response, ASSET_TIMEOUT_US);
    if (!rc) {
        *cursor = 0;
        if (code) {
            if (response.length != 64 || strspn(output, "0123456789abcdef") != 64) rc = -1;
            else memcpy(key, output, 65);
        } else if (response.length != sizeof("hikari-hub") - 1 || memcmp(output, "hikari-hub", sizeof("hikari-hub") - 1)) rc = -1;
        else if (full_key) memcpy(key, credential, 65);
        if (!rc && !public_tls) {
            const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&media->connection.ssl);
            rc = peer ? hub_fingerprint(peer, fingerprint) : -1;
        }
    }
    mbedtls_platform_zeroize(output, sizeof(output));
    https_media_destroy(media);
    return rc;
}

void https_media_cancel(MediaConnection *media)
{
    atomic_store(&media->connection.cancelled, 1);
}

void https_media_set_interrupt(MediaConnection *media, int (*interrupt)(void *), void *context)
{
    media->connection.interrupt = interrupt;
    media->connection.interrupt_context = context;
}

void https_media_destroy(MediaConnection *media)
{
    if (!media) return;
    disconnect(media);
    free(media);
}

int https_media_get(MediaConnection *media, char *url, HttpSink sink, void *context, size_t limit,
                    const HttpRange *range, HttpResponse *response)
{
    char diagnostic[160], host[256], request[1024], range_header[80] = "";
    *response = (HttpResponse){0};
    if (range && range->end == ULLONG_MAX)
        snprintf(range_header, sizeof(range_header), "Range: bytes=%llu-\r\n", range->start);
    else if (range)
        snprintf(range_header, sizeof(range_header), "Range: bytes=%llu-%llu\r\n", range->start, range->end);
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (interrupted(&media->connection)) return -1;
        if (!playback_url_valid(url) || strchr(url, '#')) return -1;
        const char *path = strchr(url + 8, '/');
        size_t length = path - url - 8;
        if (length >= sizeof(host)) return -1;
        memcpy(host, url + 8, length);
        host[length] = 0;
        if (media->hub_host && strcmp(media->hub_host, host)) return -1;
        if (strcmp(host, media->host)) disconnect(media);
        int reuse = media->connection.fd >= 0;
        if (!reuse) {
            if (connect_tls(media, host, TLS_TIMEOUT_US, diagnostic, sizeof(diagnostic))) {
                hikari_log("Video TLS: %s", diagnostic);
                disconnect(media);
                if (!attempt) continue;
                return -1;
            }
            strcpy(media->host, host);
        }
        int n = snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: %s%s\r\n"
                         "User-Agent: Hikari/" HIKARI_VERSION " (PSP)\r\nAccept: */*\r\nAccept-Encoding: identity\r\n"
                         "Connection: keep-alive\r\n%s%s\r\n", path, host,
                         media->hub_host && !media->public_hub ? ":8443" : "", range_header,
                         media->hub_host ? "X-Hikari-Progressive: 1\r\n" : "");
        if (n < 0 || n >= (int)sizeof(request)) return -1;
        media->connection.deadline_us = sceKernelGetSystemTimeWide() + HTTP_TIMEOUT_US;
        *response = (HttpResponse){0};
        int rc = write_request(&media->connection, request, n);
        const char *error = rc ? "write" : http_stream_response(read_https, &media->connection, response,
                                                                sink, context, limit, range, &rc);
        if (!response->reusable) disconnect(media);
        if (error) {
            if (reuse && !response->status) continue;
            hikari_log("Video HTTP: %s (%d)", error, rc);
            return -1;
        }
        if (response->status == (range ? 206 : 200)) return 0;
        if (response->status < 300 || response->status >= 400 || !response->location[0]) {
            if (!media->hub_host || response->status != 503) hikari_log("Video HTTP status %d", response->status);
            return -1;
        }
        char redirected[VIDEO_URL_SIZE];
        if (media_resolve(url, response->location, redirected)) return -1;
        strcpy(url, redirected);
    }
    return -1;
}
