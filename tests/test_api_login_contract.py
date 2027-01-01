"""Compile the sign-in flow against in-memory API responses and OSK input."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent


class LoginContractTests(unittest.TestCase):
    def test_paired_identity_and_legacy_fallback(self):
        source = (ROOT / "src/net_test.c").read_text()
        check = source[source.index("static int check_token("):source.index("static ProfileVerification fetch_profile(")]
        sign_in = source[source.index("static int sign_in("):source.index("static int resolve_profile_hint(")]
        harness = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "api.h"

typedef enum { API_READ, API_FORM } ApiRequest;
static int settings, osk_calls, api_calls, verify_calls, closed, cancel, verify_failed;
static const char *login = "username", *login_json, *verify_json;
static void report(const char *format, ...) { (void)format; }
static const char *ui_string(const int *value, const char *ru, const char *en)
{ (void)value; (void)ru; return en; }
static int osk_input(const char *prompt, char *value, size_t capacity)
{
    ++osk_calls;
    if (cancel) return cancel;
    if (osk_calls == 1) assert(strstr(prompt, "login or email"));
    snprintf(value, capacity, "%s", osk_calls == 1 ? login : "password");
    return 0;
}
static void startup_screen(const int *value, const char *ru, const char *en, int action, void *ready)
{ (void)value; (void)ru; (void)en; (void)action; (void)ready; }
static void https_api_close(void) { ++closed; }
static cJSON *request_json(const char *stage, const char *path, const char *form,
    int quiet, ApiRequest kind, int retry_startup_read, int *http_status)
{
    ++api_calls;
    assert(!strcmp(stage, "Sign in") && !strcmp(path, "/auth/signIn"));
    assert(quiet == 0 && kind == API_FORM && retry_startup_read == 0 && http_status == NULL);
    assert(!strcmp(form, !strcmp(login, "username") ? "login=username&password=password" :
        "login=user%40example.com&password=password"));
    return api_json_parse(login_json, strlen(login_json));
}
static cJSON *authenticated_request(const char *stage, const char *route, const char *token,
    const char *body, int quiet, ApiRequest kind)
{
    ++verify_calls;
    assert(!strcmp(stage, "Verify login") && !strcmp(route, "/profile/info"));
    assert(!strcmp(token, "test-token") && body == NULL && quiet == 0 && kind == API_READ);
    return verify_failed ? NULL : api_json_parse(verify_json, strlen(verify_json));
}
'''
        main = r'''
static void reset(void)
{ osk_calls = api_calls = verify_calls = closed = cancel = verify_failed = 0; }
int main(void)
{
    api_json_init();
    char token[TOKEN_CAPACITY] = {0};
    Profile profile = { .id = 77, .login = "old" };
    login_json = "{\"code\":0,\"profile\":{\"id\":42,\"login\":\"own\"},\"profileToken\":{\"id\":\"999\",\"token\":\"test-token\"}}";
    verify_json = "{\"code\":0}";
    assert(sign_in(token, &profile) == 0 && profile.id == 42 && !strcmp(profile.login, "own"));
    assert(osk_calls == 2 && api_calls == 1 && verify_calls == 1 && !closed);
    reset(); login = "user@example.com";
    verify_json = "{\"code\":0,\"profile\":{\"id\":43,\"login\":\"different-hint\"}}";
    assert(sign_in(token, &profile) == 0 && profile.id == 42 && !strcmp(profile.login, "own"));
    reset(); login_json = "{\"code\":0,\"profileToken\":{\"id\":\"999\",\"token\":\"test-token\"}}";
    verify_json = "{\"code\":0}";
    assert(sign_in(token, &profile) == 0 && profile.id == 0 && !profile.login[0]);
    reset(); verify_json = "{\"code\":0,\"profile\":{\"id\":43}}";
    assert(sign_in(token, &profile) == 0 && profile.id == 43);
    reset(); verify_json = "{\"code\":0,\"is_my_profile\":false}";
    assert(sign_in(token, &profile) < 0 && closed == 1);
    reset(); verify_failed = 1;
    assert(sign_in(token, &profile) < 0 && closed == 1);
    reset(); cancel = 1;
    assert(sign_in(token, &profile) < 0 && osk_calls == 1 && !api_calls && !verify_calls);
    reset(); login_json = "{\"code\":1}";
    assert(sign_in(token, &profile) < 0 && api_calls == 1 && !verify_calls && !token[0]);
    return 0;
}
'''
        sdk = Path(os.environ.get("PSPDEV", "/mnt/LinuxFile/Github/tmp/Hikari/pspdev"))
        with tempfile.TemporaryDirectory(prefix="hikari-api-login-") as directory:
            path = Path(directory)
            (path / "login.c").write_text(harness + check + sign_in + main)
            compiler = shlex.split(os.environ.get("CC", "cc"))
            built = subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                "-ffunction-sections", "-fdata-sections", "-D_POSIX_C_SOURCE=200809L",
                "-I", str(ROOT / "src"), "-idirafter", str(sdk / "psp/include"),
                str(path / "login.c"), str(ROOT / "src/api.c"), "-Wl,--gc-sections",
                os.environ.get("CJSON_LIB", "/usr/lib/x86_64-linux-gnu/libcjson.so.1.7.18"),
                "-o", str(path / "login")], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(path / "login")], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stderr)


if __name__ == "__main__":
    unittest.main()
