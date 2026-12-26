#include "api.h"
#include "http_response.h"
#include "playback.h"
#include "native_hls.h"
#include "native_ts.h"
#include "native_avc.h"
#include "home_hubs.h"
#include "catalog_disk.h"
#include "history_queue.h"
#include "native_player.h"
#include "log.h"
#include <pspiofilemgr.h>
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
static unsigned hub_resume;

int native_play(const char *url, unsigned resume, const HomeHub *hub, PlaybackResult *result)
{
    (void)url;
    *result = hub ? hub_result : direct_result;
    if (hub) hub_resume = resume;
    return hub ? hub_status : direct_status;
}

void hikari_log(const char *format, ...)
{
    (void)format;
}

int sceIoMkdir(const char *path, SceMode mode)
{
    return mkdir(path, mode);
}

static void playback_started_tests(void)
{
    const char *url = "https://cdn.example/episode.m3u8";
    const char *executable = "playback/EBOOT.PBP";
    Playback video = { .release = 10, .episode = 7, .count = 1, .choices = {{ .id = 7 }} };
    int started;
    assert(!mkdir("playback", 0700));

    direct_result = (PlaybackResult){ .frames = 1, .position = 42 };
    direct_status = NATIVE_NEEDS_HUB;
    assert(playback_launch_native(executable, url, &video, 1, &started) == VIDEO_HUB_REQUIRED && started);
    playback_progress(executable, &video, 1);
    assert(video.choices[0].seconds == 42);

    HubList hubs = { .count = 1, .entries = {{ .host = "hub.example.net", .mode = HUB_OPEN }} };
    assert(!home_hubs_save(executable, &hubs));
    hub_status = -1;
    assert(playback_launch_native(executable, url, &video, 1, &started) == VIDEO_HUB_ERROR && started);
    assert(hub_resume == 42);
    playback_progress(executable, &video, 1);
    assert(video.choices[0].seconds == 42);

    direct_result = (PlaybackResult){0};
    assert(playback_launch_native(executable, url, &video, 1, &started) == VIDEO_HUB_ERROR && !started);
    hub_status = 0;
    hub_result = (PlaybackResult){ .frames = 3, .position = 43 };
    assert(playback_launch_native(executable, url, &video, 1, &started) == VIDEO_OK && started);
    playback_progress(executable, &video, 1);
    assert(video.choices[0].seconds == 43);
}

static void history_queue_tests(void)
{
    HistoryQueue queue = {0};
    const uint64_t first_attempt = 100, retry_at = first_attempt + 15000000;
    assert(history_queue_ready(&queue, first_attempt) == -1);
    assert(history_queue_push(&queue, 10, 2, 7) == 0);
    assert(history_queue_ready(&queue, first_attempt) == 0);
    history_queue_finish(&queue, 0, HISTORY_RETRY, first_attempt);
    assert(history_queue_ready(&queue, retry_at - 1) == -1);
    assert(history_queue_ready(&queue, retry_at) == 0);

    assert(history_queue_push(&queue, 20, 3, 1) == 0);
    assert(history_queue_ready(&queue, first_attempt) == 1);
    history_queue_finish(&queue, 1, HISTORY_RECORDED, first_attempt);
    assert(queue.count == 1 && queue.entries[0].release == 10 && queue.entries[0].episode == 7);

    assert(history_queue_push(&queue, 30, 4, 5) == 0);
    assert(history_queue_push(&queue, 10, 9, 8) == 0);
    assert(queue.count == 2 && queue.entries[0].release == 30);
    assert(queue.entries[1].release == 10 && queue.entries[1].source == 9 && queue.entries[1].episode == 8);
    assert(queue.entries[1].retry_at == 0);
    history_queue_finish(&queue, 0, HISTORY_REJECTED, first_attempt);
    assert(queue.count == 1 && queue.entries[0].release == 10);

    for (int i = 0; i < HISTORY_QUEUE_LIMIT - 1; ++i)
        assert(history_queue_push(&queue, 100 + i, 2, 3) == 0);
    assert(history_queue_push(&queue, 100, 5, 6) == 0);
    assert(history_queue_push(&queue, 200, 2, 3) == 10);
    assert(queue.count == HISTORY_QUEUE_LIMIT && queue.entries[0].release == 101);
    assert(queue.entries[HISTORY_QUEUE_LIMIT - 1].release == 200);
}

int main(void)
{
    catalog_disk_tests();
    history_queue_tests();
    playback_started_tests();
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
    puts("All HTTP, JSON, URL encoding, token-file, history queue and native media tests passed.");
    return 0;
}
