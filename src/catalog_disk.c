#include "catalog_disk.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

enum { DETAIL_SLOTS = 32, PATH_CAPACITY = 256 };
static const uint32_t format = 0x48434b01;
typedef struct { uint32_t format, profile, release, size, checksum; uint64_t saved; } CacheHeader;

static int cache_path(const char *executable, int release, char path[PATH_CAPACITY], int create)
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash || release < 0 || (size_t)(slash - executable) >= PATH_CAPACITY - 32) return -1;
    int length = snprintf(path, PATH_CAPACITY, "%.*s/cache", (int)(slash - executable), executable);
    if (create) mkdir(path, 0777);
    memcpy(path + length, "/catalog", sizeof("/catalog"));
    if (create) mkdir(path, 0777);
    unsigned slot = release ? 1 + (unsigned)release % DETAIL_SLOTS : 0;
    snprintf(path + length + sizeof("/catalog") - 1, PATH_CAPACITY - length - sizeof("/catalog") + 1,
             "/%02u.dat", slot);
    return 0;
}

/* Detect torn writes and card corruption before interpreting cached structures. */
static uint32_t checksum(const void *data, size_t size)
{
    const unsigned char *bytes = data;
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

int catalog_disk_read(const char *executable, int profile, int release, void *data, size_t size)
{
    char path[PATH_CAPACITY];
    if (profile <= 0 || cache_path(executable, release, path, 0)) return -1;
    FILE *file = fopen(path, "rb");
    if (!file) return -1;
    CacheHeader header;
    time_t now = time(NULL);
    unsigned ttl = release ? 3600 : 300;
    int valid = fread(&header, sizeof(header), 1, file) == 1 &&
        header.format == format && header.profile == (uint32_t)profile && header.release == (uint32_t)release &&
        header.size == size && now > 0 && header.saved <= (uint64_t)now && (uint64_t)now - header.saved < ttl &&
        fread(data, size, 1, file) == 1 && fgetc(file) == EOF && !ferror(file) &&
        header.checksum == checksum(data, size);
    fclose(file);
    if (!valid) memset(data, 0, size);
    return valid ? 0 : -1;
}

void catalog_disk_write(const char *executable, int profile, int release, const void *data, size_t size)
{
    char path[PATH_CAPACITY], temporary[PATH_CAPACITY + sizeof(".part")];
    time_t now = time(NULL);
    if (now <= 0 || profile <= 0 || cache_path(executable, release, path, 1)) return;
    snprintf(temporary, sizeof(temporary), "%s.part", path);
    FILE *file = fopen(temporary, "wb");
    if (!file) return;
    CacheHeader header = { format, (uint32_t)profile, (uint32_t)release, (uint32_t)size, checksum(data, size), (uint64_t)now };
    int ok = fwrite(&header, sizeof(header), 1, file) == 1 && fwrite(data, size, 1, file) == 1;
    if (fclose(file) == 0 && ok && rename(temporary, path) && !remove(path)) rename(temporary, path);
    remove(temporary);
}

void catalog_disk_forget(const char *executable, int release)
{
    char path[PATH_CAPACITY];
    if (!cache_path(executable, release, path, 0)) remove(path);
}

void catalog_disk_clear(const char *executable)
{
    for (int slot = 0; slot <= DETAIL_SLOTS; ++slot) catalog_disk_forget(executable, slot);
}
