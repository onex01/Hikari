#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
PSPDEV=${PSPDEV:-/mnt/LinuxFile/Github/tmp/Hikari/pspdev}
mkdir -p build/host
# Override CJSON_LIB for distributions with a different soname/location.
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -g \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -Isrc -Isrc/net -isystem "$PSPDEV/psp/sdk/include" -idirafter "$PSPDEV/psp/include" \
    tests/test_core.c src/api.c src/net/http_response.c src/playback.c src/playback_url.c src/native_hls.c src/native_ts.c src/native_avc.c src/home_hubs.c src/catalog_disk.c src/history_queue.c src/power_state.c src/storage_sync.c src/catalog_shutdown.c src/osk.c \
    "${CJSON_LIB:-/usr/lib/x86_64-linux-gnu/libcjson.so.1.7.18}" -Wl,--wrap=fsync \
    -o build/host/test_core
test_binary="$PWD/build/host/test_core"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/hikari-tests.XXXXXX")
trap 'rm -rf -- "$test_dir"' EXIT
cd "$test_dir"
ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}" "$test_binary"
ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}" "$test_binary" osk-status
ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}" "$test_binary" osk-shutdown
