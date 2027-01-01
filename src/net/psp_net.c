/* Wi-Fi, socket, NTP and ARK RNG code adapted from YMPSP (see licenses/YMPSP-MIT.txt). */
#include "psp_net.h"
#include "log.h"
#include "power_state.h"
#include "diagnostics.h"

#include <errno.h>
#include <string.h>
#include <pspkernel.h>
#include <pspnet.h>
#include <pspnet_apctl.h>
#include <pspnet_inet.h>
#include <psprtc.h>
#include <psputility.h>
#include <pspwlan.h>
#include <mbedtls/entropy.h>

enum {
    WIFI_MAX_PROFILE = 9,
    WIFI_TIMEOUT_US = 25000000,
    CONNECT_TIMEOUT_US = 10000000,
    NTP_TIMEOUT_US = 3000000,
    NTP_PACKET_SIZE = 48
};

/* Covers current certificates, and the NTP rollover in 2036. */
#define MIN_UTC INT64_C(1704067200) /* 2024-01-01 */
#define MAX_UTC INT64_C(4102444800) /* 2100-01-01 */
#define NTP_UNIX_OFFSET UINT32_C(2208988800)

extern unsigned int sctrlKernelRand(void);

static time_t utc_base;
static uint64_t utc_base_us;

static int check_profile(int profile)
{
    int rc = sceUtilityCheckNetParam(profile);
    hikari_log("sceUtilityCheckNetParam(%d): 0x%08X", profile, (unsigned int)rc);
    return rc;
}

int psp_net_start(int preferred_profile, int *selected_profile, const char **stage)
{
    unsigned int generation = power_state_network_generation();
    *selected_profile = 0;
    *stage = "Wi-Fi cancelled";
    if (power_state_exit_requested() || power_state_wake_pending()) return -EINTR;
    *stage = "Wi-Fi switch is off";
    int state = sceWlanGetSwitchState();
    hikari_log("WLAN switch: %d", state);
    if (!state)
        return -ENETDOWN;

    *stage = "Load NET COMMON";
    int rc = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    hikari_log("%s: 0x%08X", *stage, (unsigned int)rc);
    if (rc < 0)
        return rc;
    *stage = "Load NET INET";
    rc = sceUtilityLoadNetModule(PSP_NET_MODULE_INET);
    hikari_log("%s: 0x%08X", *stage, (unsigned int)rc);
    if (rc < 0)
        goto unload_common;

    *stage = "No saved Wi-Fi profile";
    rc = check_profile(preferred_profile);
    if (rc == 0) {
        *selected_profile = preferred_profile;
    } else {
        for (int profile = 1; profile <= WIFI_MAX_PROFILE; ++profile) {
            if (profile != preferred_profile && check_profile(profile) == 0) {
                *selected_profile = profile;
                break;
            }
        }
    }
    if (*selected_profile == 0) {
        rc = (int)PSP_NETPARAM_ERROR_BAD_NETCONF;
        goto unload_inet;
    }
    hikari_log("Selected Wi-Fi profile: %d", *selected_profile);

    *stage = "sceNetInit";
    rc = sceNetInit(256 * 1024, 0x1f, 4096, 0x1f, 4096);
    hikari_log("%s: 0x%08X", *stage, (unsigned int)rc);
    if (rc < 0)
        goto unload_inet;
    *stage = "sceNetInetInit";
    rc = sceNetInetInit();
    hikari_log("%s: 0x%08X", *stage, (unsigned int)rc);
    if (rc < 0)
        goto stop_net;
    *stage = "sceNetApctlInit";
    rc = sceNetApctlInit(0x1800, 48);
    hikari_log("%s: 0x%08X", *stage, (unsigned int)rc);
    if (rc < 0)
        goto stop_inet;

    *stage = "sceNetApctlConnect";
    rc = sceNetApctlConnect(*selected_profile);
    hikari_log("%s(%d): 0x%08X", *stage, *selected_profile, (unsigned int)rc);
    if (rc < 0)
        goto disconnect;

    uint64_t deadline = sceKernelGetSystemTimeWide() + WIFI_TIMEOUT_US;
    *stage = "Wi-Fi waiting for GOT_IP";
    int previous_state = -1;
    do {
        if (power_state_exit_requested() || power_state_wake_pending() ||
            generation != power_state_network_generation()) { rc = -EINTR; break; }
        rc = sceNetApctlGetState(&state);
        if (rc < 0)
            break;
        if (state != previous_state) {
            hikari_log("APCTL state: %d", state);
            previous_state = state;
        }
        if (state == PSP_NET_APCTL_STATE_GOT_IP)
            break;
        sceKernelDelayThread(100000);
    } while ((uint64_t)sceKernelGetSystemTimeWide() < deadline);
    if (rc >= 0 && state != PSP_NET_APCTL_STATE_GOT_IP)
        rc = -ETIMEDOUT;
    if (rc >= 0) {
        *stage = "sceNetResolverInit";
        rc = sceNetResolverInit();
        hikari_log("%s: 0x%08X", *stage, (unsigned int)rc);
        if (rc >= 0)
            return 0;
    }
disconnect:
    sceNetApctlDisconnect();
    sceNetApctlTerm();
stop_inet:
    sceNetInetTerm();
stop_net:
    sceNetTerm();
unload_inet:
    sceUtilityUnloadNetModule(PSP_NET_MODULE_INET);
unload_common:
    sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
    return rc;
}

void psp_net_stop(void)
{
    diagnostics_trace(TRACE_WIFI, 0x310, 0);
    int rc = sceNetResolverTerm();
    diagnostics_trace(TRACE_WIFI, 0x311, rc);
    diagnostics_trace(TRACE_WIFI, 0x312, 0);
    rc = sceNetApctlDisconnect();
    diagnostics_trace(TRACE_WIFI, 0x313, rc);
    diagnostics_trace(TRACE_WIFI, 0x314, 0);
    rc = sceNetApctlTerm();
    diagnostics_trace(TRACE_WIFI, 0x315, rc);
    diagnostics_trace(TRACE_WIFI, 0x316, 0);
    rc = sceNetInetTerm();
    diagnostics_trace(TRACE_WIFI, 0x317, rc);
    diagnostics_trace(TRACE_WIFI, 0x318, 0);
    rc = sceNetTerm();
    diagnostics_trace(TRACE_WIFI, 0x319, rc);
    diagnostics_trace(TRACE_WIFI, 0x31a, 0);
    rc = sceUtilityUnloadNetModule(PSP_NET_MODULE_INET);
    diagnostics_trace(TRACE_WIFI, 0x31b, rc);
    diagnostics_trace(TRACE_WIFI, 0x31c, 0);
    rc = sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
    diagnostics_trace(TRACE_WIFI, 0x31d, rc);
}

int psp_net_resolve(const char *host, struct in_addr *address)
{
    int id;
    uint32_t buffer[256];
    int rc = sceNetResolverCreate(&id, buffer, sizeof(buffer));
    if (rc < 0)
        return rc;
    rc = sceNetResolverStartNtoA(id, host, address, 3, 1);
    sceNetResolverDelete(id);
    return rc;
}

int psp_net_nonblocking_socket(int type)
{
    int fd = sceNetInetSocket(AF_INET, type, 0);
    if (fd < 0)
        return -sceNetInetGetErrno();
    int enabled = 1;
    if (sceNetInetSetsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &enabled, sizeof(enabled)) < 0) {
        int error = sceNetInetGetErrno();
        sceNetInetClose(fd);
        return -error;
    }
    return fd;
}

int psp_net_wait(int fd, short events, uint64_t deadline_us)
{
    SceNetInetPollfd poll_fd = { .fd = fd, .events = events };
    for (;;) {
        uint64_t now = sceKernelGetSystemTimeWide();
        if (now >= deadline_us)
            return -ETIMEDOUT;
        if (power_state_video_interrupted()) return -EINTR;
        uint64_t remaining_ms = (deadline_us - now + 999) / 1000;
        int rc = sceNetInetPoll(&poll_fd, 1, remaining_ms > 100 ? 100 : (int)remaining_ms);
        if (rc > 0) {
            /* A hangup/error still wakes the caller to collect EOF/socket error. */
            return (poll_fd.revents & SCE_NET_INET_POLLNVAL) ? -EBADF : 0;
        }
        if (rc == 0) continue;
        int error = sceNetInetGetErrno();
        if (error != EINTR)
            return -error;
    }
}

int psp_net_connect(struct in_addr address, unsigned short port, int (*interrupt)(void *), void *context)
{
    if (interrupt(context)) return -EINTR;
    int fd = psp_net_nonblocking_socket(SOCK_STREAM);
    if (fd < 0)
        return fd;
    struct sockaddr_in peer = {
        .sin_len = sizeof(peer), .sin_family = AF_INET,
        .sin_port = htons(port), .sin_addr = address
    };
    if (sceNetInetConnect(fd, (struct sockaddr *)&peer, sizeof(peer)) >= 0)
        return fd;

    int error = sceNetInetGetErrno();
    int rc = -error;
    if (error == EINPROGRESS || error == EAGAIN || error == EWOULDBLOCK) {
        uint64_t deadline = sceKernelGetSystemTimeWide() + CONNECT_TIMEOUT_US;
        do {
            uint64_t until = sceKernelGetSystemTimeWide() + 100000;
            rc = psp_net_wait(fd, SCE_NET_INET_POLLOUT, until < deadline ? until : deadline);
            if (interrupt(context)) { rc = -EINTR; break; }
        } while (rc == -ETIMEDOUT && (uint64_t)sceKernelGetSystemTimeWide() < deadline);
        if (rc == 0) {
            socklen_t length = sizeof(error);
            if (sceNetInetGetsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0)
                error = sceNetInetGetErrno();
            if (error == 0)
                return fd;
            rc = -error;
        }
    }
    sceNetInetClose(fd);
    return rc;
}

int psp_net_entropy(void *context, unsigned char *output, size_t length)
{
    (void)context;
    while (length > 0) {
        uint32_t word = sctrlKernelRand();
        size_t count = length < sizeof(word) ? length : sizeof(word);
        memcpy(output, &word, count);
        output += count;
        length -= count;
    }
    return 0;
}

int psp_net_seed(void)
{
    uint32_t first = sctrlKernelRand();
    for (int i = 0; i < 7; ++i) {
        if (sctrlKernelRand() != first)
            return 0;
    }
    return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
}

static int set_clock(int64_t seconds, uint64_t captured_us)
{
    if (seconds < MIN_UTC || seconds >= MAX_UTC || (int64_t)(time_t)seconds != seconds)
        return -ERANGE;
    utc_base = (time_t)seconds;
    utc_base_us = captured_us;
    return 0;
}

time_t psp_net_utc(void)
{
    if (utc_base == 0)
        return (time_t)-1;
    return utc_base + (time_t)(((uint64_t)sceKernelGetSystemTimeWide() - utc_base_us) / 1000000);
}

time_t __wrap_time(time_t *result)
{
    time_t now = psp_net_utc();
    if (result != NULL)
        *result = now;
    return now;
}

int psp_net_use_rtc(void)
{
    ScePspDateTime epoch = { .year = 1970, .month = 1, .day = 1 };
    u64 now, unix_epoch;
    u32 resolution = sceRtcGetTickResolution();
    if (resolution == 0 || sceRtcGetTick(&epoch, &unix_epoch) < 0 ||
        sceRtcGetCurrentTick(&now) < 0 || now < unix_epoch)
        return -ERANGE;
    return set_clock((int64_t)((now - unix_epoch) / resolution), sceKernelGetSystemTimeWide());
}

int psp_net_sync_clock(const char *host)
{
    struct sockaddr_in peer = {
        .sin_len = sizeof(peer), .sin_family = AF_INET, .sin_port = htons(123)
    };
    int rc = psp_net_resolve(host, &peer.sin_addr);
    if (rc < 0)
        return rc;

    int fd = psp_net_nonblocking_socket(SOCK_DGRAM);
    if (fd < 0)
        return fd;

    unsigned char request[NTP_PACKET_SIZE] = { (4 << 3) | 3 };
    psp_net_entropy(NULL, request + 40, 8);
    uint64_t sent_us = sceKernelGetSystemTimeWide();
    uint64_t deadline = sent_us + NTP_TIMEOUT_US;
    int sent = (int)sceNetInetSendto(fd, request, sizeof(request), 0,
                                     (struct sockaddr *)&peer, sizeof(peer));
    if (sent != sizeof(request)) {
        rc = sent < 0 ? -sceNetInetGetErrno() : -EIO;
        goto close_socket;
    }

    while ((rc = psp_net_wait(fd, SCE_NET_INET_POLLIN, deadline)) == 0) {
        unsigned char response[NTP_PACKET_SIZE];
        struct sockaddr_in source;
        socklen_t source_len = sizeof(source);
        int received = (int)sceNetInetRecvfrom(fd, response, sizeof(response), 0,
                                               (struct sockaddr *)&source, &source_len);
        if (received < 0) {
            int error = sceNetInetGetErrno();
            if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR)
                continue;
            rc = -error;
            break;
        }
        if (received < NTP_PACKET_SIZE || source_len < sizeof(source) ||
            source.sin_family != AF_INET || source.sin_addr.s_addr != peer.sin_addr.s_addr ||
            source.sin_port != peer.sin_port || memcmp(response + 24, request + 40, 8) != 0)
            continue;

        unsigned int version = (response[0] >> 3) & 7;
        if ((response[0] >> 6) == 3 || (version != 3 && version != 4) ||
            (response[0] & 7) != 4 || response[1] == 0 || response[1] > 15) {
            rc = -EPROTO;
            break;
        }

        uint32_t seconds, fraction;
        memcpy(&seconds, response + 40, sizeof(seconds));
        memcpy(&fraction, response + 44, sizeof(fraction));
        if (seconds == 0 && fraction == 0) {
            rc = -EPROTO;
            break;
        }
        uint64_t now = sceKernelGetSystemTimeWide();
        uint64_t micros = ((uint64_t)ntohl(fraction) * 1000000 >> 32) + (now - sent_us) / 2;
        uint32_t unix_seconds = ntohl(seconds) - NTP_UNIX_OFFSET;
        rc = set_clock((int64_t)unix_seconds + (int64_t)(micros / 1000000),
                       now - (micros % 1000000));
        break;
    }

close_socket:
    sceNetInetClose(fd);
    return rc;
}
