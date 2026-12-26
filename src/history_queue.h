#ifndef HIKARI_HISTORY_QUEUE_H
#define HIKARI_HISTORY_QUEUE_H

#include <stdint.h>

enum { HISTORY_QUEUE_LIMIT = 8 };
typedef enum { HISTORY_RECORDED, HISTORY_RETRY, HISTORY_REJECTED } HistoryResult;

typedef struct {
    int release, source, episode;
    uint64_t retry_at;
} HistoryEntry;

typedef struct {
    HistoryEntry entries[HISTORY_QUEUE_LIMIT];
    int count;
} HistoryQueue;

int history_queue_push(HistoryQueue *queue, int release, int source, int episode);
int history_queue_ready(const HistoryQueue *queue, uint64_t now);
void history_queue_finish(HistoryQueue *queue, int index, HistoryResult result, uint64_t now);

#endif
