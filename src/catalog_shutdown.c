#include "catalog_shutdown.h"
#include "power_state.h"

enum { RETRY_US = 2000000, MAX_ATTEMPTS = 3 };

int catalog_shutdown_step(CatalogShutdown *state, HistoryStore *history, PlaybackCheckpoint *checkpoint,
                          const char *executable, uint64_t now, int wake_pending)
{
    state->pending = (history->dirty ? SHUTDOWN_OUTBOX : 0) |
                     (checkpoint->played.frames ? SHUTDOWN_CHECKPOINT : 0);
    if (!state->pending) return SHUTDOWN_DONE;
    if (now - state->start >= SHUTDOWN_BUDGET_US) return SHUTDOWN_UNSAVED;
    if (wake_pending || state->attempts >= MAX_ATTEMPTS || now < state->next_attempt) return SHUTDOWN_RETRY;

    ++state->attempts;
    state->next_attempt = now + RETRY_US;
    if ((state->pending & SHUTDOWN_CHECKPOINT) && !playback_flush_checkpoint(executable, checkpoint))
        state->pending &= ~SHUTDOWN_CHECKPOINT;
    if ((state->pending & SHUTDOWN_OUTBOX) && !power_state_wake_pending() &&
        !history_store_persist(history, executable))
        state->pending &= ~SHUTDOWN_OUTBOX;
    return state->pending ? SHUTDOWN_RETRY : SHUTDOWN_DONE;
}
