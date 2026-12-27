#include "power_state.h"
#include "log.h"
#include <errno.h>
#include <pspkernel.h>
#include <psppower.h>
#include <stdatomic.h>
#include <stdint.h>

static atomic_int registered, watching, stop_video, exit_requested;
static atomic_uint acknowledged_generation;
/* Pack the phase, an event serial, and the network epoch in one word
   so a fallback cannot clear a fresh event or publish a stale epoch. */
static atomic_uint sleep_events, reported_flags;
static int unlock_report, unlock_status; /* Owned by the playback/UI thread. */
enum { AWAKE, ASLEEP_PENDING, RESUMING, FALLBACK_WAKE,
       PHASE_MASK = 3, SERIAL_STEP = 4, SERIAL_MASK = 0xfffc, EPOCH_SHIFT = 16 };

static int power_event(int count, int flags, void *context)
{
    (void)count;
    (void)context;
    unsigned int sleep = (unsigned int)flags & (PSP_POWER_CB_POWER_SWITCH | PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY);
    unsigned int wake = (unsigned int)flags & (PSP_POWER_CB_RESUMING | PSP_POWER_CB_RESUME_COMPLETE);
    if (sleep && atomic_load(&watching)) atomic_store(&stop_video, 1);
    if (sleep || wake) {
        unsigned int previous = atomic_load(&sleep_events);
        unsigned int next;
        do {
            unsigned int epoch = previous >> EPOCH_SHIFT;
            unsigned int phase = sleep ? ASLEEP_PENDING : previous & PHASE_MASK;
            if (wake) {
                if (phase == FALLBACK_WAKE) {
                    /* A late wake belongs to the cycle already handled by the fallback. */
                    if (wake & PSP_POWER_CB_RESUME_COMPLETE) phase = AWAKE;
                } else {
                    if (phase != RESUMING) ++epoch;
                    phase = wake & PSP_POWER_CB_RESUME_COMPLETE ? AWAKE : RESUMING;
                }
            }
            next = (epoch << EPOCH_SHIFT) | ((previous + SERIAL_STEP) & SERIAL_MASK) | phase;
        } while (!atomic_compare_exchange_weak(&sleep_events, &previous, next));
        atomic_fetch_or(&reported_flags, (unsigned int)flags);
    }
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

void power_state_request_exit(void)
{
    atomic_store(&exit_requested, 1);
}

int power_state_exit_requested(void)
{
    return atomic_load(&exit_requested);
}

int power_state_begin_video(void)
{
    if (!atomic_load(&registered) || power_state_exit_requested() || power_state_network_changed()) return -1;
    atomic_store(&stop_video, 0);
    atomic_store(&watching, 1);
    int rc = scePowerLock(0);
    if (rc < 0) {
        atomic_store(&watching, 0);
        atomic_store(&stop_video, 0);
        hikari_log("Playback: could not lock suspend (%08X)", rc);
    }
    return rc;
}

void power_state_end_video(void)
{
    if (!atomic_exchange(&watching, 0)) return;
    int interrupted = power_state_video_interrupted();
    /* The latched switch may suspend here. Do not wait for GU, storage, or logging first. */
    unlock_status = scePowerUnlock(0);
    atomic_store(&stop_video, 0);
    unlock_report = interrupted || unlock_status < 0;
}

int power_state_video_interrupted(void)
{
    return power_state_exit_requested() || atomic_load(&stop_video) || power_state_network_changed();
}

int power_state_network_changed(void)
{
    unsigned int events = atomic_load(&sleep_events);
    unsigned int phase = events & PHASE_MASK;
    return phase == ASLEEP_PENDING || phase == RESUMING ||
           (events >> EPOCH_SHIFT) != atomic_load(&acknowledged_generation);
}

int power_state_wake_pending(void)
{
    unsigned int phase = atomic_load(&sleep_events) & PHASE_MASK;
    return phase == ASLEEP_PENDING || phase == RESUMING;
}

void power_state_poll_wake(int network_idle)
{
    /* Main thread only, after releasing the player's power lock. Some firmware
       delivers RESUMING without RESUME_COMPLETE, or neither wake flag. */
    static uint64_t probe_at;
    static unsigned int observed;
    unsigned int sleep = atomic_load(&sleep_events);
    unsigned int phase = sleep & PHASE_MASK;
    if (phase == AWAKE || phase == FALLBACK_WAKE) {
        probe_at = 0;
        unsigned int events = atomic_exchange(&reported_flags, 0);
        if (unlock_report) {
            hikari_log("Power: suspend unlock 0x%08X", (unsigned int)unlock_status);
            unlock_report = 0;
        }
        if (events) hikari_log("Power: events 0x%08X, network generation %u", events,
                               power_state_network_generation());
        return;
    }
    uint64_t now = sceKernelGetSystemTimeWide();
    if (!probe_at || sleep != observed)
        probe_at = now + 1000000;
    observed = sleep;
    if (!network_idle || now < probe_at) return;
    /* If we observed a switch let recovery restart even when APCTL still reports
       GOT_IP: after a missed wake the previous sockets need not be valid. */
    unsigned int epoch = (sleep >> EPOCH_SHIFT) + (phase != RESUMING);
    unsigned int next = (epoch << EPOCH_SHIFT) | (sleep & SERIAL_MASK) | FALLBACK_WAKE;
    if (!atomic_compare_exchange_strong(&sleep_events, &sleep, next)) return;
    hikari_log("Power: wake callback incomplete, Wi-Fi recovery requested");
    probe_at = 0;
}

unsigned int power_state_network_generation(void)
{
    return atomic_load(&sleep_events) >> EPOCH_SHIFT;
}

void power_state_acknowledge_network(unsigned int generation)
{
    atomic_store(&acknowledged_generation, generation);
}

int power_state_wifi_due(int api_busy, int wifi_busy, uint64_t retry_at, uint64_t now)
{
    return !api_busy && !wifi_busy && now >= retry_at && !power_state_exit_requested() &&
           power_state_network_changed() && !power_state_wake_pending();
}

int power_state_network_current(unsigned int generation)
{
    unsigned int events = atomic_load(&sleep_events);
    unsigned int phase = events & PHASE_MASK;
    return !power_state_exit_requested() && phase != ASLEEP_PENDING && phase != RESUMING &&
           (events >> EPOCH_SHIFT) == generation && generation == atomic_load(&acknowledged_generation);
}

int power_state_connect_startup(int already_connected, int (*connect)(void))
{
    while (!power_state_exit_requested()) {
        power_state_poll_wake(1);
        if (power_state_wake_pending()) {
            sceKernelDelayThread(16000);
            continue;
        }
        unsigned int generation = power_state_network_generation();
        if (already_connected && !power_state_network_changed()) return 0;
        if (power_state_wake_pending()) continue;
        int rc = connect();
        if (power_state_exit_requested()) return -EINTR;
        /* Do not ACK a connection interrupted by a newer sleep, even if it
           briefly had a valid IP. Its owner tears it down before retrying. */
        if (power_state_wake_pending() || generation != power_state_network_generation()) continue;
        if (rc >= 0) power_state_acknowledge_network(generation);
        if (power_state_network_changed() && rc >= 0) continue;
        return rc;
    }
    return -EINTR;
}

int power_state_request_startup(int (*ready)(void), int (*attempt)(void *), void *context, int retry_read)
{
    if (ready()) return -EINTR;
    for (;;) {
        int rc = attempt(context);
        if (!power_state_network_changed()) return rc;
        /* A complete response still counts. Never replay a mutating request. */
        if (ready() || !rc || !retry_read) return rc;
    }
}
