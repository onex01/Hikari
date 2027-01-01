#include "history_queue.h"
#include "api.h"
#include "storage_sync.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#ifndef __PSP__
#include <unistd.h>
#endif

static void remove_entry(HistoryQueue *queue, int index)
{
    --queue->count;
    memmove(queue->entries + index, queue->entries + index + 1,
            (size_t)(queue->count - index) * sizeof(queue->entries[0]));
}

int history_queue_push(HistoryQueue *queue, int release, int source, int episode)
{
    int index = 0, dropped = 0;
    while (index < queue->count && queue->entries[index].release != release) ++index;
    if (index < queue->count) remove_entry(queue, index);
    else if (queue->count == HISTORY_QUEUE_LIMIT) {
        dropped = queue->entries[0].release;
        remove_entry(queue, 0);
    }
    queue->entries[queue->count++] = (HistoryEntry){ .release = release, .source = source, .episode = episode };
    return dropped;
}

int history_pending_count(const HistoryStore *store, int profile)
{
    if (profile <= 0 || store->profile != profile || !store->loaded || store->queue.auth_blocked) return 0;
    return store->queue.count;
}

HistoryPlayback history_playback_policy(const HistoryStore *store, int profile, int release)
{
    if (profile <= 0 || store->profile != profile || store->queue.auth_blocked) return HISTORY_UNAVAILABLE;
    if (store->queue.count < HISTORY_QUEUE_LIMIT) return HISTORY_ALLOW;
    /* A later episode of the same release needs no extra slot. */
    for (int i = 0; i < store->queue.count; ++i)
        if (store->queue.entries[i].release == release) return HISTORY_ALLOW;
    return store->dirty ? HISTORY_WAIT_STORAGE : HISTORY_REPLACE_OLDEST;
}

int history_queue_ready(const HistoryQueue *queue, uint64_t now)
{
    if (queue->auth_blocked) return -1;
    for (int i = 0; i < queue->count; ++i)
        if (queue->entries[i].retry_at <= now) return i;
    return -1;
}

/* Valid until the catalog owner mutates the queue. The worker uses a copy. */
uint64_t history_queue_due_at(const HistoryQueue *queue)
{
    uint64_t earliest = UINT64_MAX;
    if (queue->auth_blocked) return earliest;
    for (int i = 0; i < queue->count; ++i) {
        uint64_t retry = queue->entries[i].retry_at;
        if (retry <= queue->next_dispatch) return queue->next_dispatch;
        if (retry < earliest) earliest = retry;
    }
    return earliest;
}

int history_queue_dispatch(const HistoryQueue *queue, uint64_t now, int foreground_pending)
{
    return foreground_pending || now < queue->next_dispatch ? -1 : history_queue_ready(queue, now);
}

void history_queue_finish(HistoryQueue *queue, int index, HistoryResult result, uint64_t now)
{
    /* Leave an input/foreground window even when the next entry is already ready. */
    queue->next_dispatch = now + 1000000;
    if (result == HISTORY_AUTH_REQUIRED) queue->auth_blocked = 1;
    else if (result == HISTORY_RETRY) queue->entries[index].retry_at = now + 15000000;
    else if (result == HISTORY_RECORDED) remove_entry(queue, index);
}

void history_queue_reauthorize(HistoryQueue *queue)
{
    if (!queue->auth_blocked) return;
    queue->auth_blocked = 0;
    for (int i = 0; i < queue->count; ++i) queue->entries[i].retry_at = 0;
}

HistoryResult history_result_from_response(int http_status, int api_code)
{
    if (api_response_auth_denied(http_status, api_code)) return HISTORY_AUTH_REQUIRED;
    if (http_status != 200) return HISTORY_RETRY;
    if (!api_code) return HISTORY_RECORDED;
    /* UnexpectedError, transport/parse failures or unrecognized codes are not ACKs. */
    return HISTORY_RETRY;
}

/* Two alternating snapshots. An interrupted overwrite cannot invalidate the
   previous slot, including when FAT rename cannot replace a destination. */
enum { ENTRY_OFFSET = 16, ENTRY_BYTES = 12, SNAPSHOT_BYTES = ENTRY_OFFSET + HISTORY_QUEUE_LIMIT * ENTRY_BYTES + 4 };

static int slot_path(char path[256], const char *executable, int profile, unsigned int slot)
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash || profile <= 0 || slash - executable >= 220) return -1;
    int n = snprintf(path, 256, "%.*s/history-%d.%u", (int)(slash - executable), executable, profile, slot);
    return n > 0 && n < 256 ? 0 : -1;
}

static uint32_t read32(const unsigned char *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void write32(unsigned char *p, uint32_t n)
{
    for (int i = 0; i < 4; ++i) p[i] = n >> (i * 8);
}

static uint32_t checksum(const unsigned char *p)
{
    uint32_t sum = 2166136261u;
    for (int i = 0; i < SNAPSHOT_BYTES - 4; ++i) sum = (sum ^ p[i]) * 16777619u;
    return sum;
}

/* 1 = valid, 0 = missing or torn/corrupt, -1 = I/O error (do not overwrite). */
static int read_slot(const char *path, int profile, unsigned int slot, HistoryStore *snapshot)
{
    unsigned char data[SNAPSHOT_BYTES];
    FILE *file = fopen(path, "rb");
    if (!file) return errno == ENOENT ? 0 : -1;
    size_t length = fread(data, 1, sizeof(data), file);
    int tail = length == sizeof(data) ? fgetc(file) : EOF;
    int err = ferror(file);
    if (fclose(file) || err) return -1;
    if (length != sizeof(data) || tail != EOF || memcmp(data, "HKH1", 4) ||
        read32(data + 4) != (uint32_t)profile ||
        read32(data + SNAPSHOT_BYTES - 4) != checksum(data)) return 0;
    uint32_t serial = read32(data + 8), count = read32(data + 12);
    if ((serial & 1u) != slot || count > HISTORY_QUEUE_LIMIT) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *entry = data + ENTRY_OFFSET + i * ENTRY_BYTES;
        uint32_t release = read32(entry), source = read32(entry + 4), episode = read32(entry + 8);
        if (!release || release > INT_MAX || source > INT_MAX || episode > INT_MAX) return 0;
        for (uint32_t j = 0; j < i; ++j)
            if (snapshot->queue.entries[j].release == (int)release) return 0;
        snapshot->queue.entries[i] = (HistoryEntry){ .release = release, .source = source, .episode = episode };
    }
    snapshot->queue.count = count;
    snapshot->serial = serial;
    return 1;
}

int history_store_load(HistoryStore *store, const char *executable, int profile)
{
    *store = (HistoryStore){ .profile = profile };
    if (profile <= 0) return 0; /* Never bind unverified identity to on-disk data. */
    HistoryStore slots[2] = {0};
    int valid[2];
    for (unsigned int i = 0; i < 2; ++i) {
        char path[256];
        if (slot_path(path, executable, profile, i)) return -1;
        valid[i] = read_slot(path, profile, i, &slots[i]);
        if (valid[i] < 0) return -1;
    }
    unsigned int best = valid[1] && (!valid[0] || slots[1].serial - slots[0].serial < (UINT32_C(1) << 31));
    store->queue = slots[best].queue;
    store->serial = slots[best].serial;
    store->loaded = 1;
    return 0;
}

int history_store_reload(HistoryStore *store, const char *executable)
{
    if (store->loaded || store->profile <= 0) return 0;
    HistoryStore disk;
    if (history_store_load(&disk, executable, store->profile)) return -1;
    for (int i = 0; i < store->queue.count; ++i) {
        HistoryEntry entry = store->queue.entries[i];
        history_queue_push(&disk.queue, entry.release, entry.source, entry.episode);
    }
    disk.dirty = store->dirty;
    disk.queue.auth_blocked = store->queue.auth_blocked;
    disk.queue.next_dispatch = store->queue.next_dispatch;
    *store = disk;
    return 0;
}

int history_store_save(HistoryStore *store, const char *executable)
{
    if (!store->dirty) return 0;
    if (store->profile <= 0) return -1;
    if (!store->loaded) return -1;
    if (store->queue.count < 0 || store->queue.count > HISTORY_QUEUE_LIMIT) return -1;
    char path[256];
    uint32_t serial = store->serial + 1;
    if (slot_path(path, executable, store->profile, serial & 1u)) return -1;
    unsigned char data[SNAPSHOT_BYTES] = "HKH1";
    write32(data + 4, store->profile);
    write32(data + 8, serial);
    write32(data + 12, store->queue.count);
    for (int i = 0; i < store->queue.count; ++i) {
        const HistoryEntry *entry = &store->queue.entries[i];
        unsigned char *p = data + ENTRY_OFFSET + i * ENTRY_BYTES;
        if (entry->release <= 0 || entry->source < 0 || entry->episode < 0) return -1;
        write32(p, entry->release);
        write32(p + 4, entry->source);
        write32(p + 8, entry->episode);
    }
    write32(data + SNAPSHOT_BYTES - 4, checksum(data));
    FILE *file = fopen(path, "wb");
    if (!file) return -1;
    int ok = fwrite(data, 1, sizeof(data), file) == sizeof(data) && fflush(file) == 0;
#ifndef __PSP__
    if (ok) ok = fsync(fileno(file)) == 0;
#endif
    if (fclose(file) || !ok) return -1;
#ifdef __PSP__
    if (storage_sync_device(path)) return -1;
#endif
    store->serial = serial;
    store->dirty = 0;
    return 0;
}

int history_store_persist(HistoryStore *store, const char *executable)
{
    if (!store->dirty) return 0;
    /* Adopt the merged RAM queue and its base serial before attempting the
       write. A failed sync can leave a readable new slot; never reload it as
       the base of the next retry. Only a successful save advances serial. */
    if (history_store_reload(store, executable)) return -1;
    return history_store_save(store, executable);
}

int history_store_rebind(HistoryStore *store, const char *executable, int profile)
{
    if (store->profile == profile) return 0;
    if (history_store_persist(store, executable)) return -1;
    /* The new profile can retry its load, but only after the old one is durable. */
    return history_store_load(store, executable, profile);
}

static int contains_episode(const HistoryQueue *queue, int release, int source, int episode)
{
    for (int i = 0; i < queue->count; ++i) {
        const HistoryEntry *entry = &queue->entries[i];
        if (entry->release == release && entry->source == source && entry->episode == episode) return 1;
    }
    return 0;
}

int history_store_prepare_unwatch(HistoryStore *store, const char *executable,
                                  int release, int source, int episode)
{
    if (history_store_reload(store, executable)) return -1;
    if (contains_episode(&store->queue, release, source, episode)) return 1;
    if (!store->dirty) return 0;
    HistoryStore disk = {0};
    char path[256];
    unsigned slot = store->serial & 1u;
    if (slot_path(path, executable, store->profile, slot)) return -1;
    /* The successor may be readable after a failed sync. Inspect the last
       confirmed slot, whose serial has not advanced on that failed write. */
    int found = read_slot(path, store->profile, slot, &disk);
    if (found < 0 || (!found && store->serial) || (found && disk.serial != store->serial)) return -1;
    if (!contains_episode(&disk.queue, release, source, episode)) return 0;
    /* A confirmed automatic watch still exists in the old disk snapshot.
       Make its removal durable before sending an explicit unwatch. */
    return history_store_persist(store, executable);
}
