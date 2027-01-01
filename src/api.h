#ifndef HIKARI_API_H
#define HIKARI_API_H
#include <stddef.h>
#include <cjson/cJSON.h>

enum { TOKEN_CAPACITY = 257, CATALOG_LIMIT = 256, HTTP_BODY_LIMIT = 512 * 1024,
       JSON_MEMORY_LIMIT = 6 * 1024 * 1024, IMAGE_URL_CAPACITY = 256, MAX_SCREENSHOTS = 6 };
typedef struct {
    int id;
    char title[96];
    char year[5];
    int episodes_released, episodes_total;
    unsigned int sections;
    char title_ru[128];
    char image[IMAGE_URL_CAPACITY];
} Release;
typedef struct { Release items[CATALOG_LIMIT]; size_t count; int truncated, unavailable, recommendations_page; } Catalog;
enum { DISCOVER_RECOMMENDED = 1, DISCOVER_WATCHING = 2, DISCOVER_DISCUSSING = 4 };
typedef struct {
    char login[96];
    int id, rating, sponsor, counts[5], favorites, watched;
} Profile;
typedef struct {
    Release release;
    char description[1800], genres[220], studio[96];
    char screenshots[MAX_SCREENSHOTS][IMAGE_URL_CAPACITY];
    size_t screenshot_count;
    int votes, comments, list_status;
    double rating;
} ReleaseDetails;
typedef struct { char author[72], message[480]; int spoiler; } ReleaseComment;
enum TokenFileResult { TOKEN_FILE_OK, TOKEN_FILE_MISSING, TOKEN_FILE_IO,
                       TOKEN_FILE_INVALID, TOKEN_FILE_PATH };
void secret_clear(void *data, size_t size);
int url_encode(const char *input, char *output, size_t capacity);
unsigned int utf8_next(const unsigned char **text);
void utf8_copy(char *out, size_t capacity, const char *text);
int token_valid(const char *token);
int token_file_read(const char *executable, char token[TOKEN_CAPACITY]);
int token_file_logout(const char *executable);
int token_file_save(const char *executable, const char *token);
/* Single-threaded bounded parser allocator; freed allocations are wiped. */
void api_json_init(void);
size_t api_json_peak(void);
cJSON *api_json_parse(const char *body, size_t length);
int api_code(const cJSON *root, int *code);
int api_http_auth_denied(int status);
int api_response_auth_denied(int http_status, int json_code);
int api_login_token(const cJSON *root, char token[TOKEN_CAPACITY]);
/* Login identity is an unverified hint paired with this response's token. */
int api_login_session(const cJSON *root, char token[TOKEN_CAPACITY], Profile *profile);
int api_catalog(const cJSON *root, Catalog *catalog);
int api_profile(const cJSON *root, Profile *profile);
typedef enum { PROFILE_CONFIRMED, PROFILE_UNAVAILABLE, PROFILE_REJECTED, PROFILE_AUTH_REQUIRED } ProfileVerification;
ProfileVerification api_own_profile(const cJSON *root, int expected_id, Profile *profile);
int api_profile_invalidates(int active_id, int requested_id, ProfileVerification result);
int api_profile_search_id(const cJSON *root, const char *login);
/* 0 means unknown, 1 watched, 2 explicitly unwatched. */
int api_episode_watched(const cJSON *episode);
int api_catalog_page(const cJSON *root, Catalog *catalog, int page, int *has_next, int *total);
int api_release_details(const cJSON *root, int expected_id, ReleaseDetails *details);
int api_release_comment(const cJSON *root, size_t index, ReleaseComment *comment);
#endif
