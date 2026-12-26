#include "api.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void secret_clear(void *data, size_t size)
{
    volatile unsigned char *p = data;
    while (size--) *p++ = 0;
}

int url_encode(const char *input, char *output, size_t capacity)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = 0;
    for (const unsigned char *p = (const unsigned char *)input; *p; ++p) {
        int plain = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                    (*p >= '0' && *p <= '9') || strchr("-._~", *p) != NULL;
        size_t count = plain ? 1 : 3;
        if (pos + count >= capacity) {
            secret_clear(output, capacity);
            return -1;
        }
        if (plain) output[pos++] = (char)*p;
        else {
            output[pos++] = '%';
            output[pos++] = hex[*p >> 4];
            output[pos++] = hex[*p & 15];
        }
    }
    if (pos >= capacity) return -1;
    output[pos] = '\0';
    return 0;
}

int token_valid(const char *token)
{
    size_t n = strlen(token);
    if (!n || n >= TOKEN_CAPACITY) return 0;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)token[i] <= 32 || (unsigned char)token[i] >= 127) return 0;
    return 1;
}

enum { TOKEN_PATH_CAPACITY = 1024 };

static int token_path(const char *executable, const char *suffix, char path[TOKEN_PATH_CAPACITY])
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash) return -EINVAL;
    size_t dir = (size_t)(slash - executable) + 1;
    if (dir + strlen(suffix) >= TOKEN_PATH_CAPACITY) return -ENAMETOOLONG;
    memcpy(path, executable, dir);
    strcpy(path + dir, suffix);
    return 0;
}

int token_file_read(const char *executable, char token[TOKEN_CAPACITY])
{
    char path[TOKEN_PATH_CAPACITY], raw[TOKEN_CAPACITY + 2] = {0};
    token[0] = '\0';
    if (token_path(executable, "config/token.txt", path)) return TOKEN_FILE_PATH;
    FILE *file = fopen(path, "rb");
    /* Recovery if a FAT replacement was interrupted between renames. */
    if (!file && errno == ENOENT) {
        if (token_path(executable, "config/token.txt.bak", path)) return TOKEN_FILE_PATH;
        file = fopen(path, "rb");
    }
    if (!file) return errno == ENOENT ? TOKEN_FILE_MISSING : TOKEN_FILE_IO;
    size_t n = fread(raw, 1, sizeof(raw), file);
    int failed = ferror(file);
    if (fclose(file) != 0) failed = 1;
    int result = TOKEN_FILE_INVALID;
    if (failed) result = TOKEN_FILE_IO;
    else if (n < sizeof(raw)) {
        if (n && raw[n - 1] == '\n') --n;
        if (n && raw[n - 1] == '\r') --n;
        if (n && n < TOKEN_CAPACITY && memchr(raw, 0, n) == NULL) {
            raw[n] = 0;
            if (token_valid(raw)) {
                memcpy(token, raw, n + 1);
                result = TOKEN_FILE_OK;
            }
        }
    }
    secret_clear(raw, sizeof(raw));
    return result;
}

int token_file_save(const char *executable, const char *token)
{
    char dir[TOKEN_PATH_CAPACITY], path[TOKEN_PATH_CAPACITY];
    char temp[TOKEN_PATH_CAPACITY], backup[TOKEN_PATH_CAPACITY];
    if (!token_valid(token)) return -EINVAL;
    int rc = token_path(executable, "config", dir);
    if (rc) return rc;
    if ((rc = token_path(executable, "config/token.txt", path)) ||
        (rc = token_path(executable, "config/token.txt.tmp", temp)) ||
        (rc = token_path(executable, "config/token.txt.bak", backup))) return rc;
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -errno;

    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -errno;
    char line[TOKEN_CAPACITY];
    size_t length = strlen(token);
    memcpy(line, token, length);
    line[length++] = '\n';
    for (size_t offset = 0; offset < length;) {
        ssize_t written = write(fd, line + offset, length - offset);
        if (written <= 0) {
            rc = written < 0 ? -errno : -EIO;
            break;
        }
        offset += (size_t)written;
    }
    secret_clear(line, sizeof(line));
    if (close(fd) != 0 && rc == 0) rc = -errno;
    if (rc == 0 && rename(temp, path) != 0) {
        rc = -errno;
        struct stat info;
        /* Some FAT implementations refuse to rename over an existing file. */
        if (stat(path, &info) == 0 && S_ISREG(info.st_mode) &&
            (unlink(backup) == 0 || errno == ENOENT) && rename(path, backup) == 0) {
            if (rename(temp, path) == 0) rc = 0;
            else {
                rc = -errno;
                rename(backup, path);
            }
        }
    }
    if (rc != 0) unlink(temp);
    else unlink(backup);
    return rc;
}

typedef union { max_align_t align; size_t size; } Allocation;
static size_t json_used, json_peak;
static void *json_alloc(size_t size)
{
    if (size > JSON_MEMORY_LIMIT - json_used ||
        sizeof(Allocation) > JSON_MEMORY_LIMIT - json_used - size) return NULL;
    Allocation *p = malloc(sizeof(*p) + size);
    if (!p) return NULL;
    p->size = size;
    json_used += sizeof(*p) + size;
    if (json_used > json_peak) json_peak = json_used;
    return p + 1;
}
static void json_free(void *data)
{
    if (!data) return;
    Allocation *p = (Allocation *)data - 1;
    size_t size = sizeof(*p) + p->size;
    json_used -= size;
    secret_clear(p, size);
    free(p);
}
void api_json_init(void)
{
    cJSON_Hooks hooks = { json_alloc, json_free };
    cJSON_InitHooks(&hooks);
}
size_t api_json_peak(void) { return json_peak; }
cJSON *api_json_parse(const char *body, size_t length)
{
    /* Caller supplies length+1 storage, with the last byte explicitly NUL. */
    if (length > HTTP_BODY_LIMIT || memchr(body, 0, length) != NULL) return NULL;
    return cJSON_ParseWithLengthOpts(body, length + 1, NULL, 1);
}
int api_code(const cJSON *root, int *code)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "code");
    if (!cJSON_IsObject(root) || !cJSON_IsNumber(item) ||
        !(item->valuedouble >= INT_MIN && item->valuedouble <= INT_MAX) ||
        item->valuedouble != item->valueint) return -1;
    *code = item->valueint;
    return 0;
}
int api_login_token(const cJSON *root, char token[TOKEN_CAPACITY])
{
    int code;
    token[0] = 0;
    if (api_code(root, &code) || code != 0) return -1;
    const cJSON *profile = cJSON_GetObjectItemCaseSensitive(root, "profileToken");
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(profile, "token");
    if (!cJSON_IsObject(profile) || !cJSON_IsString(item) || !token_valid(item->valuestring)) return -1;
    strcpy(token, item->valuestring);
    return 0;
}

static const char *ascii_title(const cJSON *item)
{
    const char *keys[] = { "title_original", "title_alt", "title_ru" };
    for (size_t k = 0; k < 3; ++k) {
        const cJSON *title = cJSON_GetObjectItemCaseSensitive(item, keys[k]);
        if (!cJSON_IsString(title) || !title->valuestring[0]) continue;
        const unsigned char *p = (const unsigned char *)title->valuestring;
        int readable = 0;
        for (; *p >= 32 && *p < 127; ++p)
            if (*p != ' ') readable = 1;
        if (!*p && readable) return title->valuestring;
    }
    return NULL;
}

static int episode_count(const cJSON *item, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(item, key);
    if (!cJSON_IsNumber(value) || value->valueint < 0 || value->valuedouble != value->valueint)
        return 0;
    return value->valueint;
}

int api_catalog(const cJSON *root, Catalog *catalog)
{
    const char *keys[] = { "recommendations", "watching", "discussing" };
    int code, arrays = 0;
    *catalog = (Catalog){0};
    if (api_code(root, &code) || code != 0) return -1;
    for (size_t k = 0; k < 3; ++k) {
        const cJSON *array = cJSON_GetObjectItemCaseSensitive(root, keys[k]);
        if (!array) continue;
        if (!cJSON_IsArray(array)) return -1;
        arrays++;
        const cJSON *item;
        cJSON_ArrayForEach(item, array) {
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
            if (!cJSON_IsObject(item) || !cJSON_IsNumber(id) ||
                !(id->valuedouble > 0 && id->valuedouble <= INT_MAX) ||
                id->valuedouble != id->valueint) continue;
            int duplicate = 0;
            for (size_t i = 0; i < catalog->count; ++i)
                if (catalog->items[i].id == id->valueint) duplicate = 1;
            if (duplicate) continue;
            int named = 0;
            const char *names[] = { "title_original", "title_alt", "title_ru" };
            for (size_t n = 0; n < 3; ++n) {
                const cJSON *v = cJSON_GetObjectItemCaseSensitive(item, names[n]);
                if (cJSON_IsString(v) && v->valuestring[0]) named = 1;
            }
            if (!named) continue;
            if (catalog->count == CATALOG_LIMIT) {
                catalog->truncated = 1;
                continue;
            }
            Release *release = &catalog->items[catalog->count++];
            release->id = id->valueint;
            const char *title = ascii_title(item);
            snprintf(release->title, sizeof(release->title), "%s", title ? title : "[No Latin title]");
            const cJSON *year = cJSON_GetObjectItemCaseSensitive(item, "year");
            if (cJSON_IsString(year) && strlen(year->valuestring) == 4 &&
                strspn(year->valuestring, "0123456789") == 4)
                memcpy(release->year, year->valuestring, sizeof(release->year));
            release->episodes_released = episode_count(item, "episodes_released");
            release->episodes_total = episode_count(item, "episodes_total");
        }
    }
    return arrays ? 0 : -1;
}
