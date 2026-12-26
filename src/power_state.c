#include "power_state.h"
#include "log.h"
#include <pspkernel.h>
#include <pspnet_apctl.h>
#include <psppower.h>
#include <stdatomic.h>
#include <stdint.h>

static atomic_int registered, watching, stop_video;
static atomic_uint network_generation, acknowledged_generation;
static atomic_uint sleep_events, reported_flags;
static int resuming; /* Owned by the power callback thread. */
static const unsigned int sleep_mask = PSP_POWER_CB_POWER_SWITCH | PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY;
enum { SLEEP_FLAGS_SHIFT = 16 };

static int power_event(int count, int flags, void *context)
{
    (void)count;
    (void)context;
    unsigned int sleep = (unsigned int)flags & sleep_mask;
    unsigned int wake = (unsigned int)flags & (PSP_POWER_CB_RESUMING | PSP_POWER_CB_RESUME_COMPLETE);
    if (sleep) {
        /* Keep a serial with the flags so a stale fallback probe cannot clear a new event. */
        unsigned int previous = atomic_load(&sleep_events);
        unsigned int next;
        do {
            next = (((previous >> SLEEP_FLAGS_SHIFT) + 1) << SLEEP_FLAGS_SHIFT) |
                   ((previous | (sleep >> SLEEP_FLAGS_SHIFT)) & 0xffffu);
        } while (!atomic_compare_exchange_weak(&sleep_events, &previous, next));
        resuming = 0;
        if (atomic_load(&watching)) atomic_store(&stop_video, 1);
    }
    if (wake) {
        if (!resuming || (wake & PSP_POWER_CB_RESUMING)) atomic_fetch_add(&network_generation, 1);
        resuming = !(wake & PSP_POWER_CB_RESUME_COMPLETE);
        atomic_fetch_and(&sleep_events, ~0xffffu);
    }
    if (sleep || wake) atomic_fetch_or(&reported_flags, sleep | wake);
    return 0;
}

void power_state_register(void)
{
    SceUID callback = sceKernelCreateCallback("Hikari power", power_event, NULL);
    int slot = callback < 0 ? callback : scePowerRegisterCallback(-1, callback);
    if (slot < 0) {
        hikari_log("Power callback unavailable: 0x%08X", (unsigned int)slot);
        if (callback >= 0) sceKernelDeleteCallback(callback);
    } else atomic_store(&registered, 1);
}

int power_state_begin_video(void)
{
    if (!atomic_load(&registered) || power_state_network_changed()) return -1;
    atomic_store(&stop_video, 0);
    atomic_store(&watching, 1);
    int rc = scePowerLock(0);
    if (rc < 0) {
        atomic_store(&watching, 0);
        hikari_log("Playback: could not lock suspend (%08X)", rc);
    }
    return rc;
}

void power_state_end_video(void)
{
    if (!atomic_exchange(&watching, 0)) return;
    int interrupted = atomic_exchange(&stop_video, 0);
    if (interrupted) hikari_log("Power: catalog displayed, releasing suspend lock");
    int rc = scePowerUnlock(0);
    if (interrupted || rc < 0) hikari_log("Power: suspend unlock 0x%08X", (unsigned int)rc);
}

int power_state_video_interrupted(void)
{
    return atomic_load(&stop_video) || power_state_network_changed();
}

int power_state_network_changed(void)
{
    return power_state_wake_pending() ||
           power_state_network_generation() != atomic_load(&acknowledged_generation);
}

int power_state_wake_pending(void)
{
    return (atomic_load(&sleep_events) & 0xffffu) != 0;
}

void power_state_poll_wake(int network_idle)
{
    /* Main thread only. The timer is a fallback for firmware missing a wake callback. */
    static uint64_t probe_at;
    unsigned int events = atomic_exchange(&reported_flags, 0);
    if (events) hikari_log("Power: events 0x%08X, network generation %u", events,
                           power_state_network_generation());
    unsigned int sleep = atomic_load(&sleep_events);
    unsigned int flags = (sleep & 0xffffu) << SLEEP_FLAGS_SHIFT;
    if (!flags) {
        probe_at = 0;
        return;
    }
    uint64_t now = sceKernelGetSystemTimeWide();
    if (!probe_at || (events & sleep_mask))
        probe_at = now + 1000000;
    if (!network_idle || now < probe_at) return;
    int state;
    int lost = sceNetApctlGetState(&state) < 0 || state != PSP_NET_APCTL_STATE_GOT_IP;
    /* A switch event alone need not mean that the system actually slept. */
    if (!atomic_compare_exchange_strong(&sleep_events, &sleep, sleep & ~0xffffu)) return;
    if (lost || (flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY))) {
        atomic_fetch_add(&network_generation, 1);
        hikari_log("Power: wake callback missing, Wi-Fi recovery requested (link lost=%d)", lost);
    }
    probe_at = 0;
}

unsigned int power_state_network_generation(void)
{
    return atomic_load(&network_generation);
}

void power_state_acknowledge_network(unsigned int generation)
{
    atomic_store(&acknowledged_generation, generation);
}
