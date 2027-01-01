#ifndef HIKARI_NATIVE_CODEC_H
#define HIKARI_NATIVE_CODEC_H
#include "native_avc.h"

typedef struct Decoder Decoder;
typedef struct {
    uint64_t decode_us, output_us;
    unsigned calls, decode_max_us, output_max_us, submit_gap_max_us, gaps_over_50ms;
    unsigned rest_observations, rest_min, rest_max, empty_observations, rest_errors;
} AudioDiagnostics;
Decoder *decoder_create(void);
void decoder_destroy(Decoder *decoder);
int decoder_video(Decoder *decoder, AvcFrame *frame);
int decoder_drain(Decoder *decoder);
int decoder_picture(Decoder *decoder);
void decoder_drop_picture(Decoder *decoder);
int decoder_is_software(const Decoder *decoder);
int decoder_audio(Decoder *decoder, const unsigned char *data, size_t size, int rate, int mp3);
/* Snapshot and reset the measurement window. Playback timing is unchanged. */
void decoder_audio_diagnostics(Decoder *decoder, AudioDiagnostics *stats);
void decoder_present(Decoder *decoder, unsigned sar_num, unsigned sar_den, int wide,
                     const char *status, unsigned progress, unsigned buffer_start, unsigned buffered);
#endif
