#ifndef HIKARI_CATALOG_SHUTDOWN_H
#define HIKARI_CATALOG_SHUTDOWN_H

#include "history_queue.h"
#include "playback.h"

enum { SHUTDOWN_OUTBOX = 1, SHUTDOWN_CHECKPOINT = 2 };
enum { SHUTDOWN_DONE, SHUTDOWN_RETRY, SHUTDOWN_UNSAVED };
enum { SHUTDOWN_BUDGET_US = 6000000 };
typedef struct {
    uint64_t start, next_attempt;
    unsigned int attempts, pending;
} CatalogShutdown;

/* Call only after joining the network workers. Never write while wake is pending. */
int catalog_shutdown_step(CatalogShutdown *state, HistoryStore *history, PlaybackCheckpoint *checkpoint,
                          const char *executable, uint64_t now, int wake_pending);

#endif
