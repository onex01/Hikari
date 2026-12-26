#include "settings.h"

#include <mbedtls/sha256.h>
#include <psputility.h>
#include <stdio.h>
#include <string.h>

static int path_for(const char *executable, const char *name, char path[256])
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash) return -1;
    size_t length = (size_t)(slash - executable + 1);
    if (length + strlen(name) >= 256) return -1;
    memcpy(path, executable, length);
    strcpy(path + length, name);
    return 0;
}

void settings_load(Settings *settings, const char *executable)
{
    *settings = (Settings){ LANGUAGE_SYSTEM, 1, 1, executable };
    char path[256], line[80];
    if (path_for(executable, "settings.ini", path) != 0) return;
    FILE *file = fopen(path, "r");
    if (!file) return;
    while (fgets(line, sizeof(line), file)) {
        if (!strcmp(line, "language=ru\n")) settings->language = LANGUAGE_RUSSIAN;
        else if (!strcmp(line, "language=en\n")) settings->language = LANGUAGE_ENGLISH;
        else if (!strcmp(line, "artwork=0\n") || !strcmp(line, "list_posters=0\n")) settings->list_posters = 0;
        else if (!strcmp(line, "spoilers=1\n")) settings->hide_spoilers = 0;
    }
    fclose(file);
}

int settings_save(const Settings *settings)
{
    static const char *const languages[] = { "system", "ru", "en" };
    char path[256];
    if (path_for(settings->executable, "settings.ini", path) != 0) return -1;
    FILE *file = fopen(path, "w");
    if (!file) return -1;
    int rc = fprintf(file, "language=%s\nlist_posters=%d\nspoilers=%d\n", languages[settings->language],
                     settings->list_posters, !settings->hide_spoilers);
    return fclose(file) == 0 && rc > 0 ? 0 : -1;
}

const char *ui_string(const Settings *settings, const char *ru, const char *en)
{
    static int system_russian = -1;
    if (settings->language == LANGUAGE_RUSSIAN) return ru;
    if (settings->language == LANGUAGE_ENGLISH) return en;
    if (system_russian < 0) {
        int language = PSP_SYSTEMPARAM_LANGUAGE_ENGLISH;
        sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &language);
        system_russian = language == PSP_SYSTEMPARAM_LANGUAGE_RUSSIAN;
    }
    return system_russian ? ru : en;
}

static int token_fingerprint(const char *token, char hex[65])
{
    unsigned char digest[32];
    if (mbedtls_sha256_ret((const unsigned char *)token, strlen(token), digest, 0)) return -1;
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    return 0;
}

int profile_id_load(const char *executable, const char *token)
{
    char path[256], stored[65], expected[65];
    if (path_for(executable, "config/profile.txt", path) || token_fingerprint(token, expected)) return 0;
    FILE *file = fopen(path, "r");
    if (!file) return 0;
    char line[96];
    int id = 0;
    if (!fgets(line, sizeof(line), file) || sscanf(line, "%64[0-9a-f] %d", stored, &id) != 2 ||
        strcmp(stored, expected) != 0 || id <= 0) id = 0;
    fclose(file);
    return id;
}

void profile_id_save(const char *executable, const char *token, int id)
{
    char path[256], hash[65];
    if (id <= 0 || path_for(executable, "config/profile.txt", path) || token_fingerprint(token, hash)) return;
    FILE *file = fopen(path, "w");
    if (!file) return;
    fprintf(file, "%s %d\n", hash, id);
    fclose(file);
}
