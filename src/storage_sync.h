#ifndef HIKARI_STORAGE_SYNC_H
#define HIKARI_STORAGE_SYNC_H

/* Call after closing the file. PSP Memory Stick drivers can expose two names. */
int storage_sync_device(const char *path);

#endif
