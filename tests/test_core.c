#include "api.h"
#include "http_response.h"
#include "playback.h"
#include "tilefinch_media.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct { const char *data; size_t length, pos, step; int error; } Input;
static int read_input(void *ctx, unsigned char *buffer, size_t capacity)
{
    Input *in = ctx;
    size_t n = in->length - in->pos;
    if (!n) return in->error;
    if (n > in->step) n = in->step;
    if (n > capacity) n = capacity;
    memcpy(buffer, in->data + in->pos, n);
    in->pos += n;
    return (int)n;
}
static void http_case(const char *data, size_t capacity, const char *expected, int error)
{
    for (size_t step = 1; step <= 1030; step += 7) {
        Input in = { data, strlen(data), 0, step, error };
        char body[128] = {0};
        HttpResponse response;
        int io;
        const char *message = http_read_response(read_input, &in, &response, body, capacity, &io);
        if (expected) {
            assert(!message && io == 0 && response.status == 200);
            assert(response.length == strlen(expected));
            assert(!memcmp(body, expected, response.length));
        } else assert(message || io < 0);
    }
}
static cJSON *parse(const char *text) { return api_json_parse(text, strlen(text)); }
static void json_tests(void)
{
    Catalog catalog;
    char token[TOKEN_CAPACITY];
    int code;
    cJSON *root = parse("{\"code\":401}");
    assert(api_code(root, &code) == 0 && code == 401);
    assert(api_catalog(root, &catalog) < 0);
    assert(api_login_token(root, token) < 0);
    cJSON_Delete(root);
    root = parse("{\"code\":0,\"recommendations\":[{\"id\":9,\"title_original\":\"Recommended\"}],\"watching\":[{\"id\":9,\"title_original\":\"Duplicate\"},{\"id\":10,\"title_original\":\"Watching\"}]}");
    assert(api_catalog(root, &catalog) == 0 && catalog.count == 2);
    assert(catalog.items[0].id == 9 && !strcmp(catalog.items[0].title, "Recommended"));
    cJSON_Delete(root);
    const char *bad[] = { "{}", "{\"code\":\"0\"}", "{\"code\":0.5}",
        "{\"code\":0}", "{\"code\":0,\"profileToken\":{}}",
        "{\"code\":0,\"profileToken\":{\"token\":42}}",
        "{\"code\":0,\"profileToken\":{\"token\":\"\"}}" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        root = parse(bad[i]);
        assert(root && api_login_token(root, token) < 0);
        cJSON_Delete(root);
    }
    root = parse("{\"code\":0,\"profileToken\":{\"token\":\"test&=+%\"}}");
    assert(api_login_token(root, token) == 0 && !strcmp(token, "test&=+%"));
    cJSON_Delete(root);
    root = parse("{\"code\":0,\"recommendations\":[],\"watching\":["
        "{\"id\":1,\"title_ru\":\"Название\",\"title_original\":\"First\",\"year\":\"2025\",\"episodes_released\":6,\"episodes_total\":12},"
        "{\"id\":2,\"title_original\":\"日本語\",\"title_alt\":\"Second\",\"year\":\"20x5\",\"episodes_released\":2.5,\"episodes_total\":-2},"
        "{\"id\":3,\"title_ru\":\"Название\"},"
        "{\"id\":0,\"title_original\":\"Bad\"},"
        "{\"id\":4},{\"id\":1.5,\"title_original\":\"Bad\"},null],"
        "\"discussing\":[{\"id\":1,\"title_original\":\"Duplicate\"},"
        "{\"id\":5,\"title_original\":\"Fifth\"}],"
        "\"interesting\":[{\"id\":6,\"title_original\":\"Not a release\"}]}");
    assert(api_catalog(root, &catalog) == 0 && catalog.count == 4);
    assert(!strcmp(catalog.items[0].title, "First"));
    assert(!strcmp(catalog.items[0].title_ru, "Название"));
    assert(catalog.items[0].sections == (DISCOVER_WATCHING | DISCOVER_DISCUSSING));
    assert(!strcmp(catalog.items[0].year, "2025"));
    assert(catalog.items[0].episodes_released == 6 && catalog.items[0].episodes_total == 12);
    assert(!strcmp(catalog.items[1].title, "Second"));
    assert(!catalog.items[1].year[0] && !catalog.items[1].episodes_released && !catalog.items[1].episodes_total);
    assert(!catalog.items[2].title[0] && !strcmp(catalog.items[2].title_ru, "Название"));
    assert(catalog.items[3].id == 5);
    cJSON_Delete(root);
    int next, total;
    root = parse("{\"code\":0,\"content\":[{\"id\":27,\"title_ru\":\"Тайтл\"}],\"total_page_count\":2,\"total_count\":5}");
    assert(api_catalog_page(root, &catalog, 0, &next, &total) == 0 && next && total == 5);
    assert(catalog.count == 1 && catalog.items[0].id == 27 && !catalog.items[0].year[0]);
    assert(api_catalog_page(root, &catalog, 1, &next, &total) == 0 && next);
    assert(api_catalog_page(root, &catalog, 2, &next, &total) == 0 && !next);
    cJSON_Delete(root);
    root = parse("{\"code\":0,\"releases\":[]}");
    assert(api_catalog_page(root, &catalog, 0, &next, &total) == 0 && !catalog.count && !next);
    cJSON_Delete(root);
    root = parse("{\"code\":401,\"content\":[]}");
    assert(api_catalog_page(root, &catalog, 0, &next, &total) < 0);
    cJSON_Delete(root);
    Profile profile = { .rating = -1, .watched = -1 };
    root = parse("{\"code\":0,\"profile\":{\"login\":\"Тест\",\"id\":14,\"watched_episode_count\":7}}");
    assert(api_profile(root, &profile) == 0 && profile.id == 14 && profile.watched == 7);
    cJSON_Delete(root);
    root = parse("{\"code\":0,\"rating_score\":6,\"is_sponsor\":true}");
    assert(api_profile(root, &profile) == 0 && profile.rating == 6 && profile.sponsor);
    assert(profile.id == 14 && !strcmp(profile.login, "Тест"));
    cJSON_Delete(root);
    root = parse("{\"code\":0,\"profile\":{\"id\":14,\"login\":\"⫸ ◤⪔﹄⪓』\",\"rating_score\":10,\"is_sponsor\":false}}");
    assert(api_profile(root, &profile) == 0 && profile.rating == 10 && !profile.sponsor);
    assert(!strcmp(profile.login, "⫸ ◤⪔﹄⪓』"));
    const unsigned char *glyphs = (const unsigned char *)profile.login;
    assert(utf8_next(&glyphs) == 0x2af8 && utf8_next(&glyphs) == ' ' && utf8_next(&glyphs) == 0x25e4);
    assert(utf8_next(&glyphs) == 0x2a94 && utf8_next(&glyphs) == 0xfe44 && utf8_next(&glyphs) == 0x2a93);
    assert(utf8_next(&glyphs) == 0x300f && !*glyphs);
    cJSON_Delete(root);
    ReleaseDetails detail;
    root = parse("{\"code\":0,\"release\":{\"id\":27,\"grade\":4.5,\"vote_count\":7,\"comment_count\":3,"
        "\"description\":\"Сюжет\",\"profile_list_status\":2,\"screenshot_images\":[\"https://s.anixmirai.com/screens/a.jpg\",42]}}");
    assert(api_release_details(root, 27, &detail) == 0 && detail.rating == 4.5 && detail.votes == 7);
    assert(detail.screenshot_count == 1 && detail.list_status == 2 && !strcmp(detail.description, "Сюжет"));
    assert(api_release_details(root, 28, &detail) < 0);
    cJSON_Delete(root);
    ReleaseComment comment;
    root = parse("{\"code\":0,\"content\":[{\"message\":\"Текст\",\"is_spoiler\":true,\"profile\":{\"login\":\"⫸ ◤⪔﹄⪓』\"}}]}");
    assert(api_release_comment(root, 0, &comment) == 1 && comment.spoiler);
    assert(!strcmp(comment.author, "⫸ ◤⪔﹄⪓』") && api_release_comment(root, 1, &comment) == 0);
    cJSON_Delete(root);
    root = parse("{\"code\":0,\"recommendations\":{},\"watching\":[]}");
    assert(api_catalog(root, &catalog) < 0);
    cJSON_Delete(root);
    assert(!parse("{\"code\":0} trailing"));
    assert(!api_json_parse("{}\0junk", 7));

    /* Worst-case many tiny nodes hits allocator cap, rather than the heap. */
    char *large = malloc(HTTP_BODY_LIMIT + 1);
    assert(large);
    size_t n = 0;
    large[n++] = '[';
    for (size_t i = 0; i < 170000; ++i) { large[n++] = '0'; large[n++] = ','; }
    large[n - 1] = ']'; large[n] = 0;
    root = api_json_parse(large, n);
    assert(!root);
    assert(api_json_peak() <= JSON_MEMORY_LIMIT);
    free(large);
    /* An ordinary ~200 KiB response succeeds after the exhausted parse. */
    large = malloc(240000);
    n = (size_t)sprintf(large, "{\"code\":0,\"recommendations\":[");
    for (int i = 1; i <= 2000; ++i)
        n += (size_t)sprintf(large + n, "%s{\"id\":%d,\"title_original\":\"Title %d\",\"description\":\"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\"}", i > 1 ? "," : "", i, i);
    n += (size_t)sprintf(large + n, "]}");
    root = api_json_parse(large, n);
    assert(root && api_catalog(root, &catalog) == 0 && catalog.count == CATALOG_LIMIT);
    assert(catalog.truncated && catalog.items[CATALOG_LIMIT - 1].id == CATALOG_LIMIT);
    cJSON_Delete(root);
    printf("Synthetic catalog: %zu bytes; bounded JSON peak: %zu bytes\n", n, api_json_peak());
    free(large);
}
static void file_tests(void)
{
    char dir[] = "/tmp/opencode/hikari-test-XXXXXX";
    assert(mkdtemp(dir));
    char config[1024], path[1024], executable[1024], token[TOKEN_CAPACITY];
    snprintf(config, sizeof(config), "%s/config", dir);
    snprintf(path, sizeof(path), "%s/config/token.txt", dir);
    snprintf(executable, sizeof(executable), "%s/EBOOT.PBP", dir);
    assert(token_file_read(executable, token) == TOKEN_FILE_MISSING);
    assert(token_file_read("EBOOT.PBP", token) == TOKEN_FILE_PATH);
    assert(token_file_save(executable, "valid&token") == 0);
    assert(token_file_read(executable, token) == TOKEN_FILE_OK && !strcmp(token, "valid&token"));
    assert(token_file_save(executable, "replacement") == 0);
    assert(token_file_save(executable, "bad token") < 0);
    assert(token_file_read(executable, token) == TOKEN_FILE_OK && !strcmp(token, "replacement"));
    char backup[1024];
    snprintf(backup, sizeof(backup), "%s/config/token.txt.bak", dir);
    assert(rename(path, backup) == 0);
    assert(token_file_read(executable, token) == TOKEN_FILE_OK && !strcmp(token, "replacement"));
    assert(token_file_save(executable, "restored") == 0);
    assert(access(backup, F_OK) != 0);
    const char *cases[] = { "abc&=+%\r\n", "", "abc\ndef", "abc def", "abc\r\nextra" };
    for (size_t i = 0; i < 5; ++i) {
        FILE *f = fopen(path, "wb"); assert(f);
        assert(fwrite(cases[i], 1, strlen(cases[i]), f) == strlen(cases[i])); fclose(f);
        assert(token_file_read(executable, token) == (i ? TOKEN_FILE_INVALID : TOKEN_FILE_OK));
    }
    FILE *f = fopen(path, "wb"); assert(f);
    for (int i = 0; i < 256; ++i) fputc('a', f);
    fputs("\r\n", f); fclose(f);
    assert(token_file_read(executable, token) == TOKEN_FILE_OK && strlen(token) == 256);
    f = fopen(path, "ab"); assert(f); fputc('a', f); fclose(f);
    assert(token_file_read(executable, token) == TOKEN_FILE_INVALID);
    f = fopen(path, "wb"); assert(f); fwrite("abc\0def", 1, 7, f); fclose(f);
    assert(token_file_read(executable, token) == TOKEN_FILE_INVALID);
    unlink(path);
    assert(mkdir(path, 0700) == 0);
    assert(token_file_read(executable, token) == TOKEN_FILE_IO);
    assert(token_file_save(executable, "valid") < 0);
    rmdir(path); rmdir(config); rmdir(dir);
}
static uint32_t little_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void video_tests(void)
{
    const char *page = "file:[{\"id\":\"s1\",\"file\":\"[480p]//cache.libria.fun/wrong.m3u8\"},"
        "{\"id\":\"s2\",\"file\":\"[720p]//cache.libria.fun/hi.m3u8,[480p]https:\\/\\/cache.libria.fun\\/low.m3u8?a=1&b=2\"}]";
    char url[VIDEO_URL_SIZE];
    assert(playback_libria_url(page, 2, url) == 0);
    assert(!strcmp(url, "https://cache.libria.fun/low.m3u8?a=1&b=2"));
    assert(playback_libria_url(page, 99, url) == -1);
    assert(!playback_url_valid("https://user@cache.libria.fun/file.m3u8"));
    assert(!playback_media_url("https://cache.libria.fun/page?file=.m3u8"));

    char html[TF_HTML_CAPACITY];
    unsigned char index[TF_INDEX_CAPACITY];
    size_t size;
    int length = tilefinch_media_document("https://cache.libria.fun/low.m3u8?a=1&b=2", html, index, &size);
    assert(length > 0 && (size_t)length == strlen(html));
    assert(strstr(html, "<video controls") && strstr(html, "?a=1&amp;b=2\""));
    assert(!memcmp(index, "TFOFF01", 8) && little_u32(index + 8) == 5 && little_u32(index + 12) == 1);
    assert(little_u32(index + 20) == 1 && little_u32(index + 28) == 4 && little_u32(index + 32) == (uint32_t)length);
    assert(little_u32(index + 128) == strlen("Hikari video"));
    assert(size == 128 + 4 + strlen("Hikari video") + 4 + strlen(TF_STARTUP_URL) + 8);
    assert(tilefinch_media_document("https://site.example/player.html", html, index, &size) == -1);
}

int main(void)
{
    api_json_init();
    http_case("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", 5, "hello", 0);
    http_case("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nhe\r\n3;x=y\r\nllo\r\n0\r\nX-T: yes\r\n\r\n", 5, "hello", 0);
    http_case("HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nhello", 10, NULL, 0);
    http_case("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", 4, NULL, 0);
    http_case("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n6\r\nhello", 10, NULL, 0);
    http_case("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n6\r\nhello!\r\n0\r\n\r\n", 5, NULL, 0);
    http_case("HTTP/1.1 200 OK\r\n\r\nhello", 5, "hello", 0);
    http_case("HTTP/1.1 200 OK\r\n\r\nhello!", 5, NULL, 0);
    http_case("HTTP/1.1 200 OK\r\n\r\nhello", 10, NULL, -7);
    http_case("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n", 5, NULL, 0);
    http_case("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 12\r\n\r\n{\"code\":401}", 12, "{\"code\":401}", 0);
    char encoded[128];
    assert(url_encode("a &=%+я", encoded, sizeof(encoded)) == 0);
    assert(!strcmp(encoded, "a%20%26%3D%25%2B%D1%8F"));
    assert(url_encode("&", encoded, 3) < 0);
    json_tests(); file_tests(); video_tests();
    puts("All HTTP, JSON, URL encoding, token-file and video handoff tests passed.");
    return 0;
}
