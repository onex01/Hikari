#include "playback.h"
#include "log.h"
#include "native_player.h"
#include "home_hubs.h"
#include "api.h"
#include "storage_sync.h"

#include <errno.h>
#include <pspkernel.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifndef __PSP__
#include <unistd.h>
#endif

enum { PROGRESS_PATH = 224, PROGRESS_CAP = 64 };

static int episode_path(const char *executable, int release, int profile, int episode, char path[PROGRESS_PATH])
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash || profile <= 0 || release <= 0 || episode < 0) return -1;
    int length = snprintf(path, PROGRESS_PATH, "%.*s/progress/%d-%d-%d.txt", (int)(slash - executable), executable,
                          profile, release, episode);
    return length > 0 && length < PROGRESS_PATH - 2 ? 0 : -1; /* Reserve room for .0/.1. */
}

typedef struct { uint32_t serial; unsigned seconds; int watched; } Progress;

static void progress_slot(char *path, unsigned int slot)
{
    size_t len = strlen(path);
    path[len] = '.';
    path[len + 1] = '0' + slot;
    path[len + 2] = 0;
}

static uint32_t progress_checksum(const char *p)
{
    uint32_t sum = 2166136261u;
    while (*p) sum = (sum ^ (unsigned char)*p++) * 16777619u;
    return sum;
}

static size_t format_progress(char data[PROGRESS_CAP], const Progress *record)
{
    int n = snprintf(data, PROGRESS_CAP, "P1 %08x %u %d ", (unsigned)record->serial, record->seconds, record->watched);
    return n + snprintf(data + n, PROGRESS_CAP - n, "%08x\n", (unsigned)progress_checksum(data));
}

/* A torn or malformed slot is not a record. Real read errors must not cause an overwrite. */
static int read_progress_slot(const char *path, unsigned int slot, Progress *record)
{
    FILE *file = fopen(path, "rb");
    if (!file) return errno == ENOENT ? 0 : -1;
    char data[PROGRESS_CAP], expected[PROGRESS_CAP];
    size_t size = fread(data, 1, sizeof(data) - 1, file);
    int tail = fgetc(file), failed = ferror(file);
    if (fclose(file) || failed) return -1;
    data[size] = 0;
    unsigned serial;
    if (tail != EOF || sscanf(data, "P1 %8x %5u %1d", &serial, &record->seconds, &record->watched) != 3 ||
        (serial & 1u) != slot || record->seconds > 86400 || (record->watched != 0 && record->watched != 1)) return 0;
    record->serial = serial;
    return format_progress(expected, record) == size && !memcmp(data, expected, size) ? 1 : 0;
}

static int read_progress_slots(char *path, Progress *record)
{
    size_t len = strlen(path);
    Progress slots[2];
    int valid[2];
    for (unsigned int slot = 0; slot < 2; ++slot) {
        progress_slot(path, slot);
        valid[slot] = read_progress_slot(path, slot, &slots[slot]);
        path[len] = 0;
    }
    /* An unreadable slot may be newer. Do not replace a known value, offer a
       stale resume point, or write based on an uncertain read. */
    if (valid[0] < 0 || valid[1] < 0) return -1;
    if (!valid[0] && !valid[1]) return 0;
    unsigned int best = valid[1] && (!valid[0] || slots[1].serial - slots[0].serial < (UINT32_C(1) << 31));
    *record = slots[best];
    return 1;
}

static int read_legacy_progress(const char *path, Progress *record)
{
    FILE *file = fopen(path, "r");
    if (!file) return errno == ENOENT ? 0 : -1;
    char line[PROGRESS_CAP];
    while (fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n')) {
            int c;
            while ((c = fgetc(file)) != EOF && c != '\n') {}
            continue;
        }
        unsigned seconds;
        int watched, end;
        if (sscanf(line, "%5u %1d%n", &seconds, &watched, &end) == 2 && line[end] == '\n' &&
            seconds <= 86400 && (watched == 0 || watched == 1)) {
            record->seconds = seconds;
            record->watched = watched;
        }
    }
    int failed = ferror(file);
    return fclose(file) || failed ? -1 : 0;
}

int playback_progress(const char *executable, Playback *video, int profile)
{
    int status = 0;
    for (int i = 0; i < video->count; ++i) {
        VideoChoice *choice = &video->choices[i];
        char path[PROGRESS_PATH];
        if (profile <= 0) { choice->seconds = 0; choice->watched = choice->remote_watched = choice->local_completed = 0; continue; }
        if (choice->remote_watched) choice->watched = choice->remote_watched == 1;
        if (episode_path(executable, video->release, profile, choice->id, path)) return -1;
        Progress record = {0};
        int rc = read_progress_slots(path, &record);
        if (!rc) rc = read_legacy_progress(path, &record);
        if (rc < 0) {
            status = -1;
            continue;
        }
        choice->seconds = record.seconds;
        choice->local_completed = record.watched;
        if (!choice->remote_watched) choice->watched = record.watched;
    }
    return status;
}

static int confirm_progress_slot(char *path, uint32_t serial)
{
#ifdef __PSP__
    (void)serial;
    return storage_sync_device(path);
#else
    size_t len = strlen(path);
    progress_slot(path, serial & 1u);
    FILE *file = fopen(path, "rb");
    path[len] = 0;
    if (!file) return -1;
    int rc = fsync(fileno(file));
    return fclose(file) || rc ? -1 : 0;
#endif
}

static int save_progress(const char *executable, int release, int profile, int episode, Progress *value, int toggle)
{
    char path[PROGRESS_PATH], data[PROGRESS_CAP];
    if (episode_path(executable, release, profile, episode, path)) return -1;
    char *slash = strrchr(path, '/');
    *slash = 0;
    sceIoMkdir(path, 0777);
    *slash = '/';

    Progress current = {0};
    int found = read_progress_slots(path, &current);
    if (found < 0) return -1;
    if (!found && read_legacy_progress(path, &current)) return -1;
    unsigned int seconds = toggle ? current.seconds : value->seconds > 86400 ? 86400 : value->seconds;
    int watched = toggle == 2 ? value->watched : toggle ? !current.watched : current.watched || value->watched;
    /* Readable isn't durable. Confirm the latest slot before touching its
       predecessor, including after a failed toggle with different contents. */
    if (found && confirm_progress_slot(path, current.serial)) return -1;
    if (found && current.seconds == seconds && current.watched == watched) {
        *value = current;
        return 0;
    }
    Progress next = { current.serial + 1, seconds, watched };
    progress_slot(path, next.serial & 1u);
    size_t length = format_progress(data, &next);
    FILE *file = fopen(path, "wb");
    if (!file) return -1;
    int ok = fwrite(data, 1, length, file) == length && fflush(file) == 0;
#ifndef __PSP__
    if (ok) ok = fsync(fileno(file)) == 0;
#endif
    if (fclose(file) || !ok) return -1;
#ifdef __PSP__
    if (storage_sync_device(path)) return -1;
#endif
    *value = next;
    return 0;
}

int playback_toggle(const char *executable, Playback *video, int profile)
{
    if (video->selected < 0 || video->selected >= video->count) return -1;
    VideoChoice *choice = &video->choices[video->selected];
    Progress value = { .watched = !choice->watched };
    if (save_progress(executable, video->release, profile, choice->id, &value, choice->remote_watched ? 2 : 1)) return -1;
    choice->seconds = value.seconds;
    choice->watched = value.watched;
    choice->local_completed = value.watched;
    return 0;
}

/* Direct and hub attempts share one notification, even when direct played a
   frame before falling back. Runs synchronously on the playback/UI owner. */
typedef struct {
    PlaybackStarted callback;
    void *context;
    int fired;
} StartNotice;

static void notify_started(void *context)
{
    StartNotice *notice = context;
    if (notice->fired) return;
    notice->fired = 1;
    if (notice->callback) notice->callback(notice->context);
}

int playback_launch_native(const char *executable, const char *url, const Playback *video,
                           PlaybackStarted started, void *context, PlaybackResult *played)
{
    *played = (PlaybackResult){0};
    int embed = playback_kodik_embed(url);
    if (!video || (!embed && !playback_media_url(url)) || video->selected < 0 || video->selected >= video->count ||
        video->choices[video->selected].id != video->episode)
        return VIDEO_SOURCE_ERROR;
    const VideoChoice *choice = &video->choices[video->selected];
    StartNotice notice = { .callback = started, .context = context };
    PlaybackResult result = {0};
    /* The API marks an episode watched on its first frame. Only a local
       completion or explicit local mark means replay from the beginning. */
    unsigned start = choice->local_completed ? 0 : choice->seconds;
    int rc = embed ? NATIVE_NEEDS_HUB : native_play(url, start, NULL, &result, notify_started, &notice);
    *played = result;
    int via_hub = rc == NATIVE_NEEDS_HUB;
    int status = rc ? VIDEO_LAUNCH_ERROR : VIDEO_OK;
    if (via_hub) {
        HubList hubs;
        status = embed ? VIDEO_PROVIDER_PAGE : VIDEO_HUB_REQUIRED;
        if (home_hubs_load(executable, &hubs) || !hubs.count) {
            secret_clear(&hubs, sizeof(hubs));
            return status;
        }
        if (result.frames) start = result.position;
        unsigned source_duration = result.duration;
        rc = -1;
        for (int i = 0; i < hubs.count; ++i) {
            HubEntry *item = &hubs.entries[i];
            char certificate[4096];
            int legacy = item->mode == HUB_PINNED && !item->fingerprint[0];
            if (legacy && home_hub_certificate(executable, certificate)) continue;
            const HomeHub hub = {item->host, item->key, legacy ? certificate : NULL, item->fingerprint,
                                 item->mode == HUB_OPEN || item->mode == HUB_CLOSED, source_duration};
            result = (PlaybackResult){0};
            hikari_log("Video route: home hub %d", i + 1);
            rc = native_play(url, start, &hub, &result, notify_started, &notice);
            if (result.frames) *played = result;
            if (!rc || result.frames) break;
        }
        secret_clear(&hubs, sizeof(hubs));
        status = rc ? VIDEO_HUB_ERROR : VIDEO_OK;
    }
    return status;
}

int playback_set_checkpoint(PlaybackCheckpoint *pending, const Playback *video, int profile, const PlaybackResult *played)
{
    if (!played->frames) return 0;
    if (pending->played.frames || profile <= 0 || video->release <= 0 || video->selected < 0 ||
        video->selected >= video->count || video->choices[video->selected].id != video->episode) return -1;
    const VideoChoice *choice = &video->choices[video->selected];
    *pending = (PlaybackCheckpoint){profile, video->release, choice->id, *played};
    return 0;
}

int playback_flush_checkpoint(const char *executable, PlaybackCheckpoint *pending)
{
    if (!pending->played.frames) return 0;
    Progress value = {.seconds = pending->played.position, .watched = pending->played.completed};
    if (save_progress(executable, pending->release, pending->profile, pending->episode, &value, 0)) return -1;
    *pending = (PlaybackCheckpoint){0};
    return 0;
}

void playback_reset_choices(Playback *video, enum VideoLevel level)
{
    video->level = level;
    video->count = video->selected = 0;
    if (level <= VIDEO_DUB) video->dub = 0;
    if (level <= VIDEO_SOURCE) video->source = 0;
    if (level <= VIDEO_EPISODE) video->episode = 0;
}

int playback_select_choice(Playback *video, int ready)
{
    if (!ready || video->selected < 0 || video->selected >= video->count || video->level >= VIDEO_PLAYER) return -1;
    int id = video->choices[video->selected].id;
    if (video->level == VIDEO_DUB) video->dub = id;
    else if (video->level == VIDEO_SOURCE) video->source = id;
    else video->episode = id;
    if (video->level == VIDEO_EPISODE) video->level = VIDEO_PLAYER;
    else playback_reset_choices(video, video->level + 1);
    return 0;
}
