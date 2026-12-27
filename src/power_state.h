#ifndef HIKARI_POWER_STATE_H
#define HIKARI_POWER_STATE_H
#include <stdint.h>

void power_state_register(void);
void power_state_request_exit(void);
int power_state_exit_requested(void);
int power_state_begin_video(void);
void power_state_end_video(void);
int power_state_video_interrupted(void);
int power_state_network_changed(void);
int power_state_wake_pending(void);
void power_state_poll_wake(int network_idle);
unsigned int power_state_network_generation(void);
void power_state_acknowledge_network(unsigned int generation);
/* Recheck after the API owner is joined, and while the UI waits for input. */
int power_state_wifi_due(int api_busy, int wifi_busy, uint64_t retry_at, uint64_t now);
/* Fresh gate for applying synchronous network results or rendering afterward. */
int power_state_network_current(unsigned int generation);
/* For the exclusive startup network owner, before the catalog starts its worker. */
int power_state_connect_startup(int already_connected, int (*connect)(void));
int power_state_request_startup(int (*ready)(void), int (*attempt)(void *), void *context, int retry_read);

#endif
