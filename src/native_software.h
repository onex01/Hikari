#ifndef HIKARI_NATIVE_SOFTWARE_H
#define HIKARI_NATIVE_SOFTWARE_H
#include "native_avc.h"
typedef struct SoftwareDecoder SoftwareDecoder;
SoftwareDecoder *software_open(const AvcFrame *frame);
void software_close(SoftwareDecoder *decoder);
int software_decode(SoftwareDecoder *decoder, AvcFrame *frame);
int software_picture(SoftwareDecoder *decoder, unsigned short *pixels, int stride);
#endif
