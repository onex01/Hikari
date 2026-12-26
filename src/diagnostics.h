#ifndef HIKARI_DIAGNOSTICS_H
#define HIKARI_DIAGNOSTICS_H

#include <stddef.h>

typedef struct { size_t used, peak, arena, reserved; } HeapStats;
HeapStats diagnostics_heap(int reset_peak);
void diagnostics_sample_heap(void);

#endif
