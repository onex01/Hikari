#ifndef HIKARI_PROGRESS_H
#define HIKARI_PROGRESS_H

#include <pspkernel.h>
#include <psppower.h>
#include <stdio.h>
#include <string.h>
#include "tilefinch/psp_log.h"

/* The browser runs in Hikari's isolated directory. Only the selected stream
   can update its episode, even if the user navigates to another video. */
void hikari_progress_save(PspMediaSession *media, bool flush, bool ended);

#ifdef HIKARI_PROGRESS_IMPLEMENTATION
void hikari_progress_save(PspMediaSession *media, bool flush, bool ended)
{
    static char stream[512], path[224];
    static bool loaded, finished;
    static unsigned last;
    static uint64_t saved_at;
    if (!media->resume_output_observed || !media->profile_path) return;
    if (!loaded) {
        loaded = true;
        const char *slash = strrchr(media->profile_path, '/');
        if (!slash) return;
        char request[224];
        int length = snprintf(request, sizeof(request), "%.*s/episode.txt",
                              (int)(slash - media->profile_path), media->profile_path);
        if (length < 0 || (size_t)length >= sizeof(request)) return;
        FILE *file = fopen(request, "r");
        if (!file) return;
        int valid = fgets(path, sizeof(path), file) && fgets(stream, sizeof(stream), file);
        fclose(file);
        if (!valid || !strchr(path, '\n')) { path[0] = 0; return; }
        path[strcspn(path, "\r\n")] = 0;
        stream[strcspn(stream, "\r\n")] = 0;
    }
    if (!*path || strcmp(stream, media->source)) return;
    uint64_t now = sceKernelGetSystemTimeWide();
    unsigned seconds = (unsigned)(media->resume_output_us / 1000000);
    if (ended) finished = true;
    if (!flush && saved_at && now - saved_at < 15000000) return;
    if (saved_at && seconds == last && !ended) return;
    FILE *file = fopen(path, "a");
    if (!file) return;
    int written = fprintf(file, "%u %d\n", seconds, finished);
    if (fclose(file) != 0 || written < 0) return;
    last = seconds;
    saved_at = now;
    psp_log_printf("hikari: position=%us ended=%d free=%u largest=%u cpu=%dMHz\n",
                   seconds, finished, (unsigned)sceKernelTotalFreeMemSize(),
                   (unsigned)sceKernelMaxFreeMemSize(), scePowerGetCpuClockFrequencyInt());
}

static void hikari_progress_frame(PspMediaSession *media, bool flush)
{
    hikari_progress_save(media, flush, false);
}

#endif
#endif
