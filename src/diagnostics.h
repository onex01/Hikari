#ifndef HIKARI_DIAGNOSTICS_H
#define HIKARI_DIAGNOSTICS_H

#include <stddef.h>
#include <stdint.h>

typedef struct { size_t used, peak, arena, reserved; } HeapStats;
HeapStats diagnostics_heap(int reset_peak);
void diagnostics_sample_heap(void);

enum { TRACE_MAIN, TRACE_VIDEO, TRACE_WIFI, TRACE_STREAM, TRACE_LANES };
/* Each lane has one owner. Words are step, result, update count, reserved.
   These RAM-only markers remain readable through PSPLink if a call stalls. */
extern volatile uint32_t hikari_sleep_trace[TRACE_LANES][4];
void diagnostics_trace(unsigned lane, unsigned step, int result);

#endif
