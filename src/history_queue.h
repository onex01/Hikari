#ifndef HIKARI_HISTORY_QUEUE_H
#define HIKARI_HISTORY_QUEUE_H

#include <stdint.h>

enum { HISTORY_QUEUE_LIMIT = 8 };
typedef enum { HISTORY_RECORDED, HISTORY_RETRY, HISTORY_AUTH_REQUIRED } HistoryResult;

typedef struct {
    int release, source, episode;
    uint64_t retry_at;
} HistoryEntry;

typedef struct {
    HistoryEntry entries[HISTORY_QUEUE_LIMIT];
    int count, auth_blocked;
    uint64_t next_dispatch;
} HistoryQueue;

/* Single owner, after Anixart has confirmed the current profile. No token on disk. */
typedef struct {
    HistoryQueue queue;
    int profile, loaded, dirty;
    uint32_t serial; /* Baseline loaded from disk, advanced only after successful sync. */
} HistoryStore;

int history_queue_push(HistoryQueue *queue, int release, int source, int episode);
typedef enum { HISTORY_UNAVAILABLE, HISTORY_ALLOW, HISTORY_REPLACE_OLDEST, HISTORY_WAIT_STORAGE } HistoryPlayback;
int history_pending_count(const HistoryStore *store, int profile);
HistoryPlayback history_playback_policy(const HistoryStore *store, int profile, int release);
int history_queue_ready(const HistoryQueue *queue, uint64_t now);
uint64_t history_queue_due_at(const HistoryQueue *queue);
int history_queue_dispatch(const HistoryQueue *queue, uint64_t now, int foreground_pending);
void history_queue_finish(HistoryQueue *queue, int index, HistoryResult result, uint64_t now);
void history_queue_reauthorize(HistoryQueue *queue);
HistoryResult history_result_from_response(int http_status, int api_code);
int history_store_load(HistoryStore *store, const char *executable, int profile);
int history_store_reload(HistoryStore *store, const char *executable);
int history_store_save(HistoryStore *store, const char *executable);
int history_store_persist(HistoryStore *store, const char *executable);
/* 0 ready, 1 matching write pending, -1 cannot make its removal durable. */
int history_store_prepare_unwatch(HistoryStore *store, const char *executable,
                                  int release, int source, int episode);
int history_store_rebind(HistoryStore *store, const char *executable, int profile);

#endif
