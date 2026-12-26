#include "log.h"

#include <errno.h>
#include <pspkernel.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static FILE *log_file;
static uint64_t started_us;

int hikari_log_open(const char *executable)
{
    static const char filename[] = "hikari.log";
    char path[1024];
    const char *slash = executable != NULL ? strrchr(executable, '/') : NULL;
    size_t directory = slash != NULL ? (size_t)(slash - executable) + 1 : 0;
    if (directory > sizeof(path) - sizeof(filename))
        return -ENAMETOOLONG;
    if (directory != 0)
        memcpy(path, executable, directory);
    memcpy(path + directory, filename, sizeof(filename));

    log_file = fopen(path, "w");
    if (log_file == NULL)
        return -errno;
    started_us = sceKernelGetSystemTimeWide();
    return 0;
}

void hikari_log(const char *format, ...)
{
    if (log_file == NULL)
        return;
    uint64_t elapsed_ms = ((uint64_t)sceKernelGetSystemTimeWide() - started_us) / 1000;
    fprintf(log_file, "[%llu ms] ", (unsigned long long)elapsed_ms);
    va_list args;
    va_start(args, format);
    vfprintf(log_file, format, args);
    va_end(args);
    fputc('\n', log_file);
    fflush(log_file);
}

void hikari_log_close(void)
{
    if (log_file != NULL) {
        fclose(log_file);
        log_file = NULL;
    }
}
