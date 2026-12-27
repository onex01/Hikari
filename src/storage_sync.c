#include "storage_sync.h"
#include <pspiofilemgr.h>
#include <pspkerror.h>
#include <string.h>

int storage_sync_device(const char *path)
{
    char device[16];
    const char *colon = strchr(path, ':');
    if (!colon || colon - path >= (int)sizeof(device) - 1) return -1;
    size_t length = (size_t)(colon - path) + 1;
    memcpy(device, path, length);
    device[length] = 0;
    int rc = sceIoSync(device, 0);
    if (rc >= 0) return 0;
    int unsupported = rc == (int)SCE_KERNEL_ERROR_NODEV || rc == (int)SCE_KERNEL_ERROR_UNSUP;
    if (unsupported && !strcmp(device, "ms0:")) return sceIoSync("msfat0:", 0) < 0 ? -1 : 0;
    /* Only development host mounts may lack a device sync implementation. */
    if (unsupported && (!strcmp(device, "host0:") || !strcmp(device, "host:"))) return 0;
    return -1;
}
