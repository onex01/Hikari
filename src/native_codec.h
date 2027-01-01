#ifndef HIKARI_NATIVE_CODEC_H
#define HIKARI_NATIVE_CODEC_H
#include "native_avc.h"

typedef struct Decoder Decoder;
Decoder *decoder_create(void);
void decoder_destroy(Decoder *decoder);
int decoder_video(Decoder *decoder, AvcFrame *frame);
int decoder_drain(Decoder *decoder);
int decoder_picture(Decoder *decoder);
void decoder_drop_picture(Decoder *decoder);
int decoder_is_software(const Decoder *decoder);
int decoder_audio(Decoder *decoder, const unsigned char *data, size_t size, int rate, int mp3);
void decoder_present(Decoder *decoder, unsigned sar_num, unsigned sar_den, int wide,
                     const char *status, unsigned progress, unsigned buffer_start, unsigned buffered);
#endif
