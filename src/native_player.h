#ifndef HIKARI_NATIVE_PLAYER_H
#define HIKARI_NATIVE_PLAYER_H
#include "playback.h"
#include "https.h"
#include <stdint.h>

enum { NATIVE_NEEDS_HUB = -2 };
typedef struct { const char *host, *key, *certificate, *fingerprint; int public_tls; unsigned duration_ms; } HomeHub;
int native_play(const char *url, unsigned resume, const HomeHub *hub, PlaybackResult *result,
                PlaybackStarted started, void *context);
#endif
