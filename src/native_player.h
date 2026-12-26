#ifndef HIKARI_NATIVE_PLAYER_H
#define HIKARI_NATIVE_PLAYER_H
#include "playback.h"
#include "https.h"
#include <stdint.h>

typedef struct {
    unsigned position, duration, frames, audio_frames;
    int completed;
} PlaybackResult;
int native_play(const char *url, unsigned resume, PlaybackResult *result);
#endif
