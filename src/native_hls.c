#include "native_hls.h"
#include "native_avc.h"
#include <errno.h>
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

/* Attribute values can contain commas inside quotes (notably CODECS). */
static const char *attribute(const char *list, const char *name, size_t *length)
{
    size_t key = strlen(name);
    while (*list) {
        const char *eq = list + strcspn(list, "=,");
        if (*eq != '=') return NULL;
        const char *value = eq + 1;
        const char *end = value + strcspn(value, ",");
        const char *next = end;
        if (*value == '"') {
            ++value;
            end = strchr(value, '"');
            if (!end || (end[1] && end[1] != ',')) return NULL;
            next = end + 1;
        }
        if ((size_t)(eq - list) == key && !memcmp(list, name, key)) {
            *length = end - value;
            return value;
        }
        list = *next ? next + 1 : next;
    }
    return NULL;
}

enum { VARIANT_HARDWARE, VARIANT_UNKNOWN, VARIANT_SOFTWARE };

static int variant_priority(const char *attributes)
{
    size_t length;
    const char *codecs = attribute(attributes, "CODECS", &length);
    if (!codecs) return VARIANT_UNKNOWN;
    unsigned profile, flags, level;
    const char *end = codecs + length;
    while (codecs < end) {
        size_t n = strcspn(codecs, ",\"");
        if (n == 11 && (!memcmp(codecs, "avc1.", 5) || !memcmp(codecs, "avc3.", 5)) &&
            strspn(codecs + 5, "0123456789abcdefABCDEF") == 6 &&
            sscanf(codecs + 5, "%2x%2x%2x", &profile, &flags, &level) == 3) {
            if ((profile != 66 && profile != 77) || level > 30) return VARIANT_SOFTWARE;
            const char *resolution = attribute(attributes, "RESOLUTION", &length);
            unsigned width, height;
            int used = 0;
            if (!resolution || length > 11 ||
                sscanf(resolution, "%5ux%5u%n", &width, &height, &used) != 2 || (size_t)used != length)
                return VARIANT_UNKNOWN;
            return avc_hardware_supported(profile, width, height) ? VARIANT_HARDWARE : VARIANT_SOFTWARE;
        }
        codecs += n;
        if (codecs >= end || *codecs != ',') break;
        ++codecs;
        while (codecs < end && *codecs == ' ') ++codecs;
    }
    return VARIANT_UNKNOWN;
}

static int parse(NativeHlsPlaylist *list, const char *url, char *body, char variant[VIDEO_URL_SIZE], int hub)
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
    int vod = 0, event = 0, unsupported = 0, priority = VARIANT_UNKNOWN, best_priority = INT_MAX;
    for (char *p = list->body; p < end; p += strlen(p) + 1) {
        if (!*p) continue;
        if (!strncmp(p, "#EXT-X-STREAM-INF:", 18)) {
            size_t length;
            const char *b = attribute(p + 18, "BANDWIDTH", &length);
            char *end;
            errno = 0;
            if (!b || *b < '0' || *b > '9') return -1;
            bandwidth = strtoul(b, &end, 10);
            if (!bandwidth || errno || (size_t)(end - b) != length) return -1;
            priority = variant_priority(p + 18);
        } else if (*p != '#' && bandwidth) {
            if (priority < best_priority || (priority == best_priority && bandwidth < best)) {
                if (media_resolve(url, p, variant)) return -1;
                best = bandwidth;
                best_priority = priority;
            }
            bandwidth = 0;
        } else if (!strcmp(p, "#EXT-X-ENDLIST")) vod = 1;
        else if (!strcmp(p, "#EXT-X-PLAYLIST-TYPE:EVENT")) event = 1;
        else if (hub && !strncmp(p, "#EXT-X-HIKARI-DURATION:", 23)) {
            const char *value = p + 23;
            char *stop;
            errno = 0;
            unsigned long total = strtoul(value, &stop, 10);
            if (*value < '0' || *value > '9' || *stop || errno || !total || total > 86400000) return -1;
            list->total_duration = total;
        }
        else if (!strncmp(p, "#EXT-X-MAP:", 11) || !strncmp(p, "#EXT-X-BYTERANGE:", 17)) unsupported = 1;
        else if (!strncmp(p, "#EXT-X-KEY:", 11) && strcmp(p + 11, "METHOD=NONE")) return -1;
    }
    if (*variant) return 1;
    if (!vod && !(hub && event)) return -1;
    list->growing = !vod;
    if (unsupported) return HLS_UNSUPPORTED;
    unsigned ms;
    char segment[VIDEO_URL_SIZE];
    int rc;
    while ((rc = native_hls_next(list, segment, &ms)) > 0) {
        if (ms > 86400000 - list->duration) return -1;
        list->duration += ms;
    }
    list->cursor = list->body;
    if (list->total_duration && list->total_duration + 2000 < list->duration) return -1;
    if (vod) list->total_duration = list->duration;
    return rc || !list->duration ? -1 : 0;
}

int native_hls_parse(NativeHlsPlaylist *list, const char *url, char *body, char variant[VIDEO_URL_SIZE])
{
    return parse(list, url, body, variant, 0);
}

int native_hls_parse_hub(NativeHlsPlaylist *list, const char *url, char *body, char variant[VIDEO_URL_SIZE])
{
    return parse(list, url, body, variant, 1);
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
