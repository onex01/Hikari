#include "home_hubs.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int path_for(const char *executable, const char *name, char path[256])
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash) return -1;
    int n = snprintf(path, 256, "%.*sconfig%s", (int)(slash - executable + 1), executable, name);
    return n >= 0 && n < 256 ? 0 : -1;
}

int home_hub_address(const char *host)
{
    unsigned a, b, c, d;
    int end = 0;
    char canonical[16];
    if (sscanf(host, "%3u.%3u.%3u.%3u%n", &a, &b, &c, &d, &end) != 4 || host[end] ||
        b > 255 || c > 255 || d > 255 ||
        !(a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168))) return 0;
    snprintf(canonical, sizeof(canonical), "%u.%u.%u.%u", a, b, c, d);
    return !strcmp(canonical, host);
}

int home_hub_hostname(const char *host)
{
    if (!*host || strlen(host) >= sizeof(((HubEntry *)0)->host)) return 0;
    size_t label = 0;
    for (const char *p = host; ; ++p) {
        char c = *p;
        if (c == '.' || !c) {
            if (!label || p[-1] == '-') return 0;
            if (!c) return 1;
            label = 0;
        } else {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  (c == '-' && label)) || ++label > 63) return 0;
        }
    }
}

int home_hubs_load(const char *executable, HubList *list)
{
    *list = (HubList){0};
    char path[256];
    if (path_for(executable, "/home-hubs.txt", path)) return -1;
    FILE *file = fopen(path, "r");
    if (!file && errno == ENOENT) {
        if (path_for(executable, "/home-hubs.bak", path)) return -1;
        file = fopen(path, "r");
    }
    int legacy = !file && errno == ENOENT;
    if (legacy) {
        if (path_for(executable, "/home-hub.txt", path)) return -1;
        file = fopen(path, "r");
    }
    if (!file) return errno == ENOENT ? 0 : -1;
    char line[280];
    int rc = 0;
    while (fgets(line, sizeof(line), file)) {
        HubEntry item = {0};
        char tail;
        int n;
        if (line[0] >= '0' && line[0] <= '3' && line[1] == ' ') {
            item.mode = line[0] - '0';
            n = sscanf(line + 2, "%127s %64s %64s %c", item.host, item.key, item.fingerprint, &tail);
        } else n = sscanf(line, "%127s %64s %64s %c", item.host, item.key, item.fingerprint, &tail);
        int old_certificate = !strcmp(item.fingerprint, "legacy");
        int has_key = strspn(item.key, "0123456789abcdef") == 64;
        int has_pin = strspn(item.fingerprint, "0123456789abcdef") == 64;
        int valid = 0;
        if (legacy) valid = n == 2 && item.mode == HUB_PINNED && has_key && home_hub_address(item.host);
        else if (n == 3) {
            if (item.mode == HUB_PINNED) valid = has_key && home_hub_address(item.host) && (old_certificate || has_pin);
            else if (item.mode == HUB_HOME) valid = home_hub_address(item.host) && has_pin && !strcmp(item.key, "-");
            else if (item.mode == HUB_OPEN) valid = home_hub_hostname(item.host) && !strcmp(item.key, "-") && !strcmp(item.fingerprint, "-");
            else if (item.mode == HUB_CLOSED) valid = home_hub_hostname(item.host) && has_key && !strcmp(item.fingerprint, "-");
        }
        if (list->count == HOME_HUB_LIMIT || !valid) { rc = -1; break; }
        if (old_certificate) item.fingerprint[0] = 0;
        if (!strcmp(item.key, "-")) item.key[0] = 0;
        if (!strcmp(item.fingerprint, "-")) item.fingerprint[0] = 0;
        list->entries[list->count++] = item;
    }
    if (ferror(file)) rc = -1;
    fclose(file);
    return rc;
}

int home_hubs_save(const char *executable, const HubList *list)
{
    char path[256], temp[256], backup[256];
    if (path_for(executable, "", path) || (mkdir(path, 0700) && errno != EEXIST) ||
        path_for(executable, "/home-hubs.txt", path) || path_for(executable, "/home-hubs.tmp", temp) ||
        path_for(executable, "/home-hubs.bak", backup)) return -1;
    FILE *file = fopen(temp, "w");
    if (!file) return -1;
    int rc = 0;
    for (int i = 0; i < list->count; ++i) {
        const HubEntry *item = &list->entries[i];
        if (fprintf(file, "%d %s %s %s\n", item->mode, item->host, item->key[0] ? item->key : "-",
                    item->fingerprint[0] ? item->fingerprint : item->mode == HUB_PINNED ? "legacy" : "-") < 0) rc = -1;
    }
    if (fclose(file) || rc) { remove(temp); return -1; }
    if (!rename(temp, path)) return 0;
    /* The PSP filesystem may refuse to replace an existing destination. */
    if ((remove(backup) && errno != ENOENT) || rename(path, backup)) { remove(temp); return -1; }
    if (rename(temp, path)) {
        rename(backup, path);
        remove(temp);
        return -1;
    }
    remove(backup);
    return 0;
}

int home_hub_certificate(const char *executable, char certificate[4096])
{
    char path[256];
    if (path_for(executable, "/home-hub.pem", path)) return -1;
    FILE *file = fopen(path, "rb");
    if (!file) return -1;
    size_t n = fread(certificate, 1, 4096, file);
    int ok = n && n < 4096 && feof(file) && !ferror(file) && !memchr(certificate, 0, n);
    fclose(file);
    if (!ok) return -1;
    certificate[n] = 0;
    return 0;
}
