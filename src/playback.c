#include "playback.h"
#include "log.h"
#include "native_player.h"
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

static int load_hub(const char *executable, char host[16], char key[65], char certificate[4096])
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash) return -1;
    char path[256];
    int n = snprintf(path, sizeof(path), "%.*s/config/home-hub.txt", (int)(slash - executable), executable);
    if (n < 0 || n >= (int)sizeof(path)) return -1;
    FILE *file = fopen(path, "r");
    if (!file) return -1;
    char line[96];
    int ok = fgets(line, sizeof(line), file) &&
             sscanf(line, "%15[0-9.] %64[0-9a-f]", host, key) == 2 && strlen(key) == 64;
    fclose(file);
    if (!ok) return -1;
    unsigned a, b, c, d;
    int end = 0;
    if (sscanf(host, "%3u.%3u.%3u.%3u%n", &a, &b, &c, &d, &end) != 4 || host[end] ||
        b > 255 || c > 255 || d > 255 ||
        !(a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168))) return -1;
    n = snprintf(path, sizeof(path), "%.*s/config/home-hub.pem", (int)(slash - executable), executable);
    if (n < 0 || n >= (int)sizeof(path)) return -1;
    file = fopen(path, "rb");
    if (!file) return -1;
    size_t length = fread(certificate, 1, 4096, file);
    ok = length && length < 4096 && feof(file) && !ferror(file) && !memchr(certificate, 0, length);
    fclose(file);
    if (!ok) return -1;
    certificate[length] = 0;
    return 0;
}

int playback_launch_native(const char *executable, const char *url, const Playback *video, int profile)
{
    if (!video || !playback_media_url(url) || video->selected < 0 || video->selected >= video->count)
        return VIDEO_SOURCE_ERROR;
    const VideoChoice *choice = &video->choices[video->selected];
    PlaybackResult result = {0};
    unsigned start = choice->watched ? 0 : choice->seconds;
    int rc = native_play(url, start, NULL, &result);
    int via_hub = rc == NATIVE_NEEDS_HUB;
    if (via_hub) {
        char host[16], key[65], certificate[4096];
        if (load_hub(executable, host, key, certificate)) {
            secret_clear(key, sizeof(key));
            return VIDEO_HUB_REQUIRED;
        }
        const HomeHub hub = {host, key, certificate};
        if (result.frames) start = result.position;
        result = (PlaybackResult){0};
        hikari_log("Video route: home hub");
        rc = native_play(url, start, &hub, &result);
        secret_clear(key, sizeof(key));
    }
    if (profile > 0 && result.frames && save_progress(executable, video, profile, choice, result.position,
                                      choice->watched || result.completed)) return VIDEO_CONFIG_ERROR;
    return rc ? (via_hub ? VIDEO_HUB_ERROR : VIDEO_LAUNCH_ERROR) : VIDEO_OK;
}
