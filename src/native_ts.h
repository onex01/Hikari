#ifndef HIKARI_NATIVE_TS_H
#define HIKARI_NATIVE_TS_H

#include <stddef.h>
#include <stdint.h>

enum { TS_PACKET = 188, VIDEO_LIMIT = 512 * 1024, AUDIO_LIMIT = 32768 };
enum { TS_UNSUPPORTED = -2 };
typedef int (*MediaSample)(void *context, int type, const unsigned char *data, size_t size, uint64_t pts);
typedef struct {
    unsigned char *data;
    size_t used, expected;
    uint64_t pts;
    int pid, type, continuity;
} Pes;
typedef struct {
    int pmt;
    Pes video, audio;
    MediaSample sample;
    void *context;
    unsigned char packet[TS_PACKET];
    size_t partial;
} NativeTsDemux;

void native_ts_init(NativeTsDemux *ts, void *video, void *audio, MediaSample sample, void *context);
int native_ts_consume(NativeTsDemux *ts, const unsigned char *data, size_t size);
int native_ts_finish(NativeTsDemux *ts);
#endif
