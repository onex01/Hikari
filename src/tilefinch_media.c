#include "tilefinch_media.h"
#include "playback.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t file_checksum(const void *data, size_t size)
{
    const unsigned char *bytes = data;
    uint32_t sum = UINT32_C(2166136261);
    for (size_t i = 0; i < size; ++i) sum = (sum ^ bytes[i]) * UINT32_C(16777619);
    return sum;
}

static void write_u32(unsigned char **out, uint32_t value)
{
    for (int i = 0; i < 4; ++i) *(*out)++ = (unsigned char)(value >> (i * 8));
}

static void write_text(unsigned char **out, const char *text)
{
    size_t size = strlen(text);
    write_u32(out, (uint32_t)size);
    memcpy(*out, text, size);
    *out += size;
}

int tilefinch_media_document(const char *url, char html[TF_HTML_CAPACITY],
                             unsigned char index[TF_INDEX_CAPACITY], size_t *index_size)
{
    if (!playback_media_url(url)) return -1;
    char escaped[TF_HTML_CAPACITY];
    size_t used = 0;
    for (const char *p = url; *p; ++p) {
        const char *amp = "&amp;";
        size_t n = *p == '&' ? strlen(amp) : 1;
        if (used + n >= sizeof(escaped)) return -1;
        memcpy(escaped + used, *p == '&' ? amp : p, n);
        used += n;
    }
    escaped[used] = '\0';
    int length = snprintf(html, TF_HTML_CAPACITY,
        "<!doctype html><meta charset=utf-8><title>Hikari video</title>"
        "<style>body{background:#21191c;color:white;text-align:center}</style>"
        "<video controls preload=none width=400 height=176 src=\"%s\"></video>"
        "<p>Hikari: select the video and press X.</p>", escaped);
    if (length < 0 || length >= TF_HTML_CAPACITY) return -1;

    /* Tilefinch TFOFF01 v5, one ready reader article. All unused item fields are zero. */
    memset(index, 0, TF_INDEX_CAPACITY);
    memcpy(index, "TFOFF01", 7);
    unsigned char *header = index + 8;
    write_u32(&header, 5);
    write_u32(&header, 1);
    unsigned char *item = index + 20;
    write_u32(&item, TF_PAGE_ID);
    write_u32(&item, 1); /* reader article */
    write_u32(&item, 4); /* ready */
    write_u32(&item, (uint32_t)length);
    item += 9 * 4; /* high content word and four other 64-bit quantities */
    write_u32(&item, file_checksum(html, (size_t)length));
    item += 13 * 4; /* auxiliary, video and app metadata */
    write_text(&item, "Hikari video");
    write_text(&item, TF_STARTUP_URL);
    write_text(&item, "");
    write_text(&item, "");
    *index_size = (size_t)(item - index);
    write_u32(&header, file_checksum(index + 20, *index_size - 20));
    return length;
}
