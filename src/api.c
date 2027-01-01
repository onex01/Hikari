#include "api.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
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

unsigned int utf8_next(const unsigned char **text)
{
    const unsigned char *p = *text;
    unsigned int cp = *p++;
    unsigned int bytes = cp >= 0xc2 && cp <= 0xdf ? 1 :
                         cp >= 0xe0 && cp <= 0xef ? 2 : cp >= 0xf0 && cp <= 0xf4 ? 3 : 0;
    static const unsigned int minimum[] = { 0, 0x80, 0x800, 0x10000 };
    if (bytes) {
        cp &= 0x7f >> (bytes + 1);
        unsigned int remaining = bytes;
        while (remaining && (*p & 0xc0) == 0x80) {
            cp = (cp << 6) | (*p++ & 63);
            --remaining;
        }
        if (remaining || cp < minimum[bytes] || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
    } else if (cp >= 0x80) cp = 0xfffd;
    *text = p;
    return cp;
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

int token_file_logout(const char *executable)
{
    static const char *const files[] = {
        "config/token.txt.tmp", "config/token.txt.bak", "config/profile.txt", "config/token.txt"
    };
    char path[TOKEN_PATH_CAPACITY];
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        if (token_path(executable, files[i], path)) return -1;
        if (remove(path) && errno != ENOENT) return -1;
    }
    return 0;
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
static size_t json_used;
static atomic_size_t json_peak;
static void *json_alloc(size_t size)
{
    if (size > JSON_MEMORY_LIMIT - json_used ||
        sizeof(Allocation) > JSON_MEMORY_LIMIT - json_used - size) return NULL;
    Allocation *p = malloc(sizeof(*p) + size);
    if (!p) return NULL;
    p->size = size;
    json_used += sizeof(*p) + size;
    if (json_used > atomic_load_explicit(&json_peak, memory_order_relaxed))
        atomic_store_explicit(&json_peak, json_used, memory_order_relaxed);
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
size_t api_json_peak(void) { return atomic_load_explicit(&json_peak, memory_order_relaxed); }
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
int api_http_auth_denied(int status)
{
    return status == 401 || status == 403;
}

int api_response_auth_denied(int http_status, int json_code)
{
    return api_http_auth_denied(http_status) ||
           (http_status == 200 && (json_code == 401 || json_code == 402 || json_code == 403));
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

void utf8_copy(char *out, size_t capacity, const char *text)
{
    if (!capacity) return;
    size_t length = strlen(text);
    if (length >= capacity) {
        length = capacity - 1;
        while (length && ((unsigned char)text[length] & 0xc0) == 0x80) --length;
    }
    memcpy(out, text, length);
    out[length] = 0;
}

static void read_text(const cJSON *item, const char *key, char *out, size_t capacity)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(item, key);
    utf8_copy(out, capacity, cJSON_IsString(value) ? value->valuestring : "");
}

static void release_fields(const cJSON *item, Release *release)
{
    const char *title = ascii_title(item);
    snprintf(release->title, sizeof(release->title), "%s", title ? title : "");
    read_text(item, "title_ru", release->title_ru, sizeof(release->title_ru));
    if (!title && !release->title_ru[0]) {
        read_text(item, "title_original", release->title_ru, sizeof(release->title_ru));
        if (!release->title_ru[0]) read_text(item, "title_alt", release->title_ru, sizeof(release->title_ru));
    }
    read_text(item, "image", release->image, sizeof(release->image));
    release->year[0] = 0;
    const cJSON *year = cJSON_GetObjectItemCaseSensitive(item, "year");
    if (cJSON_IsString(year) && strlen(year->valuestring) == 4 &&
        strspn(year->valuestring, "0123456789") == 4)
        memcpy(release->year, year->valuestring, sizeof(release->year));
    release->episodes_released = episode_count(item, "episodes_released");
    release->episodes_total = episode_count(item, "episodes_total");
}

static void add_releases(const cJSON *array, Catalog *catalog, unsigned int section)
{
        const cJSON *entry;
        cJSON_ArrayForEach(entry, array) {
            const cJSON *nested = cJSON_GetObjectItemCaseSensitive(entry, "release");
            const cJSON *item = cJSON_IsObject(nested) ? nested : entry;
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
            if (!cJSON_IsObject(item) || !cJSON_IsNumber(id) ||
                !(id->valuedouble > 0 && id->valuedouble <= INT_MAX) ||
                id->valuedouble != id->valueint) continue;
            int duplicate = 0;
            for (size_t i = 0; i < catalog->count; ++i) {
                if (catalog->items[i].id == id->valueint) {
                    catalog->items[i].sections |= section;
                    duplicate = 1;
                    break;
                }
            }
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
            release->sections = section;
            release_fields(item, release);
        }
}

int api_catalog(const cJSON *root, Catalog *catalog)
{
    static const char *const keys[] = { "recommendations", "watching", "discussing" };
    static const unsigned int sections[] = { DISCOVER_RECOMMENDED, DISCOVER_WATCHING, DISCOVER_DISCUSSING };
    int code, arrays = 0;
    catalog->count = 0;
    catalog->truncated = 0;
    catalog->unavailable = 0;
    catalog->recommendations_page = -1;
    if (api_code(root, &code) || code != 0) return -1;
    const cJSON *page = cJSON_GetObjectItemCaseSensitive(root, "recommendations_page");
    if (cJSON_IsNumber(page) && page->valueint >= 0 && page->valueint < 9999 && page->valueint == page->valuedouble)
        catalog->recommendations_page = page->valueint;
    for (size_t k = 0; k < 3; ++k) {
        const cJSON *array = cJSON_GetObjectItemCaseSensitive(root, keys[k]);
        if (!array) continue;
        if (!cJSON_IsArray(array)) return -1;
        ++arrays;
        add_releases(array, catalog, sections[k]);
    }
    return arrays ? 0 : -1;
}

int api_catalog_page(const cJSON *root, Catalog *catalog, int page, int *has_next, int *total)
{
    int code;
    if (api_code(root, &code) || code != 0) return -1;
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "content");
    if (!items) items = cJSON_GetObjectItemCaseSensitive(root, "releases");
    if (!items) items = cJSON_GetObjectItemCaseSensitive(root, "recommendations");
    if (!cJSON_IsArray(items)) return -1;
    const cJSON *count = cJSON_GetObjectItemCaseSensitive(root, "total_count");
    *total = cJSON_IsNumber(count) && count->valueint >= 0 && count->valuedouble == count->valueint
        ? count->valueint : -1;
    const cJSON *pages = cJSON_GetObjectItemCaseSensitive(root, "total_page_count");
    catalog->count = 0;
    catalog->truncated = 0;
    catalog->unavailable = 0;
    add_releases(items, catalog, 0);
    int count_items = cJSON_GetArraySize(items);
    *has_next = 0;
    if (count_items > 0 && cJSON_IsNumber(pages) && pages->valueint > 0 &&
        pages->valuedouble == pages->valueint)
        *has_next = page < pages->valueint;
    else if (count_items > 0 && *total >= 0)
        *has_next = (long long)(page + 1LL) * count_items < *total;
    else if (count_items > 0) *has_next = 1;
    const cJSON *last = cJSON_GetObjectItemCaseSensitive(root, "last");
    if (cJSON_IsBool(last)) *has_next = count_items > 0 && !cJSON_IsTrue(last);
    return 0;
}

int api_episode_watched(const cJSON *episode)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(episode, "is_watched");
    return cJSON_IsBool(value) ? cJSON_IsTrue(value) ? 1 : 2 : 0;
}

int api_profile(const cJSON *root, Profile *profile)
{
    int code;
    if (api_code(root, &code) || code != 0) return -1;
    const cJSON *identity = cJSON_GetObjectItemCaseSensitive(root, "profile");
    if (!cJSON_IsObject(identity)) identity = root;
    const cJSON *login = cJSON_GetObjectItemCaseSensitive(identity, "login");
    if (cJSON_IsString(login) && login->valuestring[0])
        utf8_copy(profile->login, sizeof(profile->login), login->valuestring);
    int id = episode_count(identity, "id");
    if (!id) id = episode_count(identity, "@id");
    if (!id) id = episode_count(identity, "profile_id");
    if (!id) id = episode_count(identity, "profileId");
    if (!id) id = episode_count(root, "profile_id");
    if (!id) id = episode_count(root, "profileId");
    const cJSON *session = cJSON_GetObjectItemCaseSensitive(root, "profileToken");
    if (!id) id = episode_count(session, "profileId");
    if (!id) id = episode_count(session, "profile_id");
    if (id) profile->id = id;
    const cJSON *rating = cJSON_GetObjectItemCaseSensitive(root, "rating_score");
    if (!rating) rating = cJSON_GetObjectItemCaseSensitive(identity, "rating_score");
    if (cJSON_IsNumber(rating) && rating->valuedouble == rating->valueint) profile->rating = rating->valueint;
    const cJSON *sponsor = cJSON_GetObjectItemCaseSensitive(root, "is_sponsor");
    if (!sponsor) sponsor = cJSON_GetObjectItemCaseSensitive(identity, "is_sponsor");
    if (cJSON_IsBool(sponsor)) profile->sponsor = cJSON_IsTrue(sponsor);
    static const char *const keys[] = { "watching_count", "plan_count", "completed_count", "hold_on_count", "dropped_count" };
    for (size_t i = 0; i < 5; ++i) {
        if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(identity, keys[i])))
            profile->counts[i] = episode_count(identity, keys[i]);
    }
    if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(identity, "favorite_count")))
        profile->favorites = episode_count(identity, "favorite_count");
    if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(identity, "watched_episode_count")))
        profile->watched = episode_count(identity, "watched_episode_count");
    return 0;
}

int api_login_session(const cJSON *root, char token[TOKEN_CAPACITY], Profile *profile)
{
    *profile = (Profile){ .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
    if (api_login_token(root, token)) return -1;
    const cJSON *identity = cJSON_GetObjectItemCaseSensitive(root, "profile");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(identity, "id");
    /* profileToken.id identifies a session record, never the account. Older
       token-only responses remain usable through the verified lookup flow. */
    if (cJSON_IsObject(identity) && cJSON_IsNumber(id) && id->valuedouble > 0 &&
        id->valuedouble <= INT_MAX && id->valuedouble == id->valueint)
        api_profile(root, profile);
    return 0;
}

ProfileVerification api_own_profile(const cJSON *root, int expected_id, Profile *profile)
{
    int code;
    if (api_code(root, &code)) return PROFILE_UNAVAILABLE;
    if (api_response_auth_denied(200, code)) return PROFILE_AUTH_REQUIRED;
    if (code != 0) return PROFILE_UNAVAILABLE;
    const cJSON *own = cJSON_GetObjectItemCaseSensitive(root, "is_my_profile");
    /* /profile/<id> is the only source of a verified ID. /profile/info,
       search and local settings can only supply a lookup candidate. */
    const cJSON *identity = cJSON_GetObjectItemCaseSensitive(root, "profile");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(identity, "id");
    if (!cJSON_IsTrue(own) || expected_id <= 0 || !cJSON_IsNumber(id) || id->valuedouble != expected_id)
        return PROFILE_REJECTED;
    Profile candidate = *profile;
    if (api_profile(root, &candidate) || candidate.id != expected_id) return PROFILE_REJECTED;
    *profile = candidate;
    return PROFILE_CONFIRMED;
}

int api_profile_invalidates(int active_id, int requested_id, ProfileVerification result)
{
    return active_id > 0 && (result == PROFILE_AUTH_REQUIRED ||
           (result == PROFILE_REJECTED && active_id == requested_id));
}

int api_profile_search_id(const cJSON *root, const char *login)
{
    int code;
    if (!login || !*login || api_code(root, &code) || code != 0) return 0;
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "content");
    if (!cJSON_IsArray(items)) return 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, items) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "login");
        if (cJSON_IsString(name) && !strcmp(name->valuestring, login))
            return episode_count(item, "id");
    }
    return 0;
}

int api_release_details(const cJSON *root, int expected_id, ReleaseDetails *details)
{
    int code;
    if (api_code(root, &code) || code != 0) return -1;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "release");
    if (!cJSON_IsObject(item) || episode_count(item, "id") != expected_id) return -1;
    memset(details, 0, sizeof(*details));
    details->release.id = expected_id;
    release_fields(item, &details->release);
    read_text(item, "description", details->description, sizeof(details->description));
    read_text(item, "genres", details->genres, sizeof(details->genres));
    read_text(item, "studio", details->studio, sizeof(details->studio));
    details->votes = episode_count(item, "vote_count");
    details->comments = episode_count(item, "comment_count");
    if (!details->comments) details->comments = episode_count(item, "comments_count");
    details->list_status = episode_count(item, "profile_list_status");
    const cJSON *grade = cJSON_GetObjectItemCaseSensitive(item, "grade");
    if (cJSON_IsNumber(grade) && grade->valuedouble > 0 && grade->valuedouble <= 10)
        details->rating = grade->valuedouble;
    const cJSON *images = cJSON_GetObjectItemCaseSensitive(item, "screenshot_images");
    if (!cJSON_IsArray(images) || !images->child) images = cJSON_GetObjectItemCaseSensitive(item, "screenshots");
    const cJSON *image;
    if (cJSON_IsArray(images)) cJSON_ArrayForEach(image, images) {
        if (details->screenshot_count == MAX_SCREENSHOTS) break;
        if (cJSON_IsString(image) && strlen(image->valuestring) < IMAGE_URL_CAPACITY &&
            strncmp(image->valuestring, "https://", 8) == 0)
            strcpy(details->screenshots[details->screenshot_count++], image->valuestring);
    }
    return 0;
}

int api_release_comment(const cJSON *root, size_t index, ReleaseComment *comment)
{
    int code;
    if (api_code(root, &code) || code != 0 || index > INT_MAX) return -1;
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "content");
    if (!cJSON_IsArray(items)) return -1;
    const cJSON *item = cJSON_GetArrayItem(items, (int)index);
    if (!cJSON_IsObject(item)) return 0;
    read_text(cJSON_GetObjectItemCaseSensitive(item, "profile"), "login", comment->author, sizeof(comment->author));
    read_text(item, "message", comment->message, sizeof(comment->message));
    comment->spoiler = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "is_spoiler"));
    return 1;
}
