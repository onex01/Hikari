"""Compile the playback-sync callback with a recording transport, without API I/O."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent


class PlaybackSyncMethodTests(unittest.TestCase):
    def test_history_get_then_episode_post(self):
        source = (ROOT / "src/net_test.c").read_text()
        start = source.index("static HistoryResult record_history(")
        end = source.index("\nstatic int restore_wifi(", start)
        callback = source[start:end]
        harness = r'''
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "history_queue.h"

typedef enum { API_READ, API_FORM, API_SEARCH_JSON, API_JSON } ApiRequest;
typedef struct { int code; } cJSON;
static int active_profile_id = 42, calls, fail_request, fail_status;

static cJSON *authenticated_request_status(const char *stage, const char *route,
    const char *token, const char *body, int quiet, ApiRequest kind, int *http_status)
{
    static cJSON result;
    ++calls;
    assert(!strcmp(token, "test-token") && quiet == 1 && kind == API_FORM);
    if (calls == 1) {
        assert(!strcmp(stage, "Record history"));
        assert(!strcmp(route, "/history/add/12/8/3"));
        assert(body == NULL); /* GET mutation, with automatic read retry disabled. */
    } else {
        assert(calls == 2 && !strcmp(stage, "Record watched episode"));
        assert(!strcmp(route, "/episode/watch/12/8/3"));
        assert(body != NULL && body[0] == 0); /* POST with an empty body. */
    }
    *http_status = calls == fail_request ? fail_status : 200;
    result.code = calls == fail_request ? -1 : 0;
    return &result;
}

static int api_code(cJSON *root, int *code) { *code = root->code; return 0; }
static void cJSON_Delete(cJSON *root) { (void)root; }
static void hikari_log(const char *format, ...) { (void)format; }
static int api_http_auth_denied(int status) { return status == 401 || status == 403; }
HistoryResult history_result_from_response(int status, int code)
{
    if (api_http_auth_denied(status)) return HISTORY_AUTH_REQUIRED;
    return status == 200 && code == 0 ? HISTORY_RECORDED : HISTORY_RETRY;
}
'''
        main = r'''
int main(void)
{
    assert(record_history("test-token", 12, 8, 3) == HISTORY_RECORDED);
    assert(calls == 2);
    calls = 0; fail_request = 1; fail_status = 405;
    assert(record_history("test-token", 12, 8, 3) == HISTORY_RETRY);
    assert(calls == 1); /* No episode ACK when adding history failed. */
    calls = 0; fail_request = 2; fail_status = 503;
    assert(record_history("test-token", 12, 8, 3) == HISTORY_RETRY);
    assert(calls == 2); /* Keep the outbox entry until both operations succeed. */
    calls = 0; active_profile_id = 0;
    assert(record_history("test-token", 12, 8, 3) == HISTORY_AUTH_REQUIRED);
    assert(!calls);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="hikari-api-method-") as directory:
            path = Path(directory)
            (path / "methods.c").write_text(harness + callback + main)
            compiler = shlex.split(os.environ.get("CC", "cc"))
            built = subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                           "-I", str(ROOT / "src"), str(path / "methods.c"),
                           "-o", str(path / "methods")], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            subprocess.run([str(path / "methods")], check=True, capture_output=True)


if __name__ == "__main__":
    unittest.main()
