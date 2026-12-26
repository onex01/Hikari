#include "native_hls.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int media_resolve(const char *base, const char *value, char output[VIDEO_URL_SIZE])
{
    if (!*value || !playback_url_valid(base)) return -1;
    const char *path = strchr(base + 8, '/');
    const char *end = base + strcspn(base, "?#");
    size_t prefix = 0;
    if (!strncmp(value, "//", 2)) prefix = 6;
    else if (*value == '/') prefix = path - base;
    else if (*value == '?') prefix = end - base;
    else if (!strchr(value, ':')) {
        while (end > path && end[-1] != '/') --end;
        prefix = end - base;
    }
    if (prefix + strlen(value) >= VIDEO_URL_SIZE) return -1;
    memcpy(output, base, prefix);
    strcpy(output + prefix, value);
    if (!playback_url_valid(output)) return -1;
    char *start = strchr(output + 8, '/');
    char *read = start, *write = start;
    while (*read && *read != '?' && *read != '#') {
        if (!strncmp(read, "/../", 4)) {
            while (write > start && *--write != '/') {}
            read += 3;
        } else if (!strncmp(read, "/./", 3)) read += 2;
        else *write++ = *read++;
    }
    memmove(write, read, strlen(read) + 1);
    return 0;
}

static char *line(char **cursor, char *end)
{
    char *start = *cursor;
    if (start >= end) return NULL;
    *cursor += strlen(start);
    if (*cursor < end) ++*cursor;
    return start;
}

static unsigned duration(const char *p)
{
    char *end;
    unsigned long seconds = strtoul(p, &end, 10);
    if (end == p || seconds > 86400) return 0;
    unsigned ms = seconds * 1000;
    if (*end == '.') {
        ++end;
        for (unsigned scale = 100; *end >= '0' && *end <= '9'; ++end, scale /= 10)
            ms += (*end - '0') * scale;
    }
    return *end == ',' || !*end ? ms : 0;
}

int native_hls_next(NativeHlsPlaylist *list, char url[VIDEO_URL_SIZE], unsigned *ms)
{
    char *text;
    *ms = 0;
    while ((text = line(&list->cursor, list->end))) {
        if (!strncmp(text, "#EXTINF:", 8)) *ms = duration(text + 8);
        else if (*text && *text != '#') return *ms && !media_resolve(list->base, text, url) ? 1 : -1;
    }
    return 0;
}

int native_hls_parse(NativeHlsPlaylist *list, const char *url, char *body, char variant[VIDEO_URL_SIZE])
{
    if (!playback_url_valid(url) || strncmp(body, "#EXTM3U", 7)) return -1;
    *list = (NativeHlsPlaylist){0};
    strcpy(list->base, url);
    *variant = 0;
    char *end = body + strlen(body);
    for (char *p = body; p < end; ++p) {
        if (*p == '\n') {
            if (p > body && p[-1] == '\r') p[-1] = 0;
            *p = 0;
        }
    }
    if (end <= body + 7 || strcmp(body, "#EXTM3U")) return -1;
    char *write = body + 8;
    for (char *p = write; p < end; ++p) {
        if (*p || write[-1]) *write++ = *p;
    }
    *write = 0;
    list->end = end = write;
    list->body = list->cursor = body + 8;
    unsigned long best = ULONG_MAX, bandwidth = 0;
    int vod = 0;
    for (char *p = list->body; p < end; p += strlen(p) + 1) {
        if (!*p) continue;
        if (!strncmp(p, "#EXT-X-STREAM-INF:", 18)) {
            const char *b = strstr(p + 18, "BANDWIDTH=");
            bandwidth = b ? strtoul(b + 10, NULL, 10) : 0;
            if (!bandwidth) return -1;
        } else if (*p != '#' && bandwidth) {
            if (bandwidth < best) {
                if (media_resolve(url, p, variant)) return -1;
                best = bandwidth;
            }
            bandwidth = 0;
        } else if (!strcmp(p, "#EXT-X-ENDLIST")) vod = 1;
        else if (!strncmp(p, "#EXT-X-MAP:", 11) || !strncmp(p, "#EXT-X-BYTERANGE:", 17) ||
                 (!strncmp(p, "#EXT-X-KEY:", 11) && strncmp(p + 11, "METHOD=NONE", 11))) return -1;
    }
    if (*variant) return 1;
    if (!vod) return -1;
    unsigned ms;
    char segment[VIDEO_URL_SIZE];
    int rc;
    while ((rc = native_hls_next(list, segment, &ms)) > 0) {
        if (ms > 86400000 - list->duration) return -1;
        list->duration += ms;
    }
    list->cursor = list->body;
    return rc || !list->duration ? -1 : 0;
}

unsigned native_hls_seek(NativeHlsPlaylist *list, unsigned target)
{
    list->cursor = list->body;
    unsigned position = 0, ms;
    char url[VIDEO_URL_SIZE];
    while (position < list->duration) {
        char *start = list->cursor;
        if (native_hls_next(list, url, &ms) != 1) break;
        if (position + ms > target || position + ms == list->duration) {
            list->cursor = start;
            break;
        }
        position += ms;
    }
    return position;
}
