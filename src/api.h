#ifndef HIKARI_API_H
#define HIKARI_API_H
#include <stddef.h>
#include <cjson/cJSON.h>

enum { TOKEN_CAPACITY = 257, CATALOG_LIMIT = 256, HTTP_BODY_LIMIT = 512 * 1024,
       JSON_MEMORY_LIMIT = 6 * 1024 * 1024 };
typedef struct {
    int id;
    char title[96];
    char year[5];
    int episodes_released, episodes_total;
} Release;
typedef struct { Release items[CATALOG_LIMIT]; size_t count; int truncated; } Catalog;
enum TokenFileResult { TOKEN_FILE_OK, TOKEN_FILE_MISSING, TOKEN_FILE_IO,
                       TOKEN_FILE_INVALID, TOKEN_FILE_PATH };
void secret_clear(void *data, size_t size);
int url_encode(const char *input, char *output, size_t capacity);
int token_valid(const char *token);
int token_file_read(const char *executable, char token[TOKEN_CAPACITY]);
int token_file_save(const char *executable, const char *token);
/* Single-threaded bounded parser allocator; freed allocations are wiped. */
void api_json_init(void);
size_t api_json_peak(void);
cJSON *api_json_parse(const char *body, size_t length);
int api_code(const cJSON *root, int *code);
int api_login_token(const cJSON *root, char token[TOKEN_CAPACITY]);
int api_catalog(const cJSON *root, Catalog *catalog);
#endif
