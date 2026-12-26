#include "playback.h"
#include "log.h"
#include "native_player.h"
#include "home_hubs.h"
#include "api.h"

#include <pspkernel.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int episode_path(const char *executable, const Playback *video, int profile, int episode, char path[224])
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash || profile <= 0) return -1;
    int length = snprintf(path, 224, "%.*s/progress/%d-%d-%d.txt", (int)(slash - executable), executable,
                          profile, video->release, episode);
    return length > 0 && length < 224 ? 0 : -1;
}

void playback_progress(const char *executable, Playback *video, int profile)
{
    for (int i = 0; i < video->count; ++i) {
        VideoChoice *choice = &video->choices[i];
        choice->seconds = 0;
        choice->watched = 0;
        char path[224], line[64];
        if (episode_path(executable, video, profile, choice->id, path)) continue;
        FILE *file = fopen(path, "r");
        if (!file) continue;
        while (fgets(line, sizeof(line), file)) {
            unsigned seconds;
            int watched, end;
            if (sscanf(line, "%u %d%n", &seconds, &watched, &end) == 2 && line[end] == '\n' &&
                seconds <= 86400 && (watched == 0 || watched == 1)) {
                choice->seconds = seconds;
                choice->watched = watched;
            }
        }
        fclose(file);
    }
}

static int save_progress(const char *executable, const Playback *video, int profile,
                         const VideoChoice *choice, unsigned seconds, int watched)
{
    char path[224];
    if (episode_path(executable, video, profile, choice->id, path)) return -1;
    char *slash = strrchr(path, '/');
    *slash = 0;
    sceIoMkdir(path, 0777);
    *slash = '/';
    FILE *file = fopen(path, "a");
    if (!file) return -1;
    int written = fprintf(file, "%u %d\n", seconds, watched);
    if (fclose(file) != 0 || written < 0) return -1;
    return 0;
}

int playback_toggle(const char *executable, Playback *video, int profile)
{
    VideoChoice *choice = &video->choices[video->selected];
    if (save_progress(executable, video, profile, choice, choice->seconds, !choice->watched)) return -1;
    choice->watched = !choice->watched;
    return 0;
}

int playback_launch_native(const char *executable, const char *url, const Playback *video, int profile, int *started)
{
    *started = 0;
    int embed = playback_kodik_embed(url);
    if (!video || (!embed && !playback_media_url(url)) || video->selected < 0 || video->selected >= video->count)
        return VIDEO_SOURCE_ERROR;
    const VideoChoice *choice = &video->choices[video->selected];
    PlaybackResult result = {0};
    unsigned start = choice->watched ? 0 : choice->seconds;
    int rc = embed ? NATIVE_NEEDS_HUB : native_play(url, start, NULL, &result);
    PlaybackResult played = result;
    int via_hub = rc == NATIVE_NEEDS_HUB;
    int status = rc ? VIDEO_LAUNCH_ERROR : VIDEO_OK;
    if (via_hub) {
        HubList hubs;
        status = embed ? VIDEO_PROVIDER_PAGE : VIDEO_HUB_REQUIRED;
        if (home_hubs_load(executable, &hubs) || !hubs.count) {
            secret_clear(&hubs, sizeof(hubs));
            goto save;
        }
        if (result.frames) start = result.position;
        rc = -1;
        for (int i = 0; i < hubs.count; ++i) {
            HubEntry *item = &hubs.entries[i];
            char certificate[4096];
            int legacy = item->mode == HUB_PINNED && !item->fingerprint[0];
            if (legacy && home_hub_certificate(executable, certificate)) continue;
            const HomeHub hub = {item->host, item->key, legacy ? certificate : NULL, item->fingerprint,
                                 item->mode == HUB_OPEN || item->mode == HUB_CLOSED};
            result = (PlaybackResult){0};
            hikari_log("Video route: home hub %d", i + 1);
            rc = native_play(url, start, &hub, &result);
            if (result.frames) played = result;
            if (!rc || result.frames) break;
        }
        secret_clear(&hubs, sizeof(hubs));
        status = rc ? VIDEO_HUB_ERROR : VIDEO_OK;
    }
save:
    *started = played.frames > 0;
    if (profile > 0 && *started && save_progress(executable, video, profile, choice, played.position,
                                       choice->watched || played.completed)) return VIDEO_CONFIG_ERROR;
    return status;
}
