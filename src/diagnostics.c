#include "diagnostics.h"

#include <malloc.h>
#include <stdatomic.h>

enum { HEAP_BYTES = 12 * 1024 * 1024 };
static atomic_uint peak;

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
