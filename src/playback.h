#ifndef HIKARI_PLAYBACK_H
#define HIKARI_PLAYBACK_H

#include <stddef.h>

enum { VIDEO_CHOICES = 128, VIDEO_URL_SIZE = 512 };
enum VideoLevel { VIDEO_DUB, VIDEO_SOURCE, VIDEO_EPISODE, VIDEO_PLAYER };
enum VideoPlayer { PLAYER_NATIVE, PLAYER_COUNT };
enum VideoResult { VIDEO_OK, VIDEO_SOURCE_ERROR, VIDEO_PLAYER_MISSING, VIDEO_LAUNCH_ERROR,
                   VIDEO_HUB_REQUIRED, VIDEO_HUB_ERROR, VIDEO_PROVIDER_PAGE };

typedef struct { int id; char name[96]; unsigned seconds; int watched, remote_watched, local_completed; } VideoChoice;
typedef struct {
    enum VideoLevel level;
    int release, dub, source, episode, selected, count;
    int player;
    VideoChoice choices[VIDEO_CHOICES];
} Playback;
typedef void (*PlaybackStarted)(void *context);
typedef struct {
    unsigned position, duration, frames, audio_frames;
    int completed;
} PlaybackResult;
typedef struct {
    int profile, release, episode;
    PlaybackResult played; /* Nonzero frames until the snapshot is durable. */
} PlaybackCheckpoint;

int playback_libria_url(const char *html, int episode, char out[VIDEO_URL_SIZE]);
int playback_url_valid(const char *url);
int playback_media_url(const char *url);
int playback_kodik_embed(const char *url);
int playback_launch_native(const char *executable, const char *url, const Playback *video,
                           PlaybackStarted started, void *context, PlaybackResult *played);
int playback_set_checkpoint(PlaybackCheckpoint *pending, const Playback *video, int profile, const PlaybackResult *played);
int playback_flush_checkpoint(const char *executable, PlaybackCheckpoint *pending);
void playback_reset_choices(Playback *video, enum VideoLevel level);
int playback_select_choice(Playback *video, int ready);
int playback_progress(const char *executable, Playback *video, int profile);
int playback_toggle(const char *executable, Playback *video, int profile);

#endif
