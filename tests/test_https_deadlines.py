"""Run actual HTTPS timeout/control functions with a deterministic clock and TLS I/O."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent


class HttpsDeadlineTests(unittest.TestCase):
    def test_control_total_budget_and_stream_inactivity(self):
        source = (ROOT / "src/net/https.c").read_text()
        connection = source[source.index("typedef struct {"):source.index("/* Positive: retry")]
        io = source[source.index("static int retry_io("):source.index("enum { IMAGE =")]
        write = source[source.index("static int write_request("):source.index("static int request_https(")]
        control = source[source.index("static int hub_post("):source.index("int https_hub_submit(")]
        harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include "http_response.h"

typedef struct { int unused; } mbedtls_ssl_context;
enum { ASSET_TIMEOUT_US = 8000000, SCE_NET_INET_POLLIN = 1, SCE_NET_INET_POLLOUT = 2,
       MBEDTLS_ERR_SSL_WANT_READ = -10, MBEDTLS_ERR_SSL_WANT_WRITE = -11,
       MBEDTLS_ERR_NET_POLL_FAILED = -12, MBEDTLS_ERR_SSL_TIMEOUT = -13,
       MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY = -14, MBEDTLS_ERR_NET_SEND_FAILED = -15,
       MBEDTLS_ERR_NET_RECV_FAILED = -16 };
static uint64_t clock_us, read_advance, write_advance, connect_advance;
static int stopped, read_calls, write_calls, wait_calls, connect_fail, wanted_reads, wanted_writes;
static size_t write_chunk;
static int response_parts, socket_calls;
static int sceNetInetSend(int fd, const void *buffer, size_t length, int flags)
{ (void)fd; (void)buffer; (void)flags; ++socket_calls; return (int)length; }
static int sceNetInetRecv(int fd, void *buffer, size_t length, int flags)
{ (void)fd; (void)buffer; (void)flags; ++socket_calls; return (int)length; }
static int sceNetInetGetErrno(void) { return EAGAIN; }
static int64_t sceKernelGetSystemTimeWide(void) { return (int64_t)clock_us; }
static int power_state_exit_requested(void) { return stopped; }
static int power_state_network_changed(void) { return 0; }
static int psp_net_wait(int fd, short events, uint64_t until)
{
    (void)fd; assert(events == SCE_NET_INET_POLLIN || events == SCE_NET_INET_POLLOUT);
    ++wait_calls;
    assert(until >= clock_us && until - clock_us <= 100000);
    clock_us = until;
    return -ETIMEDOUT;
}
static int mbedtls_ssl_read(mbedtls_ssl_context *ssl, unsigned char *buffer, size_t capacity)
{
    (void)ssl; assert(capacity > 0); ++read_calls;
    if (wanted_reads) return MBEDTLS_ERR_SSL_WANT_READ;
    clock_us += read_advance; buffer[0] = 'x'; return 1;
}
static int mbedtls_ssl_write(mbedtls_ssl_context *ssl, const unsigned char *buffer, size_t size)
{
    (void)ssl; (void)buffer; ++write_calls;
    if (wanted_writes) return MBEDTLS_ERR_SSL_WANT_WRITE;
    clock_us += write_advance;
    return write_chunk && write_chunk < size ? (int)write_chunk : (int)size;
}
static void mbedtls_platform_zeroize(void *data, size_t size) { memset(data, 0, size); }
static void hikari_log(const char *format, ...) { (void)format; }
'''
        stubs = r'''
struct MediaConnection {
    Connection connection;
    const char *hub_host;
    int public_hub;
    char viewer[33];
};
typedef struct MediaConnection MediaConnection;
static void disconnect(MediaConnection *media) { media->connection.fd = -1; }
static int connect_tls(MediaConnection *media, const char *host, int timeout,
                       char *diagnostic, size_t capacity)
{
    (void)host; (void)diagnostic; (void)capacity;
    assert(media->connection.request_deadline_us == clock_us + (uint64_t)timeout);
    clock_us += connect_advance;
    /* The real handshake has its own phase deadline. Control budget must cap it. */
    media->connection.deadline_us = clock_us + timeout;
    return connect_fail ? -1 : 0;
}
const char *http_stream_response(HttpRead read, void *context, HttpResponse *response,
                                 HttpSink sink, void *sink_context, size_t limit,
                                 const HttpRange *range, int *io_error)
{
    (void)sink; (void)sink_context; (void)limit; (void)range;
    unsigned char buffer[1];
    for (int i = 0; i < response_parts; ++i) {
        int result = read(context, buffer, sizeof(buffer));
        if (result < 0) { *io_error = result; return "read failed"; }
    }
    response->status = 200;
    return NULL;
}
'''
        main = r'''
static void reset(void)
{
    clock_us = 1; read_advance = write_advance = connect_advance = 0;
    stopped = read_calls = write_calls = wait_calls = connect_fail = wanted_reads = wanted_writes = 0;
    response_parts = 1; write_chunk = 0; socket_calls = 0;
}
int main(void)
{
    unsigned char buffer[1];
    HttpResponse response;
    MediaConnection media = { .connection = {.fd = -1, .media = 1}, .hub_host = "192.168.1.154" };
    reset(); connect_advance = 300000; read_advance = 200000; response_parts = 3;
    assert(hub_post(&media, "/cancel", "", "", NULL, NULL, 0, &response, 1000000) == 0);
    assert(clock_us == 900001 && read_calls == 3 && !media.connection.request_deadline_us);

    /* A slow peer must not gain another 8 seconds for every byte. */
    reset(); connect_advance = 600000; read_advance = 250000; response_parts = 4;
    assert(hub_post(&media, "/cancel", "", "", NULL, NULL, 0, &response, 1000000) < 0);
    assert(read_calls == 2 && clock_us == 1100001 && !media.connection.request_deadline_us);

    /* Setup consumes the same total budget, with no new budget for request writes. */
    reset(); connect_advance = 1100000;
    assert(hub_post(&media, "/cancel", "", "", NULL, NULL, 0, &response, 1000000) < 0);
    assert(!write_calls && !read_calls && !media.connection.request_deadline_us);
    reset(); connect_fail = 1;
    assert(hub_post(&media, "/cancel", "", "", NULL, NULL, 0, &response, 1000000) < 0);
    assert(!media.connection.request_deadline_us);
    reset(); stopped = 1;
    assert(hub_post(&media, "/cancel", "", "", NULL, NULL, 0, &response, 1000000) < 0);
    assert(!media.connection.request_deadline_us && !write_calls);

    /* Partial writes also obey an absolute deadline when they never return WANT_WRITE. */
    reset(); write_chunk = 1; write_advance = 300000;
    assert(hub_post(&media, "/cancel", "", "", NULL, NULL, 0, &response, 1000000) < 0);
    assert(write_calls == 4 && !read_calls && !media.connection.request_deadline_us);
    reset(); wanted_writes = 1;
    assert(hub_post(&media, "/cancel", "", "", NULL, NULL, 0, &response, 1000000) < 0);
    assert(clock_us == 1000001 && wait_calls == 10 && !read_calls);
    reset(); wanted_reads = 1;
    assert(hub_post(&media, "/cancel", "", "", NULL, NULL, 0, &response, 1000000) < 0);
    assert(clock_us == 1000001 && wait_calls == 10);

    /* TCP connect's interrupt callback stops at the same control deadline. */
    reset(); media.connection.request_deadline_us = 1000001;
    clock_us = 1000000; assert(!interrupt_connection(&media.connection));
    assert(send_data(&media.connection, buffer, 1) == 1);
    assert(receive_data(&media.connection, buffer, 1) == 1);
    assert(socket_calls == 2);
    clock_us = 1000001; assert(interrupt_connection(&media.connection));
    assert(send_data(&media.connection, buffer, 1) == MBEDTLS_ERR_SSL_TIMEOUT);
    assert(receive_data(&media.connection, buffer, 1) == MBEDTLS_ERR_SSL_TIMEOUT);
    assert(socket_calls == 2);
    media.connection.request_deadline_us = 0;

    /* Streaming retains the sliding 8-second inactivity window after control returns. */
    reset(); media.connection.deadline_us = 2; read_advance = 7000000;
    assert(read_https(&media.connection, buffer, 1) == 1);
    assert(read_https(&media.connection, buffer, 1) == 1 && clock_us == 14000001);
    wanted_reads = 1;
    assert(read_https(&media.connection, buffer, 1) == MBEDTLS_ERR_SSL_TIMEOUT);
    assert(clock_us == 22000001);

    /* Non-media API reads retain their existing fixed deadline. */
    reset(); media.connection.media = 0; media.connection.deadline_us = 2; clock_us = 2;
    assert(read_https(&media.connection, buffer, 1) == MBEDTLS_ERR_SSL_TIMEOUT && !read_calls);
    reset(); media.connection.media = 1; stopped = 1;
    assert(read_https(&media.connection, buffer, 1) == MBEDTLS_ERR_NET_POLL_FAILED && !read_calls);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="hikari-https-deadlines-") as directory:
            path = Path(directory)
            (path / "timeouts.c").write_text(harness + connection + io + write + stubs + control + main)
            compiler = shlex.split(os.environ.get("CC", "cc"))
            built = subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                "-I", str(ROOT / "src/net"), str(path / "timeouts.c"), "-o", str(path / "timeouts")],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            run = subprocess.run([str(path / "timeouts")], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
