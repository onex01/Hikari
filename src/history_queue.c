#include "history_queue.h"
#include <string.h>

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

int history_queue_ready(const HistoryQueue *queue, uint64_t now)
{
    for (int i = 0; i < queue->count; ++i)
        if (queue->entries[i].retry_at <= now) return i;
    return -1;
}

void history_queue_finish(HistoryQueue *queue, int index, HistoryResult result, uint64_t now)
{
    if (result == HISTORY_RETRY) queue->entries[index].retry_at = now + 15000000;
    else remove_entry(queue, index);
}
