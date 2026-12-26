#ifndef HIKARI_POWER_STATE_H
#define HIKARI_POWER_STATE_H

void power_state_register(void);
int power_state_begin_video(void);
void power_state_end_video(void);
int power_state_video_interrupted(void);
int power_state_network_changed(void);
void power_state_acknowledge_network(void);

#endif
