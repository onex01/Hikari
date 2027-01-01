#include "api.h"
#include "http_response.h"
#include "playback.h"
#include "native_hls.h"
#include "native_ts.h"
#include "native_avc.h"
#include "home_hubs.h"
#include "catalog_disk.h"
#include "catalog_shutdown.h"
#include "history_queue.h"
#include "native_player.h"
#include "log.h"
#include "power_state.h"
#include "storage_sync.h"
#include "osk.h"
#include <pspiofilemgr.h>
#include <pspkerror.h>
#include <pspthreadman.h>
#include <psppower.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <psputility.h>
#include <psputility_osk.h>
#include <assert.h>
#include <errno.h>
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

static int capture_bytes(void *context, const unsigned char *bytes, size_t size)
{
    char **cursor = context;
    memcpy(*cursor, bytes, size);
    *cursor += size;
    return 0;
}

static void http_keep_alive_tests(void)
{
    static const struct { const char *text; int reusable, io; } cases[] = {
        { "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc", 1, 0 },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\nX-Test: yes\r\n\r\n", 1, 0 },
        { "HTTP/1.1 200 OK\r\nConnection: Keep-Alive,\tCLOSE \r\nContent-Length: 3\r\n\r\nabc", 0, 0 },
        { "HTTP/1.0 200 OK\r\nContent-Length: 3\r\n\r\nabc", 0, 0 },
        { "HTTP/1.1 200 OK\r\n\r\nabc", 0, 0 },
        { "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc EXTRA", 0, 0 },
        { "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\na", 0, -7 },
        { "HTTP/1.1 200 OK\r\nContent-Length: 8\r\n\r\nabc", 0, 0 },
        { "HTTP/1.1 101 Switching Protocols\r\n\r\n", 0, 0 },
        { "HTTP/1.1 204 No Content\r\n\r\n", 1, 0 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        const char *text = cases[i].text;
        Input input = { text, strlen(text), 0, 1024, cases[i].io };
        HttpResponse response;
        char body[3];
        int io;
        const char *message = http_read_response(read_input, &input, &response, body, sizeof(body), &io);
        assert(response.reusable == cases[i].reusable);
        assert(io == cases[i].io);
        if (response.reusable) assert(!message && input.pos == input.length);
    }
}

static void http_range_tests(void)
{
    static const char good[] = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 4-6/7\r\n"
                               "Content-Length: 3\r\n\r\nabc";
    static const char ignored[] = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nxyz";
    static const char bad[] = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 3-5/7\r\n"
                              "Content-Length: 3\r\n\r\nxyz";
    static const char incomplete[] = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 4-6/7\r\n"
                                     "Transfer-Encoding: chunked\r\n\r\n2\r\nab\r\n0\r\n\r\n";
    const HttpRange range = { 4, 10 };
    const char *responses[] = { good, ignored, bad, incomplete };
    for (size_t i = 0; i < sizeof(responses) / sizeof(*responses); ++i) {
        const char *text = responses[i];
        Input input = { text, strlen(text), 0, 3, 0 };
        HttpResponse response;
        char data[4] = "", *cursor = data;
        int io;
        const char *message = http_stream_response(read_input, &input, &response, capture_bytes,
                                                   &cursor, 3, &range, &io);
        if (i == 0) {
            assert(!message && !io && response.status == 206 && response.total == 7);
            assert(response.length == 3 && !strcmp(data, "abc"));
        } else if (i == 1) {
            assert(!message && !response.reusable && cursor == data);
        } else {
            assert(message && !response.reusable);
            if (i == 2) assert(cursor == data);
        }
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
    root = parse("{\"code\":0,\"content\":[{\"release\":{\"id\":41,\"title_ru\":\"First\"}},{\"release\":{\"id\":42,\"title_ru\":\"Second\"}}],\"total_count\":99,\"last\":true}");
    assert(!api_catalog_page(root, &catalog, 0, &next, &total) && !next && total == 99);
    assert(catalog.count == 2 && catalog.items[0].id == 41 && catalog.items[1].id == 42);
    cJSON_Delete(root);
    root = parse("{\"code\":0,\"content\":[{\"id\":41,\"title_ru\":\"First\"}],\"total_count\":1,\"last\":false}");
    assert(!api_catalog_page(root, &catalog, 0, &next, &total) && next);
    cJSON_Delete(root);
    root = parse("{\"is_watched\":true}");
    assert(api_episode_watched(root) == 1);
    cJSON_Delete(root);
    root = parse("{\"is_watched\":false}");
    assert(api_episode_watched(root) == 2);
    cJSON_Delete(root);
    root = parse("{\"is_watched\":\"true\"}");
    assert(!api_episode_watched(root));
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
    root = parse("{\"code\":0,\"content\":[{\"id\":3,\"login\":\"Тест2\"},"
                 "{\"id\":14,\"login\":\"Тест\"}]}");
    assert(api_profile_search_id(root, "Тест") == 14);
    assert(api_profile_search_id(root, "Тес") == 0);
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

static void login_session_tests(void)
{
    static const struct { const char *json; int rc, id; } cases[] = {
        {"{\"code\":0,\"profile\":{\"id\":42,\"login\":\"own\"},\"profileToken\":{\"id\":\"999\",\"token\":\"test-token\"}}", 0, 42},
        {"{\"code\":0,\"profileToken\":{\"id\":\"999\",\"profileId\":999,\"token\":\"test-token\"}}", 0, 0},
        {"{\"code\":0,\"profile\":{\"id\":\"42\"},\"profileToken\":{\"token\":\"test-token\"}}", 0, 0},
        {"{\"code\":0,\"profile\":{\"id\":42.5},\"profileToken\":{\"token\":\"test-token\"}}", 0, 0},
        {"{\"code\":0,\"profile\":{\"id\":0},\"profileToken\":{\"token\":\"test-token\"}}", 0, 0},
        {"{\"code\":0,\"profile\":{\"id\":-42},\"profileToken\":{\"token\":\"test-token\"}}", 0, 0},
        {"{\"code\":0,\"profile\":{\"id\":2147483648},\"profileToken\":{\"token\":\"test-token\"}}", 0, 0},
        {"{\"code\":401,\"profile\":{\"id\":42},\"profileToken\":{\"token\":\"test-token\"}}", -1, 0},
        {"{\"code\":0,\"profile\":{\"id\":42}}", -1, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        Profile profile = { .id = 77, .login = "old", .watched = 99 };
        char token[TOKEN_CAPACITY] = "old-token";
        cJSON *root = parse(cases[i].json);
        assert(api_login_session(root, token, &profile) == cases[i].rc);
        assert(profile.id == cases[i].id && profile.watched == -1);
        assert(!strcmp(profile.login, cases[i].id ? "own" : ""));
        assert(!strcmp(token, cases[i].rc ? "" : "test-token"));
        /* A login hint alone cannot satisfy the fresh ownership contract. */
        if (profile.id) assert(api_own_profile(root, profile.id, &profile) == PROFILE_REJECTED);
        cJSON_Delete(root);
    }
}

static void own_profile_tests(void)
{
    static const struct { const char *json; ProfileVerification status; } cases[] = {
        {"{\"code\":0,\"is_my_profile\":false,\"profile\":{\"id\":42,\"login\":\"other\"}}", PROFILE_REJECTED},
        {"{\"code\":0,\"is_my_profile\":true,\"profile\":{\"id\":43}}", PROFILE_REJECTED},
        {"{\"code\":0,\"is_my_profile\":true,\"profile\":{\"id\":42.5}}", PROFILE_REJECTED},
        {"{\"code\":0,\"profile\":{\"id\":42}}", PROFILE_REJECTED},
        {"{\"code\":0,\"is_my_profile\":1,\"profile\":{\"id\":42}}", PROFILE_REJECTED},
        {"{\"code\":0,\"is_my_profile\":true,\"profile_id\":42}", PROFILE_REJECTED},
        {"{\"code\":401}", PROFILE_AUTH_REQUIRED},
        {"{\"code\":403,\"is_my_profile\":false}", PROFILE_AUTH_REQUIRED},
        {"{\"code\":1,\"is_my_profile\":true,\"profile\":{\"id\":42}}", PROFILE_UNAVAILABLE},
        {"{\"code\":0,\"is_my_profile\":true,\"profile\":{\"id\":42,\"login\":\"own\"}}", PROFILE_CONFIRMED},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        Profile verified = { .watched = -1 };
        cJSON *root = parse(cases[i].json);
        assert(api_own_profile(root, 42, &verified) == cases[i].status);
        if (cases[i].status == PROFILE_CONFIRMED) assert(verified.id == 42 && !strcmp(verified.login, "own"));
        else assert(!verified.id && !verified.login[0] && verified.watched == -1);
        cJSON_Delete(root);
    }
    assert(!api_profile_invalidates(42, 43, PROFILE_REJECTED));
    assert(api_profile_invalidates(42, 42, PROFILE_REJECTED));
    assert(api_profile_invalidates(42, 43, PROFILE_AUTH_REQUIRED));
    assert(!api_profile_invalidates(42, 42, PROFILE_UNAVAILABLE));
    assert(api_response_auth_denied(401, -1) && api_response_auth_denied(403, 0));
    assert(!api_response_auth_denied(402, -1) && !api_response_auth_denied(500, 403));
    assert(api_response_auth_denied(200, 401) && api_response_auth_denied(200, 402) && api_response_auth_denied(200, 403));
}
static void file_tests(void)
{
    char dir[] = "hikari-test-XXXXXX";
    if (!mkdtemp(dir)) { perror("token test directory"); exit(EXIT_FAILURE); }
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
    rmdir(path);
    assert(!token_file_save(executable, "newtoken"));
    assert(!rename(path, backup));
    assert(!token_file_logout(executable));
    assert(token_file_read(executable, token) == TOKEN_FILE_MISSING);
    assert(!token_file_logout(executable));
    rmdir(config); rmdir(dir);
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
    assert(playback_kodik_embed("https://kodikplayer.com/seria/123/abc/720p"));
    assert(!playback_kodik_embed("https://kodikplayer.com.example/seria/123"));

    NativeHlsPlaylist list;
    char master[] = "#EXTM3U\r\n#EXT-X-STREAM-INF:BANDWIDTH=600000\r\nhi.m3u8\r\n"
                    "#EXT-X-STREAM-INF:BANDWIDTH=200000\r\n../low.m3u8\r\n";
    assert(native_hls_parse(&list, "https://cdn.example/path/main.m3u8?x=/a", master, url) == 1);
    assert(!strcmp(url, "https://cdn.example/low.m3u8"));
    char mixed[] = "#EXTM3U\n"
                   "#EXT-X-STREAM-INF:BANDWIDTH=190000,RESOLUTION=640x480,CODECS=\"avc1.64001F,mp4a.40.2\"\nhigh.m3u8\n"
                   "#EXT-X-STREAM-INF:BANDWIDTH=200000\nunknown.m3u8\n"
                   "#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=150000,CODECS=\"mp4a.40.2,avc1.4D401E\",RESOLUTION=640x360,BANDWIDTH=600000\nmain.m3u8\n"
                   "#EXT-X-STREAM-INF:BANDWIDTH=300000,RESOLUTION=480x270,CODECS=\"avc1.42C01E,mp4a.40.2\"\nbaseline.m3u8\n";
    assert(native_hls_parse(&list, "https://cdn.example/main.m3u8", mixed, url) == 1);
    assert(!strcmp(url, "https://cdn.example/baseline.m3u8"));
    char wide[] = "#EXTM3U\n"
                  "#EXT-X-STREAM-INF:BANDWIDTH=200000\nunknown.m3u8\n"
                  "#EXT-X-STREAM-INF:CODECS=\"mp4a.40.2,avc1.4D401E\",RESOLUTION=640x360,BANDWIDTH=600000\nmain.m3u8\n";
    assert(native_hls_parse(&list, "https://cdn.example/main.m3u8", wide, url) == 1);
    assert(!strcmp(url, "https://cdn.example/main.m3u8"));
    char software[] = "#EXTM3U\n"
                      "#EXT-X-STREAM-INF:BANDWIDTH=300000,RESOLUTION=640x480,CODECS=\"avc1.64001F\"\nlow.m3u8\n"
                      "#EXT-X-STREAM-INF:BANDWIDTH=600000,RESOLUTION=640x480,CODECS=\"avc1.64001F\"\nlarge.m3u8\n";
    assert(native_hls_parse(&list, "https://cdn.example/main.m3u8", software, url) == 1);
    assert(!strcmp(url, "https://cdn.example/low.m3u8"));
    assert(avc_hardware_supported(77, 640, 360));
    assert(!avc_hardware_supported(77, 640, 480));
    assert(!avc_hardware_supported(100, 416, 240));
    AvcFrame compatible = {.profile = 66, .level = 30, .width = 480, .height = 272, .references = 3};
    assert(avc_frame_hardware_supported(&compatible));
    compatible.references = 4;
    assert(!avc_frame_hardware_supported(&compatible));
    char body[] = "#EXTM3U\r\n\r\n#EXTINF:2.510,\r\n/a.ts\r\n#EXTINF:3,\r\npart.ts\r\n#EXT-X-ENDLIST";
    assert(!native_hls_parse(&list, "https://cdn.example/path/main.m3u8?x=/a", body, url));
    assert(list.duration == 5510 && native_hls_seek(&list, 3000) == 2510);
    unsigned ms;
    assert(native_hls_next(&list, url, &ms) == 1 && ms == 3000);
    assert(!strcmp(url, "https://cdn.example/path/part.ts"));
    assert(native_hls_next(&list, url, &ms) == 0);
    char encrypted[] = "#EXTM3U\n#EXT-X-KEY:METHOD=AES-128\n#EXTINF:3,\na.ts\n#EXT-X-ENDLIST\n";
    assert(native_hls_parse(&list, "https://cdn.example/path/main.m3u8", encrypted, url) < 0);
    char fragmented[] = "#EXTM3U\n#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:3,\na.m4s\n#EXT-X-ENDLIST\n";
    assert(native_hls_parse(&list, "https://cdn.example/path/main.m3u8", fragmented, url) == HLS_UNSUPPORTED);
    const char growing[] = "#EXTM3U\n#EXT-X-PLAYLIST-TYPE:EVENT\n#EXTINF:2,\na.ts\n#EXTINF:2,\nb.ts\n";
    char event[sizeof(growing)];
    memcpy(event, growing, sizeof(event));
    assert(native_hls_parse(&list, "https://cdn.example/main.m3u8", event, url) < 0);
    memcpy(event, growing, sizeof(event));
    assert(!native_hls_parse_hub(&list, "https://cdn.example/main.m3u8", event, url));
    assert(list.growing && list.duration == 4000 && native_hls_seek(&list, 2000) == 2000);
    assert(native_hls_next(&list, url, &ms) == 1 && !strcmp(url, "https://cdn.example/b.ts"));
    char timed[] = "#EXTM3U\n#EXT-X-PLAYLIST-TYPE:EVENT\n#EXT-X-HIKARI-DURATION:1440000\n#EXTINF:1.001,\nsegment00000.ts\n";
    assert(!native_hls_parse_hub(&list, "https://cdn.example/main.m3u8", timed, url));
    assert(list.growing && list.duration == 1001 && list.total_duration == 1440000);
    char impossible[] = "#EXTM3U\n#EXT-X-HIKARI-DURATION:1\n#EXTINF:4,\na.ts\n";
    assert(native_hls_parse_hub(&list, "https://cdn.example/main.m3u8", impossible, url) < 0);
    char oversized[] = "#EXTM3U\n#EXT-X-HIKARI-DURATION:86400001\n#EXTINF:4,\na.ts\n";
    assert(native_hls_parse_hub(&list, "https://cdn.example/main.m3u8", oversized, url) < 0);
    char empty[] = "#EXTM3U";
    assert(native_hls_parse(&list, "https://cdn.example/path/main.m3u8", empty, url) < 0);

}

static void hub_settings_tests(void)
{
    char folder[] = "hikari-hubs-XXXXXX";
    if (!mkdtemp(folder)) { perror("hub test directory"); exit(EXIT_FAILURE); }
    char executable[128], path[128];
    snprintf(executable, sizeof(executable), "%s/EBOOT.PBP", folder);
    HubList saved = {0}, read;
    assert(!home_hubs_load(executable, &read) && !read.count);
    assert(!home_hub_address("192.168.001.5") && !home_hub_address("8.8.8.8"));
    assert(home_hub_hostname("hub.example.net") && home_hub_hostname("203.0.113.10"));
    assert(!home_hub_hostname("https://hub.example.net") && !home_hub_hostname("hub..example.net"));
    strcpy(saved.entries[0].host, "192.168.1.154");
    memset(saved.entries[0].key, 'a', 64);
    saved.count = 1;
    assert(!home_hubs_save(executable, &saved));
    assert(!home_hubs_load(executable, &read) && read.count == 1 && !read.entries[0].fingerprint[0]);
    strcpy(saved.entries[1].host, "10.0.0.5");
    memset(saved.entries[1].key, 'b', 64);
    memset(saved.entries[1].fingerprint, 'c', 64);
    saved.count = 2;
    assert(!home_hubs_save(executable, &saved));
    assert(!home_hubs_load(executable, &read) && read.count == 2 &&
           !strcmp(read.entries[1].fingerprint, saved.entries[1].fingerprint));
    saved.entries[0].mode = HUB_OPEN;
    strcpy(saved.entries[0].host, "hub.example.net");
    saved.entries[0].key[0] = 0;
    saved.entries[1].mode = HUB_HOME;
    saved.entries[1].key[0] = 0;
    saved.entries[2].mode = HUB_CLOSED;
    strcpy(saved.entries[2].host, "closed.example.net");
    memset(saved.entries[2].key, 'a', 64);
    saved.count = 3;
    assert(!home_hubs_save(executable, &saved));
    assert(!home_hubs_load(executable, &read) && read.count == 3);
    assert(read.entries[0].mode == HUB_OPEN && !strcmp(read.entries[0].host, "hub.example.net") &&
           read.entries[1].mode == HUB_HOME && read.entries[2].mode == HUB_CLOSED &&
           !strcmp(read.entries[2].key, saved.entries[2].key));
    saved.count = 0;
    assert(!home_hubs_save(executable, &saved));
    assert(!home_hubs_load(executable, &read) && !read.count);
    snprintf(path, sizeof(path), "%s/config/home-hubs.txt", folder);
    assert(!unlink(path));
    snprintf(path, sizeof(path), "%s/config", folder);
    assert(!rmdir(path) && !rmdir(folder));
}

static void demux_tests(void)
{
    static unsigned char video[VIDEO_LIMIT], audio[AUDIO_LIMIT];
    NativeTsDemux ts;
    unsigned char packet[TS_PACKET] = {0};
    native_ts_init(&ts, video, audio, NULL, NULL);
    assert(!native_ts_consume(&ts, packet, 17));
    assert(native_ts_finish(&ts) < 0);
    assert(native_ts_consume(&ts, packet + 17, sizeof(packet) - 17) < 0);

    AvcFrame frame = { .packet = video, .sps_size = 1, .pps_size = 1 };
    static const unsigned char idr[] = {0, 0, 1, 0x65, 0x88};
    static const unsigned char expected[] = {0, 0, 0, 2, 0x65, 0x88};
    assert(!avc_sample(&frame, idr, sizeof(idr), 0));
    assert(frame.key && frame.size == sizeof(expected) && !memcmp(video, expected, frame.size));
    assert(avc_sample(&frame, expected, sizeof(expected) - 1, 4) < 0);
}

static void catalog_disk_tests(void)
{
    char dir[] = "hikari-cache-XXXXXX";
    assert(mkdtemp(dir));
    char executable[128], path[128];
    snprintf(executable, sizeof(executable), "%s/EBOOT.PBP", dir);
    const char entry[] = "cached data";
    char result[sizeof(entry)];
    catalog_disk_write(executable, 42, 0, entry, sizeof(entry));
    catalog_disk_write(executable, 42, 5, entry, sizeof(entry));
    assert(catalog_disk_read(executable, 43, 0, result, sizeof(result)) != 0);
    assert(catalog_disk_read(executable, 42, 0, result, sizeof(result)) == 0);
    assert(!memcmp(result, entry, sizeof(result)));
    assert(catalog_disk_read(executable, 42, 37, result, sizeof(result)) != 0);
    assert(catalog_disk_read(executable, 42, 5, result, sizeof(result)) == 0);
    snprintf(path, sizeof(path), "%s/cache/catalog/06.dat", dir);
    FILE *file = fopen(path, "ab");
    assert(file && fputc('x', file) != EOF && fclose(file) == 0);
    assert(catalog_disk_read(executable, 42, 5, result, sizeof(result)) != 0);
    catalog_disk_clear(executable);
    assert(catalog_disk_read(executable, 42, 0, result, sizeof(result)) != 0);
    snprintf(path, sizeof(path), "%s/cache/catalog", dir);
    assert(rmdir(path) == 0);
    snprintf(path, sizeof(path), "%s/cache", dir);
    assert(rmdir(path) == 0);
    assert(rmdir(dir) == 0);
}

static PlaybackResult direct_result, hub_result;
static int direct_status, hub_status;
static unsigned hub_resume, direct_resume;

int native_play(const char *url, unsigned resume, const HomeHub *hub, PlaybackResult *result,
                PlaybackStarted started, void *context)
{
    (void)url;
    *result = hub ? hub_result : direct_result;
    if (hub) hub_resume = resume;
    else direct_resume = resume;
    if (result->frames && started) started(context);
    return hub ? hub_status : direct_status;
}

void hikari_log(const char *format, ...)
{
    (void)format;
}

void hikari_log_sync(void) {}

int sceIoMkdir(const char *path, SceMode mode)
{
    return mkdir(path, mode);
}

static void count_start(void *context)
{
    ++*(int *)context;
}

static void playback_started_tests(void)
{
    const char *url = "https://cdn.example/episode.m3u8";
    const char *executable = "playback/EBOOT.PBP";
    Playback video = { .release = 10, .episode = 7, .count = 1, .choices = {{ .id = 7 }} };
    int starts = 0;
    PlaybackResult played;
    PlaybackCheckpoint checkpoint = {0};
    assert(!mkdir("playback", 0700));

    direct_result = (PlaybackResult){ .frames = 1, .position = 42 };
    direct_status = NATIVE_NEEDS_HUB;
    assert(playback_launch_native(executable, url, &video, count_start, &starts, &played) == VIDEO_HUB_REQUIRED);
    assert(starts == 1 && played.frames == 1);
    assert(!playback_set_checkpoint(&checkpoint, &video, 1, &played));
    assert(!playback_flush_checkpoint(executable, &checkpoint));
    playback_progress(executable, &video, 1);
    assert(video.choices[0].seconds == 42);

    HubList hubs = { .count = 1, .entries = {{ .host = "hub.example.net", .mode = HUB_OPEN }} };
    assert(!home_hubs_save(executable, &hubs));
    hub_status = -1;
    assert(playback_launch_native(executable, url, &video, count_start, &starts, &played) == VIDEO_HUB_ERROR);
    assert(starts == 2 && played.frames == 1);
    assert(hub_resume == 42);
    assert(!playback_set_checkpoint(&checkpoint, &video, 1, &played));
    assert(!playback_flush_checkpoint(executable, &checkpoint));
    playback_progress(executable, &video, 1);
    assert(video.choices[0].seconds == 42);

    hub_result = (PlaybackResult){ .frames = 3, .position = 43 };
    hub_status = 0;
    assert(playback_launch_native(executable, url, &video, count_start, &starts, &played) == VIDEO_OK);
    assert(starts == 3 && played.frames == 3); /* Direct and hub share one notification. */
    assert(!playback_set_checkpoint(&checkpoint, &video, 1, &played));
    assert(!playback_flush_checkpoint(executable, &checkpoint));
    playback_progress(executable, &video, 1);
    assert(video.choices[0].seconds == 43);

    direct_result = hub_result = (PlaybackResult){0};
    hub_status = -1;
    assert(playback_launch_native(executable, url, &video, count_start, &starts, &played) == VIDEO_HUB_ERROR);
    assert(starts == 3 && !played.frames);
}

/* Anixart watched status is set at playback start and must preserve resume. */
static void playback_resume_tests(void)
{
    const char *executable = "resume/EBOOT.PBP";
    Playback video = { .release = 19, .episode = 2, .count = 1,
                       .choices = {{ .id = 2, .remote_watched = 1 }} };
    PlaybackCheckpoint checkpoint = {0};
    PlaybackResult played = { .position = 79, .frames = 1 };
    assert(!mkdir("resume", 0700));
    assert(!playback_set_checkpoint(&checkpoint, &video, 42, &played));
    assert(!playback_flush_checkpoint(executable, &checkpoint));
    assert(!playback_progress(executable, &video, 42));
    assert(video.choices[0].watched && !video.choices[0].local_completed);
    direct_status = 0;
    direct_result = (PlaybackResult){0};
    assert(playback_launch_native(executable, "https://cdn.example/video.mp4", &video,
                                  NULL, NULL, &played) == VIDEO_OK);
    assert(direct_resume == 79);

    played = (PlaybackResult){ .position = 1400, .frames = 1, .completed = 1 };
    assert(!playback_set_checkpoint(&checkpoint, &video, 42, &played));
    assert(!playback_flush_checkpoint(executable, &checkpoint));
    assert(!playback_progress(executable, &video, 42));
    assert(video.choices[0].local_completed);
    assert(playback_launch_native(executable, "https://cdn.example/video.mp4", &video,
                                  NULL, NULL, &played) == VIDEO_OK);
    assert(!direct_resume);
    assert(!playback_toggle(executable, &video, 42));
    assert(!video.choices[0].local_completed && !video.choices[0].watched);
}

static void playback_checkpoint_tests(void)
{
    const char *executable = "checkpoint/EBOOT.PBP";
    const char *legacy = "checkpoint/progress/42-12-0.txt";
    const char *slot1 = "checkpoint/progress/42-12-0.txt.1", *slot0 = "checkpoint/progress/42-12-0.txt.0";
    Playback video = { .release = 12, .episode = 0, .count = 1, .choices = {{ .id = 0 }} };
    PlaybackCheckpoint pending = {0};
    PlaybackResult played = { .position = 24, .frames = 20, .audio_frames = 32 };
    assert(!mkdir("checkpoint", 0700) && !mkdir("checkpoint/progress", 0700));
    video.choices[0].watched = 1;
    video.choices[0].remote_watched = 1;
    assert(!playback_toggle(executable, &video, 43) && !video.choices[0].watched);
    video.choices[0].remote_watched = 2;
    assert(!playback_progress(executable, &video, 43) && !video.choices[0].watched);
    video.choices[0].remote_watched = 0;
    FILE *file = fopen(legacy, "wb");
    assert(file && fputs("12 0\n15 ", file) >= 0 && !fclose(file));
    playback_progress(executable, &video, 42);
    assert(video.choices[0].seconds == 12 && !video.choices[0].watched);
    video.choices[0].remote_watched = 1;
    assert(!playback_progress(executable, &video, 42));
    assert(video.choices[0].seconds == 12 && video.choices[0].watched);
    video.choices[0].remote_watched = 2;
    assert(!playback_progress(executable, &video, 42) && !video.choices[0].watched);
    video.choices[0].remote_watched = 0;
    assert(playback_set_checkpoint(&pending, &video, 0, &played) < 0 && !pending.played.frames);
    assert(!playback_set_checkpoint(&pending, &video, 42, &played));
    assert(!symlink("/dev/full", slot1));
    assert(playback_flush_checkpoint(executable, &pending) < 0 && pending.played.frames == 20);
    video.release = 34;
    video.episode = video.choices[0].id = 1; /* User left that title before the retry. */
    played.position = 72;
    assert(playback_set_checkpoint(&pending, &video, 99, &played) < 0);
    assert(!unlink(slot1) && !playback_flush_checkpoint(executable, &pending) && !pending.played.frames);
    video.release = 12;
    video.episode = video.choices[0].id = 0;
    playback_progress(executable, &video, 99);
    assert(!video.choices[0].seconds);
    playback_progress(executable, &video, 42);
    assert(video.choices[0].seconds == 24);
    assert(!mkdir(slot0, 0700));
    assert(playback_progress(executable, &video, 42) < 0);
    assert(video.choices[0].seconds == 24); /* A failed refresh leaves the UI's known value intact. */
    assert(!playback_set_checkpoint(&pending, &video, 42, &played));
    assert(playback_flush_checkpoint(executable, &pending) < 0 && pending.played.position == 72);
    assert(!rmdir(slot0));

    assert(!playback_flush_checkpoint(executable, &pending));
    assert(!playback_progress(executable, &video, 42));
    assert(video.choices[0].seconds == 72);
    assert(!rename(slot0, "checkpoint/newest") && !mkdir(slot0, 0700));
    assert(playback_progress(executable, &video, 42) < 0 && video.choices[0].seconds == 72);
    assert(playback_toggle(executable, &video, 42) < 0 && video.choices[0].seconds == 72);
    assert(!rmdir(slot0) && !rename("checkpoint/newest", slot0));
    video.choices[0].seconds = 24; /* Toggle must read disk, not write the stale UI value. */
    assert(!playback_toggle(executable, &video, 42));
    assert(video.choices[0].seconds == 72 && video.choices[0].watched);
    video.choices[0].watched = 0; /* Toggle the durable flag, not the stale UI flag. */
    assert(!playback_toggle(executable, &video, 42));
    assert(video.choices[0].seconds == 72 && !video.choices[0].watched);
    assert(!playback_toggle(executable, &video, 42));
    video.choices[0].watched = 0;
    assert(!playback_set_checkpoint(&pending, &video, 42, &played));
    assert(!playback_flush_checkpoint(executable, &pending));
    assert(!playback_progress(executable, &video, 42) && video.choices[0].seconds == 72 && video.choices[0].watched);
    video.choices[0].remote_watched = 2;
    assert(!playback_progress(executable, &video, 42) && !video.choices[0].watched && video.choices[0].seconds == 72);
    video.choices[0].remote_watched = 0;
    assert(!playback_progress(executable, &video, 42) && video.choices[0].watched);
    assert(!unlink(slot1)); /* Leave a torn newest slot and fall back to legacy. */
    file = fopen(slot0, "wb");
    assert(file && fputs("P1 00000002 8", file) >= 0 && !fclose(file));
    assert(!playback_progress(executable, &video, 42));
    assert(video.choices[0].seconds == 12);
    assert(!playback_toggle(executable, &video, 42));
    playback_progress(executable, &video, 42);
    assert(video.choices[0].seconds == 12 && video.choices[0].watched);
    /* The migration never appends to or removes the old file. */
    char legacy_data[20] = {0};
    file = fopen(legacy, "rb");
    assert(file && fread(legacy_data, 1, sizeof(legacy_data), file) == 8 && !fclose(file));
    assert(!strcmp(legacy_data, "12 0\n15 "));
}

static void playback_choice_tests(void)
{
    Playback video = { .release = 12, .level = VIDEO_DUB, .count = 1, .choices = {{ .id = 21 }} };
    assert(playback_select_choice(&video, 0) < 0 && video.level == VIDEO_DUB);
    assert(!playback_select_choice(&video, 1) && video.level == VIDEO_SOURCE && video.dub == 21);
    assert(!video.count && playback_select_choice(&video, 1) < 0); /* Repeated X during load. */
    video.count = 1;
    video.choices[0].id = 32;
    assert(!playback_select_choice(&video, 1) && video.level == VIDEO_EPISODE && video.source == 32);
    assert(playback_select_choice(&video, 1) < 0);
    video.count = 1;
    video.choices[0].id = 0;
    assert(!playback_select_choice(&video, 1) && video.level == VIDEO_PLAYER && video.episode == 0);
    playback_reset_choices(&video, VIDEO_DUB);
    assert(!video.count && !video.dub && !video.source && !video.episode && video.release == 12);
    assert(playback_select_choice(&video, 1) < 0);
}

static int ms0_sync, msfat0_sync, storage_fallbacks;
static int fail_sync_after;

int __real_fsync(int fd);
int __wrap_fsync(int fd)
{
    if (fail_sync_after && !--fail_sync_after) { errno = EIO; return -1; }
    return __real_fsync(fd);
}

static void sync_retry_tests(void)
{
    const char *executable = "sync/EBOOT.PBP";
    const char *h1 = "sync/history-42.1", *h0 = "sync/history-42.0";
    const char *p1 = "sync/progress/42-12-0.txt.1", *p0 = "sync/progress/42-12-0.txt.0";
    assert(!mkdir("sync", 0700));
    HistoryStore history, reopened;
    assert(!history_store_load(&history, executable, 42));
    history_queue_push(&history.queue, 12, 3, 1);
    history.dirty = 1;
    assert(!history_store_persist(&history, executable) && history.serial == 1);
    assert(!mkdir(h0, 0700));
    assert(history_store_load(&history, executable, 42) < 0 && !history.loaded);
    history_queue_push(&history.queue, 12, 3, 2);
    history.dirty = 1;
    assert(!rmdir(h0));
    fail_sync_after = 1;
    assert(history_store_persist(&history, executable) < 0 && history.loaded && history.serial == 1 && history.dirty);
    assert(!history_store_load(&reopened, executable, 42) && reopened.serial == 2 && reopened.queue.entries[0].episode == 2);
    history_queue_push(&history.queue, 12, 3, 3);
    fail_sync_after = 1;
    assert(history_store_persist(&history, executable) < 0 && history.serial == 1);
    assert(!rename(h0, "sync/pending"));
    assert(!history_store_load(&reopened, executable, 42) && reopened.serial == 1 && reopened.queue.entries[0].episode == 1);
    assert(!rename("sync/pending", h0) && !history_store_persist(&history, executable) && history.serial == 2);
    assert(access(h1, F_OK) == 0);

    PlaybackCheckpoint checkpoint = { .profile = 42, .release = 12, .played = {.position = 24, .frames = 1} };
    assert(!playback_flush_checkpoint(executable, &checkpoint));
    Playback video = { .release = 12, .count = 1 };
    fail_sync_after = 2; /* Confirm old slot, then fail after writing watched into the new slot. */
    assert(playback_toggle(executable, &video, 42) < 0);
    checkpoint = (PlaybackCheckpoint){ .profile = 42, .release = 12, .played = {.position = 72, .frames = 1} };
    fail_sync_after = 1; /* Must not overwrite the confirmed 24s slot on this attempt. */
    assert(playback_flush_checkpoint(executable, &checkpoint) < 0 && checkpoint.played.frames);
    assert(!rename(p0, "sync/pending"));
    assert(!playback_progress(executable, &video, 42) && video.choices[0].seconds == 24 && !video.choices[0].watched);
    assert(!rename("sync/pending", p0));
    fail_sync_after = 2;
    assert(playback_flush_checkpoint(executable, &checkpoint) < 0 && checkpoint.played.frames);
    assert(!playback_progress(executable, &video, 42) && video.choices[0].seconds == 72);
    fail_sync_after = 1;
    assert(playback_flush_checkpoint(executable, &checkpoint) < 0 && checkpoint.played.frames);
    assert(!rename(p1, "sync/pending"));
    assert(!playback_progress(executable, &video, 42) && video.choices[0].seconds == 24 && video.choices[0].watched);
    assert(!rename("sync/pending", p1));
    assert(!playback_flush_checkpoint(executable, &checkpoint) && !checkpoint.played.frames);
}

int sceIoSync(const char *device, unsigned int arg)
{
    assert(!arg);
    if (!strcmp(device, "ms0:")) return ms0_sync;
    if (!strcmp(device, "msfat0:")) { ++storage_fallbacks; return msfat0_sync; }
    return (int)SCE_KERNEL_ERROR_NODEV;
}

static void storage_sync_tests(void)
{
    assert(!storage_sync_device("ms0:/PSP/GAME/Hikari/history-42.1") && !storage_fallbacks);
    ms0_sync = (int)SCE_KERNEL_ERROR_UNSUP;
    assert(!storage_sync_device("ms0:/data") && storage_fallbacks == 1);
    msfat0_sync = -5;
    assert(storage_sync_device("ms0:/data") < 0 && storage_fallbacks == 2);
    msfat0_sync = (int)SCE_KERNEL_ERROR_NODEV;
    assert(storage_sync_device("ms0:/data") < 0 && storage_fallbacks == 3);
    ms0_sync = -5;
    msfat0_sync = 0;
    assert(storage_sync_device("ms0:/data") < 0 && storage_fallbacks == 3);
    ms0_sync = (int)SCE_KERNEL_ERROR_NODEV;
    assert(!storage_sync_device("ms0:/data") && storage_fallbacks == 4);
    assert(storage_sync_device("ef0:/data") < 0 && !storage_sync_device("host0:/data"));
}

static void history_queue_tests(void)
{
    assert(history_result_from_response(200, 0) == HISTORY_RECORDED);
    assert(history_result_from_response(0, 0) == HISTORY_RETRY);
    assert(history_result_from_response(500, 0) == HISTORY_RETRY);
    assert(history_result_from_response(200, -1) == HISTORY_RETRY);
    assert(history_result_from_response(200, 1) == HISTORY_RETRY);
    assert(history_result_from_response(200, 2) == HISTORY_RETRY);
    for (int code = 401; code <= 403; ++code) assert(history_result_from_response(200, code) == HISTORY_AUTH_REQUIRED);
    assert(history_result_from_response(401, -1) == HISTORY_AUTH_REQUIRED);
    assert(history_result_from_response(403, 0) == HISTORY_AUTH_REQUIRED);
    HistoryQueue queue = {0};
    const uint64_t first_attempt = 100, retry_at = first_attempt + 15000000;
    assert(history_queue_due_at(&queue) == UINT64_MAX);
    assert(history_queue_ready(&queue, first_attempt) == -1);
    assert(history_queue_push(&queue, 10, 2, 7) == 0);
    assert(history_queue_ready(&queue, first_attempt) == 0);
    history_queue_finish(&queue, 0, HISTORY_RETRY, first_attempt);
    assert(history_queue_ready(&queue, retry_at - 1) == -1);
    assert(history_queue_due_at(&queue) == retry_at);
    assert(history_queue_ready(&queue, retry_at) == 0);

    assert(history_queue_push(&queue, 20, 3, 1) == 0);
    assert(history_queue_ready(&queue, first_attempt) == 1);
    assert(history_queue_due_at(&queue) == first_attempt + 1000000);
    history_queue_finish(&queue, 1, HISTORY_RECORDED, first_attempt);
    assert(queue.count == 1 && queue.entries[0].release == 10 && queue.entries[0].episode == 7);

    assert(history_queue_push(&queue, 30, 4, 5) == 0);
    assert(history_queue_push(&queue, 10, 9, 8) == 0);
    assert(queue.count == 2 && queue.entries[0].release == 30);
    assert(queue.entries[1].release == 10 && queue.entries[1].source == 9 && queue.entries[1].episode == 8);
    assert(queue.entries[1].retry_at == 0);
    history_queue_finish(&queue, 0, HISTORY_RECORDED, first_attempt);
    assert(queue.count == 1 && queue.entries[0].release == 10);

    for (int i = 0; i < HISTORY_QUEUE_LIMIT - 1; ++i)
        assert(history_queue_push(&queue, 100 + i, 2, 3) == 0);
    assert(history_queue_push(&queue, 100, 5, 6) == 0);
    assert(history_queue_push(&queue, 200, 2, 3) == 10);
    assert(queue.count == HISTORY_QUEUE_LIMIT && queue.entries[0].release == 101);
    assert(queue.entries[HISTORY_QUEUE_LIMIT - 1].release == 200);
}

static void history_store_tests(void)
{
    const char *executable = "outbox/EBOOT.PBP";
    HistoryStore store, reopened, other;
    assert(!mkdir("outbox", 0700));
    assert(!history_store_load(&store, executable, 42) && !store.queue.count);
    history_queue_push(&store.queue, 7, 8, 0);
    store.dirty = 1;
    assert(!history_store_save(&store, executable) && !store.dirty);
    assert(!history_store_load(&reopened, executable, 42) && reopened.queue.count == 1);
    assert(reopened.queue.entries[0].release == 7 && reopened.queue.entries[0].episode == 0);
    assert(!history_store_load(&other, executable, 43) && !other.queue.count);
    assert(!history_store_load(&other, executable, 0) && !other.queue.count && !other.loaded);
    history_queue_push(&other.queue, 9, 0, 0);
    other.dirty = 1;
    assert(history_store_save(&other, executable) < 0 && access("outbox/history-0.1", F_OK) != 0);

    history_queue_finish(&store.queue, 0, HISTORY_RETRY, 100);
    assert(history_queue_ready(&store.queue, 100) == -1);
    history_queue_finish(&store.queue, 0, HISTORY_AUTH_REQUIRED, 100);
    assert(history_queue_ready(&store.queue, 1000000000) == -1);
    assert(!history_store_load(&reopened, executable, 42));
    assert(history_queue_ready(&reopened.queue, 100) == 0); /* A restart resets retries. */
    history_queue_push(&store.queue, 7, 9, 10);
    store.dirty = 1;
    assert(!history_store_save(&store, executable));
    assert(!history_store_load(&reopened, executable, 42));
    assert(reopened.queue.count == 1 && reopened.queue.entries[0].episode == 10);

    /* Setting up an interrupted write to the newest slot leaves its predecessor valid. */
    FILE *torn = fopen("outbox/history-42.0", "wb");
    assert(torn && fputs("HKH1\n", torn) >= 0 && !fclose(torn));
    assert(!history_store_load(&reopened, executable, 42));
    assert(reopened.queue.count == 1 && reopened.queue.entries[0].episode == 0);

    /* Storage read failure must not silently replace an existing outbox. */
    assert(!unlink("outbox/history-42.0"));
    assert(!mkdir("outbox/history-42.0", 0700));
    assert(history_store_load(&store, executable, 42) < 0 && !store.loaded);
    history_queue_push(&store.queue, 19, 0, 1);
    store.dirty = 1;
    assert(history_store_save(&store, executable) < 0 && store.dirty);
    assert(!rmdir("outbox/history-42.0"));
    assert(!history_store_reload(&store, executable) && store.loaded && store.queue.count == 2);

    /* A write error preserves both the RAM entry and the previous good slot. */
    assert(!symlink("/dev/full", "outbox/history-42.0"));
    assert(history_store_save(&store, executable) < 0 && store.dirty && store.serial == 1);
    assert(!unlink("outbox/history-42.0"));
    assert(!history_store_load(&reopened, executable, 42) && reopened.queue.count == 1);
    assert(!history_store_save(&store, executable));
    assert(!history_store_load(&reopened, executable, 42) && reopened.queue.count == 2);

    /* Do not replay acknowledged writes after a clean restart. */
    history_queue_finish(&store.queue, 0, HISTORY_RECORDED, 0);
    history_queue_finish(&store.queue, 0, HISTORY_RECORDED, 0);
    store.dirty = 1;
    assert(!history_store_save(&store, executable));
    assert(!history_store_load(&reopened, executable, 42) && !reopened.queue.count);

    /* A copied nonempty file with a different profile in its header is never replayed. */
    assert(!link("outbox/history-42.0", "outbox/history-43.0"));
    assert(!history_store_load(&other, executable, 43) && !other.queue.count);

    /* The slots are fixed size; a complete otherwise valid file with trailing
       bytes is also rejected in favor of the other slot. */
    torn = fopen("outbox/history-42.1", "ab");
    assert(torn && fputc(0, torn) != EOF && !fclose(torn));
    assert(!history_store_load(&reopened, executable, 42) && reopened.queue.count == 2);
}

static void history_unwatch_tests(void)
{
    const char *executable = "unwatch/EBOOT.PBP";
    HistoryStore store, reopened;
    assert(!mkdir("unwatch", 0700));
    assert(!history_store_load(&store, executable, 42));
    assert(!history_queue_push(&store.queue, 12, 8, 3));
    store.dirty = 1;
    assert(!history_store_persist(&store, executable));
    assert(history_store_prepare_unwatch(&store, executable, 12, 8, 3) == 1);
    assert(!history_store_prepare_unwatch(&store, executable, 12, 8, 4));
    history_queue_finish(&store.queue, 0, HISTORY_RECORDED, 0);
    store.dirty = 1;
    fail_sync_after = 1;
    assert(history_store_persist(&store, executable) < 0 && store.dirty);
    /* The readable successor has no entry, but its removal was not durable. */
    assert(!history_store_prepare_unwatch(&store, executable, 12, 9, 3) && store.dirty);
    fail_sync_after = 1;
    assert(history_store_prepare_unwatch(&store, executable, 12, 8, 3) < 0 && store.dirty);
    assert(!history_store_prepare_unwatch(&store, executable, 12, 8, 3) && !store.dirty);
    assert(!history_store_load(&reopened, executable, 42) && !reopened.queue.count);
    assert(!history_store_prepare_unwatch(&reopened, executable, 12, 8, 3));
}

static void history_fairness_tests(void)
{
    HistoryQueue queue = {0};
    uint64_t now = 100;
    for (int i = 0; i < HISTORY_QUEUE_LIMIT; ++i)
        assert(!history_queue_push(&queue, 100 + i, 2, i));
    assert(history_queue_dispatch(&queue, now, 1) == -1);
    for (int i = 0; i < HISTORY_QUEUE_LIMIT; ++i) {
        assert(history_queue_dispatch(&queue, now, 0) == i);
        history_queue_finish(&queue, i, HISTORY_RETRY, now); /* Includes cancellation with no ACK. */
        assert(queue.count == HISTORY_QUEUE_LIMIT);
        assert(history_queue_dispatch(&queue, now + 999999, 0) == -1);
        now += 1000000;
        assert(history_queue_dispatch(&queue, now, 1) == -1);
    }
    assert(history_queue_dispatch(&queue, now, 0) == -1);
    uint64_t due = history_queue_due_at(&queue);
    assert(due == 15000100);
    for (uint64_t tick = now - 1000000; tick <= due; tick += 16000) {
        int scheduled = tick >= due ? history_queue_dispatch(&queue, tick, 0) : -1;
        assert(scheduled == history_queue_dispatch(&queue, tick, 0));
    }
    now = 15000100;
    assert(history_queue_dispatch(&queue, now, 0) == 0);
    history_queue_finish(&queue, 0, HISTORY_RECORDED, now);
    assert(queue.count == HISTORY_QUEUE_LIMIT - 1 && queue.entries[0].release == 101);
    assert(history_queue_dispatch(&queue, now, 0) == -1);
    assert(history_queue_dispatch(&queue, now + 1000000, 0) == 0);

    history_queue_finish(&queue, 0, HISTORY_AUTH_REQUIRED, now);
    assert(queue.auth_blocked && history_queue_dispatch(&queue, now + 90000000, 0) == -1);
    assert(history_queue_push(&queue, 101, 4, 8) == 0); /* New local view must not bypass the auth block. */
    history_queue_finish(&queue, 0, HISTORY_RECORDED, now); /* An ACK alone isn't reauthorization. */
    assert(queue.auth_blocked && history_queue_dispatch(&queue, now + 90000000, 0) == -1);
    history_queue_reauthorize(&queue);
    assert(history_queue_due_at(&queue) == now + 1000000);
    assert(!queue.auth_blocked && history_queue_dispatch(&queue, now + 1000000, 0) == 0);
}

static void deferred_shutdown_tests(void)
{
    const char *executable = "shutdown/EBOOT.PBP";
    const char *outbox = "shutdown/history-42.1", *progress = "shutdown/progress/42-12-0.txt.1";
    assert(!mkdir("shutdown", 0700) && !mkdir("shutdown/progress", 0700));
    HistoryStore history, disk;
    assert(!history_store_load(&history, executable, 42));
    assert(!history_queue_push(&history.queue, 12, 5, 0));
    history.dirty = 1;
    PlaybackCheckpoint checkpoint = { .profile = 42, .release = 12, .episode = 0,
                                       .played = { .frames = 10, .position = 72 } };
    CatalogShutdown shutdown = {.start = 100};
    assert(!symlink("/dev/full", outbox) && !symlink("/dev/full", progress));
    assert(catalog_shutdown_step(&shutdown, &history, &checkpoint, executable, 100, 1) == SHUTDOWN_RETRY);
    assert(!shutdown.attempts && shutdown.pending == (SHUTDOWN_OUTBOX | SHUTDOWN_CHECKPOINT));
    assert(catalog_shutdown_step(&shutdown, &history, &checkpoint, executable, 200, 0) == SHUTDOWN_RETRY);
    assert(shutdown.attempts == 1 && history.dirty && checkpoint.played.frames);
    assert(!unlink(outbox));
    assert(catalog_shutdown_step(&shutdown, &history, &checkpoint, executable, 2000200, 0) == SHUTDOWN_RETRY);
    assert(shutdown.attempts == 2 && !history.dirty && shutdown.pending == SHUTDOWN_CHECKPOINT);
    assert(!history_store_load(&disk, executable, 42) && disk.queue.count == 1);
    assert(!unlink(progress));
    assert(catalog_shutdown_step(&shutdown, &history, &checkpoint, executable, 4000200, 0) == SHUTDOWN_DONE);
    assert(shutdown.attempts == 3 && !checkpoint.played.frames && !shutdown.pending);
    Playback video = {.release = 12, .count = 1};
    assert(!playback_progress(executable, &video, 42) && video.choices[0].seconds == 72);

    history.dirty = 1;
    const char *blocked = "shutdown/history-42.0";
    assert(!symlink("/dev/full", blocked));
    shutdown = (CatalogShutdown){.start = 100};
    for (uint64_t t = 100; t < SHUTDOWN_BUDGET_US + 100; t += 2000000)
        assert(catalog_shutdown_step(&shutdown, &history, &checkpoint, executable, t, 0) == SHUTDOWN_RETRY);
    assert(shutdown.attempts == 3);
    assert(catalog_shutdown_step(&shutdown, &history, &checkpoint, executable, SHUTDOWN_BUDGET_US + 100, 0) == SHUTDOWN_UNSAVED);
    assert(history.dirty && shutdown.pending == SHUTDOWN_OUTBOX);
    assert(!history_store_load(&disk, executable, 42) && disk.queue.count == 1); /* Existing slot is untouched. */
}

static void history_leave_tests(void)
{
    const char *executable = "leave/EBOOT.PBP", *path = "leave/history-42.1";
    HistoryStore store, reopened;
    assert(!mkdir("leave", 0700));
    assert(!history_store_load(&store, executable, 42));
    for (int i = 0; i < HISTORY_QUEUE_LIMIT; ++i) history_queue_push(&store.queue, 100 + i, 2, i);
    store.dirty = 1;
    assert(history_playback_policy(&store, 0, 100) == HISTORY_UNAVAILABLE);
    assert(history_playback_policy(&store, 43, 100) == HISTORY_UNAVAILABLE);
    assert(history_playback_policy(&store, 42, 200) == HISTORY_WAIT_STORAGE);
    assert(history_playback_policy(&store, 42, 100) == HISTORY_ALLOW);
    assert(!history_pending_count(&store, 0) && !history_pending_count(&store, 43));
    assert(history_pending_count(&store, 42) == HISTORY_QUEUE_LIMIT);
    store.queue.auth_blocked = 1;
    assert(!history_pending_count(&store, 42) && history_queue_due_at(&store.queue) == UINT64_MAX);
    assert(history_playback_policy(&store, 42, 100) == HISTORY_UNAVAILABLE);
    history_queue_reauthorize(&store.queue);

    assert(!symlink("/dev/full", path));
    assert(history_store_persist(&store, executable) < 0 && store.dirty); /* Exit must stay alive. */
    assert(history_store_rebind(&store, executable, 0) < 0 && store.profile == 42);
    assert(history_store_rebind(&store, executable, 43) < 0 && store.profile == 42);
    assert(store.queue.count == HISTORY_QUEUE_LIMIT && store.queue.entries[0].release == 100 && store.serial == 0);
    assert(!unlink(path));
    assert(!history_store_rebind(&store, executable, 43));
    assert(store.profile == 43 && store.loaded && !store.dirty && !store.queue.count);
    assert(!history_store_load(&reopened, executable, 42) && reopened.queue.count == HISTORY_QUEUE_LIMIT);

    assert(history_pending_count(&reopened, 42) == HISTORY_QUEUE_LIMIT);
    assert(history_playback_policy(&reopened, 42, 200) == HISTORY_REPLACE_OLDEST);
    assert(history_playback_policy(&reopened, 42, 100) == HISTORY_ALLOW);
    /* Cancel/join may deliver a late ACK. Retry its removal before allowing exit. */
    history_queue_finish(&reopened.queue, 0, HISTORY_RECORDED, 0);
    assert(history_pending_count(&reopened, 42) == HISTORY_QUEUE_LIMIT - 1);
    assert(history_playback_policy(&reopened, 42, 200) == HISTORY_ALLOW);
    reopened.dirty = 1;
    assert(!mkdir("leave/history-42.0", 0700));
    assert(history_store_persist(&reopened, executable) < 0 && reopened.dirty);
    assert(!rmdir("leave/history-42.0") && !history_store_persist(&reopened, executable) && !reopened.dirty);
    assert(!history_store_load(&reopened, executable, 42));
    assert(reopened.queue.count == HISTORY_QUEUE_LIMIT - 1 && reopened.queue.entries[0].release == 101);

    /* Rebind also preserves an outbox that started in RAM after a failed load. */
    assert(!rename(path, "leave/old.1") && !mkdir(path, 0700));
    assert(history_store_load(&store, executable, 42) < 0 && !store.loaded);
    assert(!history_queue_push(&store.queue, 200, 3, 4));
    assert(!history_pending_count(&store, 42)); /* Partial RAM data while the disk is unreadable. */
    store.dirty = 1;
    assert(history_store_rebind(&store, executable, 0) < 0);
    assert(!store.loaded && store.dirty && store.profile == 42 && store.queue.entries[0].release == 200);
    history_queue_finish(&store.queue, 0, HISTORY_AUTH_REQUIRED, 100);
    assert(!rmdir(path) && !rename("leave/old.1", path));
    assert(!history_store_persist(&store, executable) && store.queue.auth_blocked);
    assert(history_queue_dispatch(&store.queue, 2000000, 0) == -1);
    assert(!history_store_rebind(&store, executable, 0) && !store.queue.count);
    assert(!history_store_load(&reopened, executable, 42) && reopened.queue.count == HISTORY_QUEUE_LIMIT);
    assert(reopened.queue.entries[HISTORY_QUEUE_LIMIT - 1].release == 200);
}

static SceKernelCallbackFunction power_callback;
static int lock_result, locks, unlocks;
static uint64_t clock_us;
static int startup_connect_attempts, startup_connect_result, startup_resleep;
static int startup_requests, startup_request_result, startup_request_sleeps;
static int gu_live, gu_inits, gu_terms, osk_status, osk_shutdowns, osk_fail_shutdown, osk_home_on_update, osk_fail_status;
static SceUtilityOskParams *osk_parameters;

int sceGuInit(void) { assert(!gu_live); gu_live = 1; ++gu_inits; return 0; }
void sceGuTerm(void) { assert(gu_live && osk_status == PSP_UTILITY_DIALOG_NONE); gu_live = 0; ++gu_terms; }
int sceGuStart(int type, void *list) { assert(type == GU_DIRECT && list && gu_live); return 0; }
int sceGuFinish(void) { assert(gu_live); return 0; }
int sceGuSync(int mode, int what) { assert(gu_live && mode == GU_SYNC_FINISH && what == GU_SYNC_WHAT_DONE); return 0; }
void sceGuDrawBuffer(int psm, void *fbp, int fbw) { assert(psm == GU_PSM_8888 && !fbp && fbw == 512); }
void sceGuDispBuffer(int w, int h, void *fbp, int fbw) { assert(w == 480 && h == 272 && fbp && fbw == 512); }
void sceGuOffset(unsigned int x, unsigned int y) { assert(x && y); }
void sceGuViewport(int x, int y, int w, int h) { assert(x && y && w && h); }
void sceGuScissor(int x, int y, int w, int h) { assert(!x && !y && w && h); }
void sceGuEnable(int state) { assert(state == GU_SCISSOR_TEST); }
int sceGuDisplay(int state) { assert(state == GU_TRUE && gu_live); return 0; }
void sceGuClear(int flags) { assert(flags == GU_COLOR_BUFFER_BIT && gu_live); }
void sceGuClearColor(unsigned int color) { assert(color && gu_live); }
void *sceGuSwapBuffers(void) { assert(gu_live); return NULL; }
int sceDisplayWaitVblankStart(void) { assert(gu_live); return 0; }
int sceUtilityGetSystemParamInt(int id, int *value) { assert(id && value); return 0; }

int sceUtilityOskInitStart(SceUtilityOskParams *params)
{
    assert(gu_live && osk_status == PSP_UTILITY_DIALOG_NONE);
    osk_parameters = params;
    osk_status = PSP_UTILITY_DIALOG_VISIBLE;
    return 0;
}

int sceUtilityOskUpdate(int n)
{
    assert(n == 1 && gu_live && osk_status == PSP_UTILITY_DIALOG_VISIBLE);
    if (osk_home_on_update) {
        osk_home_on_update = 0;
        power_state_request_exit();
    } else {
        osk_parameters->data->outtext[0] = 'A';
        osk_parameters->data->result = PSP_UTILITY_OSK_RESULT_CHANGED;
        osk_status = PSP_UTILITY_DIALOG_QUIT;
    }
    return 0;
}

int sceUtilityOskGetStatus(void)
{
    assert(gu_live && osk_parameters->data->outtext);
    if (osk_fail_status) return -1;
    int status = osk_status;
    if (status == PSP_UTILITY_DIALOG_FINISHED) osk_status = PSP_UTILITY_DIALOG_NONE;
    return status;
}

int sceUtilityOskShutdownStart(void)
{
    assert(gu_live && osk_status == PSP_UTILITY_DIALOG_QUIT);
    ++osk_shutdowns;
    if (osk_fail_shutdown) { if (osk_fail_shutdown > 0) --osk_fail_shutdown; return -1; }
    osk_status = PSP_UTILITY_DIALOG_FINISHED;
    return 0;
}

int sceKernelCreateCallback(const char *name, SceKernelCallbackFunction callback, void *context)
{
    assert(name && !context);
    power_callback = callback;
    return 7;
}

int sceKernelDeleteCallback(SceUID callback)
{
    assert(callback == 7);
    return 0;
}

int scePowerRegisterCallback(int slot, SceUID callback)
{
    assert(slot == -1 && callback == 7);
    return 0;
}

int scePowerLock(int argument)
{
    assert(!argument);
    ++locks;
    return lock_result;
}

int scePowerUnlock(int argument)
{
    assert(!argument);
    ++unlocks;
    return 0;
}

SceInt64 sceKernelGetSystemTimeWide(void)
{
    return clock_us;
}

int sceKernelDelayThread(SceUInt delay)
{
    clock_us += delay;
    return 0;
}

static int mock_startup_connect(void)
{
    ++startup_connect_attempts;
    assert(!power_state_wake_pending());
    if (startup_resleep) {
        startup_resleep = 0;
        power_callback(1, PSP_POWER_CB_POWER_SWITCH, NULL);
        power_callback(1, PSP_POWER_CB_RESUMING, NULL);
    }
    return startup_connect_result;
}

static int mock_startup_ready(void)
{
    return power_state_connect_startup(1, mock_startup_connect);
}

static int mock_startup_request(void *context)
{
    assert(context == &startup_requests);
    ++startup_requests;
    if (!startup_request_sleeps) return 0;
    startup_request_sleeps = 0;
    power_callback(1, PSP_POWER_CB_POWER_SWITCH, NULL);
    power_callback(1, PSP_POWER_CB_RESUME_COMPLETE, NULL);
    return startup_request_result;
}

static void power_state_tests(void)
{
    assert(power_state_begin_video() < 0 && !locks);
    power_state_register();
    lock_result = -1;
    assert(power_state_begin_video() < 0 && locks == 1);
    power_state_end_video();
    assert(!unlocks);
    lock_result = 0;
    assert(!power_state_begin_video() && locks == 2);
    power_callback(1, PSP_POWER_CB_POWER_SWITCH, NULL);
    assert(power_state_video_interrupted() && power_state_wake_pending() && !unlocks);
    power_state_end_video();
    power_state_end_video();
    assert(unlocks == 1 && power_state_wake_pending());
    assert(power_state_begin_video() < 0 && locks == 2);

    power_callback(1, PSP_POWER_CB_RESUMING, NULL);
    assert(power_state_network_generation() == 1 && power_state_wake_pending());
    power_callback(1, PSP_POWER_CB_RESUMING, NULL);
    assert(power_state_network_generation() == 1);
    power_callback(1, PSP_POWER_CB_RESUME_COMPLETE, NULL);
    assert(!power_state_wake_pending() && power_state_network_changed());
    /* A still-owned HTTPS worker blocks restore, but its join is enough to
       make restore runnable at the same generation, with no controller input. */
    unsigned int wake_generation = power_state_network_generation();
    assert(!power_state_wifi_due(1, 0, 0, clock_us));
    assert(!power_state_wifi_due(0, 1, 0, clock_us));
    assert(!power_state_wifi_due(0, 0, clock_us + 1, clock_us));
    assert(power_state_wifi_due(0, 0, 0, clock_us));
    assert(power_state_network_generation() == wake_generation);
    assert(!power_state_network_current(wake_generation));
    power_state_acknowledge_network(0);
    assert(power_state_network_changed());
    power_state_acknowledge_network(1);
    assert(!power_state_network_changed());
    assert(power_state_network_current(1) && !power_state_network_current(0));
    assert(!power_state_wifi_due(0, 0, 0, clock_us));

    /* No wake callback: a stale GOT_IP is no reason to reuse pre-sleep sockets. */
    power_callback(1, PSP_POWER_CB_POWER_SWITCH, NULL);
    assert(!power_state_network_current(1)); /* Even before RESUMING increments the generation. */
    power_state_poll_wake(1);
    clock_us = 1000000;
    power_state_poll_wake(0);
    assert(power_state_wake_pending() && power_state_network_generation() == 1);
    power_state_poll_wake(1);
    assert(!power_state_wake_pending() && power_state_network_generation() == 2);
    power_callback(1, PSP_POWER_CB_RESUME_COMPLETE, NULL);
    assert(!power_state_wake_pending() && power_state_network_generation() == 2);

    /* Repeated sleep invalidates an in-flight recovery; incomplete wake has a fallback. */
    power_callback(1, PSP_POWER_CB_SUSPENDING, NULL);
    power_callback(1, PSP_POWER_CB_RESUMING, NULL);
    power_state_acknowledge_network(2);
    assert(power_state_network_changed());
    power_state_poll_wake(1);
    clock_us += 1000000;
    power_state_poll_wake(1);
    assert(!power_state_wake_pending() && power_state_network_generation() == 3);
    power_callback(1, PSP_POWER_CB_RESUME_COMPLETE, NULL);
    assert(!power_state_wake_pending() && power_state_network_generation() == 3);
    startup_connect_result = -1;
    assert(power_state_connect_startup(1, mock_startup_connect) < 0);
    assert(power_state_network_changed() && startup_connect_attempts == 1);
    startup_connect_result = 0;
    startup_resleep = 1;
    assert(!power_state_connect_startup(1, mock_startup_connect));
    assert(!power_state_network_changed() && startup_connect_attempts == 3 && power_state_network_generation() == 4);
    assert(!power_state_connect_startup(1, mock_startup_connect) && startup_connect_attempts == 3);
    startup_request_sleeps = 1;
    startup_request_result = -1;
    assert(!power_state_request_startup(mock_startup_ready, mock_startup_request, &startup_requests, 1));
    assert(startup_requests == 2 && startup_connect_attempts == 4 && !power_state_network_changed());
    startup_request_sleeps = 1;
    assert(power_state_request_startup(mock_startup_ready, mock_startup_request, &startup_requests, 0) < 0);
    assert(startup_requests == 3 && startup_connect_attempts == 5 && !power_state_network_changed());
    startup_request_sleeps = 1;
    startup_request_result = 0;
    assert(!power_state_request_startup(mock_startup_ready, mock_startup_request, &startup_requests, 1));
    assert(startup_requests == 4 && startup_connect_attempts == 6 && !power_state_network_changed());
    char input[8];
    assert(!osk_input("test", input, sizeof(input)) && !strcmp(input, "A"));
    assert(!osk_display_owned() && gu_inits == 1 && gu_terms == 1 && osk_shutdowns == 1);
    assert(!power_state_begin_video());
    osk_home_on_update = 1;
    assert(osk_input("exit", input, sizeof(input)) < 0 && !input[0]);
    assert(osk_display_owned() && gu_inits == 2 && gu_terms == 1 && osk_shutdowns == 1);
    assert(osk_input("not a second owner", input, sizeof(input)) < 0 && gu_inits == 2);
    osk_shutdown_poll(); /* VISIBLE -> QUIT, doesn't hand off display yet. */
    assert(osk_display_owned() && gu_terms == 1 && osk_shutdowns == 1);
    osk_fail_shutdown = 1;
    osk_shutdown_poll(); /* Shutdown failure is not release. */
    assert(osk_display_owned() && gu_terms == 1 && osk_shutdowns == 2);
    osk_shutdown_poll(); /* Retry accepted. */
    osk_shutdown_poll(); /* FINISHED is still active until NONE. */
    assert(osk_display_owned() && gu_terms == 1 && osk_shutdowns == 3);
    osk_shutdown_poll();
    assert(!osk_display_owned() && gu_terms == 2 && !osk_parameters->data->outtext[0]);
    power_state_request_exit();
    assert(power_state_exit_requested() && power_state_video_interrupted() && unlocks == 1);
    power_state_end_video();
    assert(power_state_begin_video() < 0 && unlocks == 2 && locks == 3);
    assert(power_state_connect_startup(0, mock_startup_connect) < 0 && startup_connect_attempts == 6);
}

static void osk_permanent_failure_test(int status_failure)
{
    char input[8];
    osk_fail_status = status_failure;
    osk_fail_shutdown = status_failure ? 0 : -1;
    assert(osk_input("broken", input, sizeof(input)) < 0 && !input[0]);
    assert(clock_us >= 2000000 && clock_us < 2100000 && power_state_exit_requested());
    assert(osk_display_owned() && gu_inits == 1 && !gu_terms);
    assert(osk_input("no reuse", input, sizeof(input)) < 0 && gu_inits == 1);
    osk_shutdown_poll();
    assert(osk_display_owned() && !gu_terms);
    osk_fail_status = osk_fail_shutdown = 0;
    osk_status = PSP_UTILITY_DIALOG_QUIT;
    osk_shutdown_poll();
    osk_shutdown_poll();
    assert(osk_display_owned() && !gu_terms);
    osk_shutdown_poll();
    assert(!osk_display_owned() && gu_terms == 1);
    puts(status_failure ? "Bounded OSK GetStatus error passed." : "Bounded OSK ShutdownStart error passed.");
}

static void hls_terminal_tail_test(void)
{
    atomic_uint written = 188;
    unsigned seen = atomic_load(&written);
    atomic_store(&written, 376); /* Producer queued the last packet before publishing done. */
    assert(native_hls_tail(188, seen, &written, 0) == 0);
    assert(native_hls_tail(188, seen, &written, 1) == 188);
    assert(native_hls_tail(376, 376, &written, 1) == 0);
    assert(native_hls_tail(188, seen, &written, -1) == 188);
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        assert(!strcmp(argv[1], "osk-status") || !strcmp(argv[1], "osk-shutdown"));
        osk_permanent_failure_test(!strcmp(argv[1], "osk-status"));
        return 0;
    }
    catalog_disk_tests();
    history_queue_tests();
    history_unwatch_tests();
    history_fairness_tests();
    deferred_shutdown_tests();
    history_store_tests();
    history_leave_tests();
    login_session_tests();
    own_profile_tests();
    power_state_tests();
    playback_started_tests();
    playback_resume_tests();
    playback_checkpoint_tests();
    playback_choice_tests();
    storage_sync_tests();
    sync_retry_tests();
    hls_terminal_tail_test();
    hub_settings_tests();
    http_keep_alive_tests();
    http_range_tests();
    demux_tests();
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
    puts("All HTTP, JSON, URL encoding, token-file, history queue, power state and native media tests passed.");
    return 0;
}
