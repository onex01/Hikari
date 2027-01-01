"""Compile the actual debug-only startup probe with an in-memory page callback."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent


class ProfileListStartupDiagnosticTests(unittest.TestCase):
    def test_owned_read_only_startup_probe(self):
        source = (ROOT / "src/net_test.c").read_text()
        start = source.index("#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS\nstatic void profile_lists_startup_diagnostic(")
        end = source.index("\nstatic int load_details(", start)
        callback = source[start:end]
        startup = source[source.index("int main("):]
        self.assertIn("#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS\n"
                      "            profile_lists_startup_diagnostic(token);\n"
                      "            if (power_state_exit_requested()) break;\n"
                      "#endif\n            startup_owner = 0;", startup)
        harness = r'''
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "catalog_ui.h"

static int active_profile_id = 42, startup_owner = 1;
static int calls, allocs, frees, fail_allocation, fail_request, exit_after, exit_requested;
static void *probe_calloc(size_t count, size_t size)
{
    assert(count == 1 && size == sizeof(Catalog));
    ++allocs;
    return fail_allocation ? NULL : calloc(count, size);
}
static void probe_free(void *data)
{
    const unsigned char *bytes = data;
    for (size_t i = 0; i < sizeof(Catalog); ++i) assert(bytes[i] == 0);
    ++frees;
    free(data);
}
static int power_state_exit_requested(void) { return exit_requested; }
void secret_clear(void *data, size_t size) { memset(data, 0, size); }
static void hikari_log(const char *format, ...) { (void)format; }
static void hikari_log_sync(void) {}
static int load_page(const char *token, enum LibraryList list, int page, const char *query,
                     Catalog *catalog, int *next, int *total)
{
    assert(startup_owner == 1 && active_profile_id == 42);
    assert(!strcmp(token, "test-token") && page == 0 && query == NULL);
    assert((int)list == WATCHING + calls);
    ++calls;
    memset(catalog, 0x5a, sizeof(*catalog));
    *next = 0; *total = 7;
    if (calls == exit_after) exit_requested = 1;
    return calls == fail_request ? CATALOG_AUTH_REQUIRED : 0;
}
#define calloc probe_calloc
#define free probe_free
'''
        main = r'''
int main(void)
{
    profile_lists_startup_diagnostic("test-token");
    assert(calls == 5 && allocs == 1 && frees == 1);
    calls = 0; fail_request = 3;
    profile_lists_startup_diagnostic("test-token");
    assert(calls == 3 && allocs == 2 && frees == 2);
    calls = 0; fail_request = 0; exit_after = 2;
    profile_lists_startup_diagnostic("test-token");
    assert(calls == 2 && allocs == 3 && frees == 3);
    calls = 0;
    profile_lists_startup_diagnostic("test-token");
    assert(calls == 0 && allocs == 3 && frees == 3);
    exit_requested = 0; exit_after = 0; startup_owner = 0;
    profile_lists_startup_diagnostic("test-token");
    assert(calls == 0 && allocs == 3 && frees == 3);
    startup_owner = 1; active_profile_id = 0;
    profile_lists_startup_diagnostic("test-token");
    assert(calls == 0 && allocs == 3 && frees == 3);
    active_profile_id = 42; fail_allocation = 1;
    profile_lists_startup_diagnostic("test-token");
    assert(calls == 0 && allocs == 4 && frees == 3);
    return 0;
}
'''
        sdk = Path(os.environ.get("PSPDEV", "/mnt/LinuxFile/Github/tmp/Hikari/pspdev"))
        with tempfile.TemporaryDirectory(prefix="hikari-api-lists-startup-") as directory:
            path = Path(directory)
            (path / "probe.c").write_text(harness + callback + main)
            compiler = shlex.split(os.environ.get("CC", "cc"))
            built = subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                "-DHIKARI_PROFILE_LIST_DIAGNOSTICS", "-I", str(ROOT / "src"),
                "-idirafter", str(sdk / "psp/include"), str(path / "probe.c"),
                "-o", str(path / "probe")], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            subprocess.run([str(path / "probe")], check=True, capture_output=True)


if __name__ == "__main__":
    unittest.main()
