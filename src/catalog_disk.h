#ifndef HIKARI_CATALOG_DISK_H
#define HIKARI_CATALOG_DISK_H

#include <stddef.h>

/* Release 0 is the overview. Reads require a fresh entry for the verified profile. */
int catalog_disk_read(const char *executable, int profile, int release, void *data, size_t size);
void catalog_disk_write(const char *executable, int profile, int release, const void *data, size_t size);
void catalog_disk_forget(const char *executable, int release);
void catalog_disk_clear(const char *executable);

#endif
