"""Compile the real page callback with a recording transport, without API I/O."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent


class ProfileListRouteTests(unittest.TestCase):
    def test_confirmed_profile_routes(self):
        self.compile_and_run(False)

    def test_optional_route_comparison(self):
        self.compile_and_run(True)

    def compile_and_run(self, diagnostics):
        source = (ROOT / "src/net_test.c").read_text()
        start = source.index("#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS")
        end = source.index("\n#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS\nstatic void profile_lists_startup_diagnostic(", start)
        callback = source[start:end]
        harness = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "catalog_ui.h"
#include "https.h"

static int active_profile_id = 42, calls, denied;
static char routes[2][128];
static cJSON *catalog_request(const char *stage, const char *route,
    const char *token, const char *body, int quiet, ApiRequest kind, int *http_status)
{
    assert(stage && !strcmp(token, "test-token") && !body && quiet && kind == API_READ);
    assert(calls < 2);
    snprintf(routes[calls++], sizeof(routes[0]), "%s", route);
    *http_status = denied ? 401 : 200;
    return cJSON_Parse("{\"code\":0,\"content\":[],\"total_count\":0}");
}
static int auth_denied(const cJSON *root, int http_status)
{ (void)root; return http_status == 401; }
int api_code(const cJSON *root, int *code)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, "code");
    if (!cJSON_IsNumber(value)) return -1;
    *code = value->valueint;
    return 0;
}
int api_catalog_page(const cJSON *root, Catalog *catalog, int page, int *next, int *total)
{
    assert(root && page >= 0);
    catalog->count = 0;
    *next = 0; *total = 0;
    return 0;
}
static void hikari_log(const char *format, ...) { (void)format; }
static void hikari_log_sync(void) {}
'''
        main = r'''
int main(void)
{
    static Catalog catalog;
    int next, total;
    char expected[128];
    for (int profile = 42; profile < 44; ++profile) {
        active_profile_id = profile;
        for (int list = WATCHING; list <= DROPPED; ++list) {
            for (int page = 0; page <= 2; page += 2) {
                calls = 0;
                assert(load_page("test-token", list, page, NULL, &catalog, &next, &total) == 0);
#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS
                assert(calls == 2);
                snprintf(expected, sizeof(expected), "/profile/list/all/%d/%d?sort=1&filter_announce=0&filter=0", list + 1, page);
                assert(!strcmp(routes[0], expected));
#else
                assert(calls == 1);
#endif
                snprintf(expected, sizeof(expected), "/profile/list/all/%d/%d/%d?sort=1&filter_announce=0&filter=0", profile, list + 1, page);
                assert(!strcmp(routes[calls - 1], expected));
            }
        }
    }
    calls = 0;
    assert(load_page("test-token", FAVORITES, 2, NULL, &catalog, &next, &total) == 0);
    assert(calls == 1 && !strcmp(routes[0], "/favorite/all/2?sort=1&filter_announce=0"));
    calls = 0;
    assert(load_page("test-token", HISTORY, 2, NULL, &catalog, &next, &total) == 0);
    assert(calls == 1 && !strcmp(routes[0], "/history/2"));
    calls = 0; denied = 1;
    assert(load_page("test-token", COMPLETED, 0, NULL, &catalog, &next, &total) == CATALOG_AUTH_REQUIRED);
    calls = 0; active_profile_id = 0;
    for (int list = WATCHING; list <= HISTORY; ++list)
        assert(load_page("test-token", list, 0, NULL, &catalog, &next, &total) == -1);
    assert(calls == 0);
    return 0;
}
'''
        sdk = Path(os.environ.get("PSPDEV", "/mnt/LinuxFile/Github/tmp/Hikari/pspdev"))
        cjson = os.environ.get("CJSON_LIB", "/usr/lib/x86_64-linux-gnu/libcjson.so.1.7.18")
        with tempfile.TemporaryDirectory(prefix="hikari-api-lists-") as directory:
            path = Path(directory)
            (path / "lists.c").write_text(harness + callback + main)
            compiler = shlex.split(os.environ.get("CC", "cc"))
            flags = ["-DHIKARI_PROFILE_LIST_DIAGNOSTICS"] if diagnostics else []
            built = subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror"] + flags +
                ["-I", str(ROOT / "src"), "-I", str(ROOT / "src/net"),
                 "-idirafter", str(sdk / "psp/include"), str(path / "lists.c"), cjson,
                 "-o", str(path / "lists")], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            subprocess.run([str(path / "lists")], check=True, capture_output=True)


if __name__ == "__main__":
    unittest.main()
