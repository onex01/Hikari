#include "native_software.h"
#include "log.h"
#include <libavcodec/avcodec.h>
#include <libavutil/log.h>
#include <pspkernel.h>
#include <stdlib.h>
#include <string.h>

struct SoftwareDecoder {
    AVCodecContext *context;
    AVFrame *picture;
    int width, height, draining;
};

void software_close(SoftwareDecoder *d)
{
    if (!d) return;
    av_frame_free(&d->picture);
    avcodec_free_context(&d->context);
    free(d);
}

SoftwareDecoder *software_open(const AvcFrame *frame)
{
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    SoftwareDecoder *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    av_log_set_level(AV_LOG_QUIET);
    d->width = frame->width;
    d->height = frame->height;
    d->context = avcodec_alloc_context3(codec);
    d->picture = av_frame_alloc();
    if (!codec || !d->context || !d->picture) goto fail;
    AVCodecContext *ctx = d->context;
    ctx->max_pixels = 768 * 512;
    ctx->thread_count = 1;
    ctx->skip_loop_filter = AVDISCARD_ALL;
    ctx->skip_frame = AVDISCARD_NONREF;
    ctx->flags2 |= AV_CODEC_FLAG2_FAST;
    ctx->extradata_size = frame->sps_size + frame->pps_size + 8;
    ctx->extradata = av_mallocz(ctx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!ctx->extradata) goto fail;
    unsigned char *data = ctx->extradata;
    data[3] = 1;
    memcpy(data + 4, frame->sps, frame->sps_size);
    data += frame->sps_size + 4;
    data[3] = 1;
    memcpy(data + 4, frame->pps, frame->pps_size);
    if (avcodec_open2(ctx, codec, NULL) < 0) goto fail;
    hikari_log("H.264 software: %dx%d profile=%u", d->width, d->height, frame->profile);
    return d;
fail:
    software_close(d);
    return NULL;
}

int software_decode(SoftwareDecoder *d, AvcFrame *frame)
{
    AVPacket packet = {0};
    if (frame) {
        packet.data = frame->packet;
        packet.size = frame->size;
        for (size_t i = 0; i < frame->size;) {
            unsigned char *p = frame->packet + i;
            unsigned size = (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
            p[0] = p[1] = p[2] = 0;
            p[3] = 1;
            i += 4 + size;
        }
        memset(packet.data + packet.size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    }
    if (!d->draining) {
        int rc = avcodec_send_packet(d->context, frame ? &packet : NULL);
        if (rc < 0) { hikari_log("H.264 send: %d", rc); return -1; }
        d->draining = !frame;
    }
    int rc = avcodec_receive_frame(d->context, d->picture);
    if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return 0;
    if (rc < 0) { hikari_log("H.264 receive: %d", rc); return -1; }
    return 1;
}

static inline int clamp(int n)
{
    return n < 0 ? 0 : n > 255 ? 255 : n;
}

static inline unsigned short rgb(int y, int r, int g, int b)
{
    y = (y - 16) * 298 + 128;
    return (clamp((y + r) >> 8) >> 3) | ((clamp((y + g) >> 8) >> 2) << 5) |
           ((clamp((y + b) >> 8) >> 3) << 11);
}

int software_picture(SoftwareDecoder *d, unsigned short *pixels, int stride)
{
    AVFrame *f = d->picture;
    if (f->format != AV_PIX_FMT_YUV420P || f->width != d->width || f->height != d->height) return -1;
    for (int y = 0; y < f->height; y += 2) {
        const unsigned char *luma = f->data[0] + y * f->linesize[0];
        const unsigned char *u = f->data[1] + (y / 2) * f->linesize[1];
        const unsigned char *v = f->data[2] + (y / 2) * f->linesize[2];
        unsigned short *dst = pixels + y * stride;
        for (int x = 0; x < f->width; x += 2) {
            int cb = u[x / 2] - 128, cr = v[x / 2] - 128;
            int r = 409 * cr, g = -100 * cb - 208 * cr, b = 516 * cb;
            dst[x] = rgb(luma[x], r, g, b);
            dst[x+1] = rgb(luma[x+1], r, g, b);
            dst[x+stride] = rgb(luma[x+f->linesize[0]], r, g, b);
            dst[x+stride+1] = rgb(luma[x+f->linesize[0]+1], r, g, b);
        }
    }
    sceKernelDcacheWritebackRange(pixels, stride * f->height * 2);
    return 1;
}
