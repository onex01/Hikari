#include "power_state.h"
#include "log.h"
#include <pspkernel.h>
#include <psppower.h>
#include <stdatomic.h>

static atomic_int watching, stop_video;
static atomic_uint network_generation, acknowledged_generation;
static int registered;

static int power_event(int count, int flags, void *context)
{
    (void)count;
    (void)context;
    if (flags & (PSP_POWER_CB_RESUMING | PSP_POWER_CB_RESUME_COMPLETE))
        atomic_fetch_add(&network_generation, 1);
    if ((flags & (PSP_POWER_CB_POWER_SWITCH | PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)) &&
        atomic_load(&watching)) atomic_store(&stop_video, 1);
    return 0;
}

void power_state_register(void)
{
    SceUID callback = sceKernelCreateCallback("Hikari power", power_event, NULL);
    if (callback < 0) return;
    int slot = scePowerRegisterCallback(-1, callback);
    if (slot < 0) sceKernelDeleteCallback(callback);
    else registered = 1;
}

int power_state_begin_video(void)
{
    if (!registered || power_state_network_changed()) return -1;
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
    int suspended = atomic_load(&stop_video);
    if (suspended) atomic_fetch_add(&network_generation, 1);
    atomic_store(&stop_video, 0);
    scePowerUnlock(0);
    /* Give the latched suspend request time to run before reopening network modules. */
    if (suspended) sceKernelDelayThread(250000);
}

int power_state_video_interrupted(void)
{
    return atomic_load(&stop_video) || power_state_network_changed();
}

int power_state_network_changed(void)
{
    return atomic_load(&network_generation) != atomic_load(&acknowledged_generation);
}

void power_state_acknowledge_network(void)
{
    atomic_store(&acknowledged_generation, atomic_load(&network_generation));
}
