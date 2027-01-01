#ifndef HIKARI_NATIVE_HLS_H
#define HIKARI_NATIVE_HLS_H

#include "playback.h"
#include <stdatomic.h>
#include <stdint.h>

enum { PLAYLIST_LIMIT = 128 * 1024 };
enum { HLS_UNSUPPORTED = -2 };
typedef struct {
    char base[VIDEO_URL_SIZE];
    char *body, *cursor, *end;
    unsigned duration, total_duration;
    int growing;
} NativeHlsPlaylist;

/* The playlist owns no allocations. Its modifiable, NUL-terminated body must
 * remain available until the last segment has been read. */
int native_hls_parse(NativeHlsPlaylist *list, const char *url, char *body, char variant[VIDEO_URL_SIZE]);
int native_hls_parse_hub(NativeHlsPlaylist *list, const char *url, char *body, char variant[VIDEO_URL_SIZE]);
int native_hls_next(NativeHlsPlaylist *list, char url[VIDEO_URL_SIZE], unsigned *ms);
unsigned native_hls_seek(NativeHlsPlaylist *list, unsigned target);
int media_resolve(const char *base, const char *value, char output[VIDEO_URL_SIZE]);

/* 'observed' was read before checking the producer's terminal flag. */
static inline unsigned native_hls_tail(unsigned read, unsigned observed, const atomic_uint *written,
                                       int producer_done)
{
    return (producer_done ? atomic_load(written) : observed) - read;
}
#endif
