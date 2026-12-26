#include "playback.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

int playback_url_valid(const char *url)
{
    if (strncmp(url, "https://", 8) || strlen(url) >= VIDEO_URL_SIZE) return 0;
    const char *host = url + 8;
    const char *path = strchr(host, '/');
    if (!path || path == host) return 0;
    for (const char *p = host; p < path; ++p)
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-') return 0;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
        if (*p <= ' ' || *p >= 127 || strchr("\"'<>\\", *p)) return 0;
    return 1;
}

int playback_media_url(const char *url)
{
    if (!playback_url_valid(url)) return 0;
    size_t length = strcspn(url, "?#");
    return (length >= 4 && !memcmp(url + length - 4, ".mp4", 4)) ||
           (length >= 5 && !memcmp(url + length - 5, ".m3u8", 5));
}

int playback_kodik_embed(const char *url)
{
    if (!playback_url_valid(url)) return 0;
    const char *host = url + 8;
    const char *path = strchr(host, '/');
    static const char *const domains[] = { "kodikplayer.com", "kodik.info", "kodik.biz", "kodik.cc" };
    for (size_t i = 0; i < sizeof(domains) / sizeof(domains[0]); ++i)
        if ((size_t)(path - host) == strlen(domains[i]) && !memcmp(host, domains[i], path - host))
            return !strncmp(path, "/seria/", 7) || !strncmp(path, "/video/", 7);
    return 0;
}

int playback_libria_url(const char *html, int episode, char out[VIDEO_URL_SIZE])
{
    char entry[48];
    snprintf(entry, sizeof(entry), "{\"id\":\"s%d\"", episode);
    const char *item = strstr(html, entry);
    if (!item) return -1;
    const char *end = strchr(item, '}');
    const char *file = strstr(item, "\"file\":\"");
    if (!file || !end || file >= end) return -1;
    file += strlen("\"file\":\"");
    const char *stop = strchr(file, '"');
    if (!stop || stop > end) return -1;

    /* Prefer the lowest offered rendition. Do not change provider query parameters. */
    static const char *const qualities[] = { "[240p]", "[360p]", "[480p]", "[720p]" };
    for (size_t i = 0; i < sizeof(qualities) / sizeof(qualities[0]); ++i) {
        const char *url = strstr(file, qualities[i]);
        if (!url || url >= stop) continue;
        url += strlen(qualities[i]);
        size_t length = strcspn(url, ",\"");
        char decoded[VIDEO_URL_SIZE];
        size_t used = 0;
        for (size_t j = 0; j < length && used < sizeof(decoded) - 1; ++j) {
            if (url[j] == '\\' && j + 1 < length && url[j + 1] == '/') ++j;
            decoded[used++] = url[j];
        }
        if (!used || used == sizeof(decoded) - 1) continue;
        decoded[used] = '\0';
        const char *prefix = strncmp(decoded, "//", 2) == 0 ? "https:" : "";
        size_t prefix_length = strlen(prefix);
        if (used + prefix_length >= VIDEO_URL_SIZE) continue;
        memcpy(out, prefix, prefix_length);
        memcpy(out + prefix_length, decoded, used + 1);
        static const char cdn[] = "https://cache.libria.fun/";
        if (!strncmp(out, cdn, sizeof(cdn) - 1) && playback_media_url(out)) return 0;
    }
    out[0] = '\0';
    return -1;
}
