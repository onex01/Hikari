#ifndef HIKARI_POWER_STATE_H
#define HIKARI_POWER_STATE_H

void power_state_register(void);
int power_state_begin_video(void);
void power_state_end_video(void);
int power_state_video_interrupted(void);
int power_state_network_changed(void);
int power_state_wake_pending(void);
void power_state_poll_wake(int network_idle);
unsigned int power_state_network_generation(void);
void power_state_acknowledge_network(unsigned int generation);

#endif
