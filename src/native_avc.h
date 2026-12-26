#ifndef HIKARI_NATIVE_AVC_H
#define HIKARI_NATIVE_AVC_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    unsigned char sps[1024], pps[1024];
    unsigned sps_size, pps_size, width, height, profile;
    unsigned level, references, sar_num, sar_den;
    unsigned char *packet;
    size_t size;
    int key;
} AvcFrame;

int avc_sample(AvcFrame *frame, const unsigned char *data, size_t size, int prefix);
int avc_hardware_supported(unsigned profile, unsigned width, unsigned height);
int avc_frame_hardware_supported(const AvcFrame *frame);
#endif
