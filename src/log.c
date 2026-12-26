#include "log.h"

#include <errno.h>
#include <pspiofilemgr.h>
#include <pspkerror.h>
#include <pspkernel.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static SceUID log_fd = -1;
static char log_device[16];
static uint64_t started_us;
static int log_error;

static void sync_log(void)
{
    if (log_device[0] == '\0') return;
    int rc = sceIoSync(log_device, 0);
    /* A mount can support file I/O but not the optional device sync. */
    if (rc == (int)SCE_KERNEL_ERROR_NODEV || rc == (int)SCE_KERNEL_ERROR_UNSUP) {
        log_device[0] = '\0';
        return;
    }
    if (rc < 0 && !log_error) log_error = rc;
}

int hikari_log_open(const char *executable)
{
    static const char filename[] = "hikari.log";
    char path[1024];
    const char *slash = executable != NULL ? strrchr(executable, '/') : NULL;
    if (slash == NULL) return -EINVAL;
    size_t directory = (size_t)(slash - executable) + 1;
    if (directory > sizeof(path) - sizeof(filename))
        return -ENAMETOOLONG;
    memcpy(path, executable, directory);
    memcpy(path + directory, filename, sizeof(filename));

    log_fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0666);
    if (log_fd < 0) return log_fd;
    const char *colon = strchr(path, ':');
    if (colon && (size_t)(colon - path) + 1 < sizeof(log_device))
        memcpy(log_device, path, (size_t)(colon - path) + 1);
    started_us = sceKernelGetSystemTimeWide();
    return 0;
}

void hikari_log(const char *format, ...)
{
    char line[384];
    uint64_t elapsed_ms = ((uint64_t)sceKernelGetSystemTimeWide() - started_us) / 1000;
    int prefix = snprintf(line, sizeof(line), "[%llu ms] ", (unsigned long long)elapsed_ms);
    va_list args;
    va_start(args, format);
    int written = vsnprintf(line + prefix, sizeof(line) - prefix - 1, format, args);
    va_end(args);
    if (written < 0) return;
    size_t length = strlen(line);
    line[length++] = '\n';
    /* PSPLink redirects stdout to the USB console. */
    sceIoWrite(sceKernelStdout(), line, length);
    if (log_fd < 0) return;
    for (size_t offset = 0; offset < length;) {
        int rc = sceIoWrite(log_fd, line + offset, length - offset);
        if (rc <= 0) {
            if (!log_error) log_error = rc < 0 ? rc : -EIO;
            break;
        }
        offset += rc;
    }
}

void hikari_log_sync(void)
{
    if (log_fd >= 0) sync_log();
}

int hikari_log_close(void)
{
    if (log_fd >= 0) {
        int rc = sceIoClose(log_fd);
        log_fd = -1;
        if (rc < 0 && !log_error) log_error = rc;
        sync_log();
    }
    return log_error;
}
