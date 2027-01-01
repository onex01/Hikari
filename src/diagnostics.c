#include "diagnostics.h"

#include <malloc.h>
#include <stdatomic.h>

enum { HEAP_BYTES = 12 * 1024 * 1024 };
static atomic_uint peak;
volatile uint32_t hikari_sleep_trace[TRACE_LANES][4] __attribute__((aligned(64)));

void diagnostics_trace(unsigned lane, unsigned step, int result)
{
    if (lane >= TRACE_LANES) return;
    hikari_sleep_trace[lane][1] = (uint32_t)result;
    ++hikari_sleep_trace[lane][2];
    atomic_signal_fence(memory_order_release);
    hikari_sleep_trace[lane][0] = step;
}

HeapStats diagnostics_heap(int reset_peak)
{
    struct mallinfo heap = mallinfo();
    unsigned int observed = atomic_load_explicit(&peak, memory_order_relaxed);
    if (reset_peak) {
        observed = heap.uordblks;
        atomic_store_explicit(&peak, observed, memory_order_relaxed);
    } else {
        while (heap.uordblks > observed &&
               !atomic_compare_exchange_weak_explicit(&peak, &observed, heap.uordblks,
                                                      memory_order_relaxed, memory_order_relaxed)) {}
        if (heap.uordblks > observed) observed = heap.uordblks;
    }
    return (HeapStats){ heap.uordblks, observed, heap.arena, HEAP_BYTES };
}

void diagnostics_sample_heap(void)
{
    diagnostics_heap(0);
}
