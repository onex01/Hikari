#include "native_codec.h"
#include "ui_font.h"
#include "native_software.h"
#include "log.h"
#include "diagnostics.h"
#include "power_state.h"
#include <pspkernel.h>
#include <pspmpeg.h>
#include <pspaudio.h>
#include <pspaudiocodec.h>
#include <psputility_avmodules.h>
#include <pspgu.h>
#include <pspdisplay.h>
#include <kubridge.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

/* Raw AVC ABI, exported by the PSP firmware MPEG library. */
typedef struct {
    void *sps; int sps_size;
    void *pps; int pps_size;
    int prefix; void *data; int size, mode;
} Nal;
typedef struct { int unknown[2], width, height, reserved[6]; } Info;
typedef struct { void *plane[8]; int reserved[3]; } Yuv;
typedef struct { int reserved[4]; Info *info; int padding[6]; Yuv *yuv; int tail[12]; } Detail;
typedef struct { int height, width, mode[2]; void *plane[8]; } Csc;
extern int sceMpegGetAvcNalAu(SceMpeg *, Nal *, SceMpegAu *);
extern int sceMpegAvcDecodeDetail2(SceMpeg *, Detail **);
extern int sceMpegBaseCscAvc(void *, void *, int, Csc *);
extern unsigned sctrlHENFindFunction(const char *, const char *, unsigned);

enum { DDR_SIZE = 2 * 1024 * 1024, ALIGNMENT = 4 * 1024 * 1024, STRIDE = 768, ROWS = 368 };
struct Decoder {
    SoftwareDecoder *software;
    SceMpeg mpeg;
    SceMpegRingbuffer ring;
    SceMpegAu *au;
    Detail *detail;
    int pictures, index;
    void *workspace, *surface, *ddr;
    SceUID block;
    int initialized, created, width, height, stride, primed, channel, rate, codec, frames;
    unsigned swap_vcount, draw_offset;
    int display_ready;
    unsigned long audio[80] __attribute__((aligned(64)));
    unsigned char input[8192] __attribute__((aligned(64)));
    short pcm[2304] __attribute__((aligned(64)));
    short output[2][3328] __attribute__((aligned(64)));
    short audio_tail[128];
    unsigned output_index, output_samples, sample_credit, tail_samples;
    AudioDiagnostics audio_stats;
    uint64_t audio_submit_at;
    void *audio_memory;
};

static int modules(void)
{
    static int loaded;
    if (loaded) return 0;
    int rc = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    if (rc < 0 && (unsigned)rc != 0x80110f02 && (unsigned)rc != 0x80111102) return rc;
    rc = kuKernelLoadModule("flash0:/kd/mpeg_vsh.prx", 0, NULL);
    if (rc >= 0) {
        int result = 0;
        rc = sceKernelStartModule(rc, 0, NULL, &result, NULL);
        if (rc >= 0) rc = result;
    }
    if (rc < 0 && (unsigned)rc != 0x80020139 && (unsigned)rc != 0x80020133) return rc;
    loaded = 1;
    return 0;
}

Decoder *decoder_create(void)
{
    Decoder *d = memalign(64, sizeof(*d));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));
    d->channel = -1;
    d->block = -1;
    d->swap_vcount = (unsigned)-1;
    int rc = modules();
    hikari_log("Media firmware: %08X", rc);
    if (rc < 0) goto fail;
    return d;
fail:
    hikari_log("Media allocation failed: block=%08X", d->block);
    decoder_destroy(d);
    return NULL;
}

void decoder_destroy(Decoder *d)
{
    if (!d) return;
    diagnostics_trace(TRACE_VIDEO, 0x201, 0);
    if (d->frames || d->software) {
        /* GE was already synchronized by decoder_present; only the swap is
           pending, and its source is VRAM, not any of the decoder allocations. */
        if (!power_state_video_interrupted() && d->swap_vcount == sceDisplayGetVcount()) {
            diagnostics_trace(TRACE_VIDEO, 0x202, 0);
            sceDisplayWaitVblankStart();
            diagnostics_trace(TRACE_VIDEO, 0x203, 0);
        }
        diagnostics_trace(TRACE_VIDEO, 0x204, 0);
        guSwapBuffersBehaviour(PSP_DISPLAY_SETBUF_IMMEDIATE);
        diagnostics_trace(TRACE_VIDEO, 0x205, 0);
    }
    if (d->channel >= 0) {
        diagnostics_trace(TRACE_VIDEO, 0x206, d->channel);
        int rc = sceAudioChRelease(d->channel);
        diagnostics_trace(TRACE_VIDEO, 0x207, rc);
    }
    diagnostics_trace(TRACE_VIDEO, 0x208, 0);
    software_close(d->software);
    diagnostics_trace(TRACE_VIDEO, 0x209, 0);
    if (d->created) {
        diagnostics_trace(TRACE_VIDEO, 0x20a, 0);
        sceMpegDelete(&d->mpeg);
        diagnostics_trace(TRACE_VIDEO, 0x20b, 0);
    }
    if (d->initialized) {
        diagnostics_trace(TRACE_VIDEO, 0x20c, 0);
        sceMpegFinish();
        diagnostics_trace(TRACE_VIDEO, 0x20d, 0);
    }
    if (d->block >= 0) {
        diagnostics_trace(TRACE_VIDEO, 0x20e, d->block);
        int rc = sceKernelFreePartitionMemory(d->block);
        diagnostics_trace(TRACE_VIDEO, 0x20f, rc);
    }
    diagnostics_trace(TRACE_VIDEO, 0x210, 0);
    free(d->audio_memory);
    free(d->surface);
    free(d->workspace);
    free(d->au);
    free(d);
    diagnostics_trace(TRACE_VIDEO, 0x211, 0);
}

static int open_video(Decoder *d, AvcFrame *f)
{
    int wide = f->width > 480 || f->height > 272;
    d->width = f->width;
    d->height = f->height;
    d->stride = d->width <= 512 ? 512 : STRIDE;
    if (!avc_frame_hardware_supported(f)) {
        d->software = software_open(f);
        d->surface = memalign(64, d->stride * d->height * 2);
        return d->software && d->surface ? 0 : -1;
    }
    /* PSP allocation type 3 requests a low block with explicit alignment. */
    d->block = sceKernelAllocPartitionMemory(2, "Hikari ME", 3, DDR_SIZE, (void *)ALIGNMENT);
    if (d->block < 0) return -1;
    d->ddr = sceKernelGetBlockHeadAddr(d->block);
    d->surface = memalign(64, d->stride * ROWS * 4);
    d->au = memalign(64, 64);
    if (!d->surface || !d->au || !d->ddr || (uintptr_t)d->ddr >= 0x0a000000) return -1;
    hikari_log("Media buffers: DDR=%p/%u surface=%u codec=%u heap=%u free=%u", d->ddr, DDR_SIZE,
               d->stride * ROWS * 4, (unsigned)sizeof(*d), (unsigned)diagnostics_heap(0).used,
               (unsigned)sceKernelTotalFreeMemSize());

    unsigned address = sctrlHENFindFunction("sceMeCodecWrapper", "sceMeCore_driver", 0x5DFF5C50);
    if ((address & 0xf8000003) != 0x88000000) return -1;
    KernelCallArg args = { .arg1 = wide ? 1 : 3 };
    int rc = kuKernelCall((void *)address, &args);
    hikari_log("ME boot %d: %08X/%08X", (int)args.arg1, rc, (unsigned)args.ret1);
    if (rc < 0 || (int)args.ret1 < 0) return -1;
    if (sceMpegInit() < 0) return -1;
    d->initialized = 1;
    int mode = wide ? 5 : 4;
    int bytes = sceMpegQueryMemSize(mode);
    if (bytes <= 0 || bytes > 256 * 1024) return -1;
    d->workspace = memalign(64, bytes);
    if (!d->workspace) return -1;
    rc = sceMpegCreate(&d->mpeg, d->workspace, bytes, &d->ring, 512, mode, (int)d->ddr);
    hikari_log("MPEG create %dx%d profile=%u mode=%d workspace=%d rc=%08X", f->width, f->height,
               f->profile, mode, bytes, rc);
    if (rc < 0) return -1;
    d->created = 1;
    memset(d->au, 0xff, 64);
    sceKernelDcacheWritebackInvalidateRange(d->au, 64);
    rc = sceMpegInitAu(&d->mpeg, (char *)d->ddr + 0x10000, d->au);
    sceKernelDcacheWritebackInvalidateRange(d->au, 64);
    d->width = f->width;
    d->height = f->height;
    return rc;
}

static int pictures(Decoder *d, int count);

int decoder_video(Decoder *d, AvcFrame *f)
{
    if (!d->software && !d->created && (!f->key || open_video(d, f) < 0)) return -1;
    if (d->width != (int)f->width || d->height != (int)f->height) return -1;
    if (d->software) return software_decode(d->software, f);
    Nal nal = { f->sps, f->sps_size, f->pps, f->pps_size, 4, f->packet, f->size, d->primed ? 0 : 3 };
    if (!d->primed) {
        hikari_log("First AVC: bytes=%u sps=%u pps=%u", (unsigned)f->size, f->sps_size, f->pps_size);
        hikari_log_sync();
    }
    sceKernelDcacheWritebackRange(f, sizeof(*f));
    sceKernelDcacheWritebackRange(f->packet, f->size);
    sceKernelDcacheWritebackRange(&nal, sizeof(nal));
    SceInt32 count = 0;
    int rc = sceMpegGetAvcNalAu(&d->mpeg, &nal, d->au);
    if (rc >= 0) {
        d->primed = 1;
        sceKernelDcacheWritebackRange(d->au, 64);
        rc = sceMpegAvcDecode(&d->mpeg, d->au, 512, NULL, &count);
    }
    if (rc < 0 || count > 16 || count < 0) {
        hikari_log("AVC error: %08X pictures=%d", rc, (int)count);
        return -1;
    }
    return pictures(d, count);
}

static int pictures(Decoder *d, int count)
{
    Detail *detail = NULL;
    int rc = sceMpegAvcDecodeDetail2(&d->mpeg, &detail);
    if (rc < 0 || !detail) return -1;
    if (!count) return 0;
    sceKernelDcacheWritebackInvalidateRange(detail, sizeof(*detail));
    if (!detail->info || !detail->yuv) return -1;
    sceKernelDcacheWritebackInvalidateRange(detail->info, count * sizeof(Info));
    sceKernelDcacheWritebackInvalidateRange(detail->yuv, count * sizeof(Yuv));
    d->detail = detail;
    d->pictures = count;
    d->index = 0;
    return count;
}

int decoder_drain(Decoder *d)
{
    if (d->software) return software_decode(d->software, NULL);
    if (!d->primed) return 0;
    SceInt32 count = 0;
    int rc = sceMpegAvcDecodeStop(&d->mpeg, 512, NULL, &count);
    return rc < 0 || count < 0 || count > 16 ? -1 : pictures(d, count);
}

void decoder_drop_picture(Decoder *d)
{
    if (!d->software && d->index < d->pictures) ++d->index;
}

int decoder_is_software(const Decoder *d)
{
    return d->software != NULL;
}

int decoder_picture(Decoder *d)
{
    if (d->software) return software_picture(d->software, d->surface, d->stride);
    if (d->index >= d->pictures) return -1;
    int index = d->index++;
    Detail *detail = d->detail;
    int width = detail->info[index].width, height = detail->info[index].height;
    if (width <= 0 || height <= 0 || width > 640 || height > ROWS) return -1;
    Csc csc = { .width = (width + 15) / 16, .height = (height + 15) / 16 };
    for (int i = 0; i < 8; ++i) {
        csc.plane[i] = detail->yuv[index].plane[i];
        if (!csc.plane[i]) return -1;
    }
    unsigned size = d->stride * csc.height * 16 * 4;
    sceKernelDcacheInvalidateRange(d->surface, size);
    sceKernelDcacheWritebackRange(&csc, sizeof(csc));
    int rc = sceMpegBaseCscAvc(d->surface, NULL, d->stride, &csc);
    if (rc < 0) return -1;
    if (!d->frames++) hikari_log("First picture: %dx%d", width, height);
    return 1;
}

void decoder_present(Decoder *d, unsigned sar_num, unsigned sar_den, int wide,
                     const char *status, unsigned progress, unsigned buffer_start, unsigned buffered)
{
    static unsigned list[768] __attribute__((aligned(16)));
    typedef struct { short u, v, x, y, z; } Sprite;
    typedef struct { unsigned color; short x, y, z, pad; } Rectangle;
    uint64_t ratio_w = wide ? 16 : (uint64_t)d->width * sar_num;
    uint64_t ratio_h = wide ? 9 : (uint64_t)d->height * sar_den;
    int w = 480, h = 272;
    if (w * ratio_h > h * ratio_w) w = h * ratio_w / ratio_h;
    else h = w * ratio_h / ratio_w;
    int x = (480 - w) / 2, y = (272 - h) / 2;
    if (d->swap_vcount == sceDisplayGetVcount()) sceDisplayWaitVblankStart();
    sceGuStart(GU_DIRECT, list);
    if (!d->display_ready) {
        void *front = NULL;
        int stride, format;
        sceDisplayGetFrameBuf(&front, &stride, &format, PSP_DISPLAY_SETBUF_IMMEDIATE);
        d->draw_offset = ((uintptr_t)front & 0x1fffff) ? 0 : 512 * 272 * 4;
        sceGuDrawBuffer(GU_PSM_8888, (void *)(uintptr_t)d->draw_offset, 512);
        sceGuDispBuffer(480, 272, (void *)(uintptr_t)(d->draw_offset ^ (512 * 272 * 4)), 512);
        d->display_ready = 1;
    }
    sceGuClearColor(0xff000000);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(d->software ? GU_PSM_5650 : GU_PSM_8888, 0, 0, 0);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexFlush();
    for (int left = 0; left < d->width; left += 512) {
        int right = d->width < left + 512 ? d->width : left + 512;
        sceGuTexImage(0, 512, 512, d->stride, (char *)d->surface + left * (d->software ? 2 : 4));
        /* Narrow sprites keep successive scanlines in the GE texture cache. */
        int strips = (right - left + 31) / 32;
        Sprite *vertices = sceGuGetMemory(sizeof(Sprite) * 2 * strips);
        for (int i = 0; i < strips; ++i) {
            int first = left + 32 * i;
            int last = first + 32 < right ? first + 32 : right;
            vertices[2 * i] = (Sprite){ first - left, 0, x + first * w / d->width, y, 0 };
            vertices[2 * i + 1] = (Sprite){ last - left, d->height, x + last * w / d->width, y + h, 0 };
        }
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2 * strips, NULL, vertices);
    }
    sceGuDisable(GU_TEXTURE_2D);
    if (status) {
        Rectangle *v = sceGuGetMemory(8 * sizeof(*v));
        v[0] = (Rectangle){0xff181312, 0, 224, 0, 0};
        v[1] = (Rectangle){0xff181312, 480, 272, 0, 0};
        v[2] = (Rectangle){0xff535050, 12, 229, 0, 0};
        v[3] = (Rectangle){0xff535050, 468, 232, 0, 0};
        v[4] = (Rectangle){0xffb8b0aa, 12 + buffer_start, 229, 0, 0};
        v[5] = (Rectangle){0xffb8b0aa, 12 + buffered, 232, 0, 0};
        v[6] = (Rectangle){0xffeaab53, 12, 229, 0, 0};
        v[7] = (Rectangle){0xffeaab53, 12 + progress, 232, 0, 0};
        sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 8, NULL, v);
    }
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    if (status) {
        ui_font_target(d->draw_offset);
        ui_font_text(12, 234, 456, 0, 0xffeeeeee, status);
        ui_font_text(12, 251, 456, 0, 0xffeeeeee, "X/START: Pause   </>: 10s   O: Back   [ ]: HUD   △: Aspect");
    }
    d->swap_vcount = sceDisplayGetVcount();
    guSwapBuffersBehaviour(PSP_DISPLAY_SETBUF_NEXTFRAME);
    d->draw_offset = (uintptr_t)sceGuSwapBuffers();
}

int decoder_audio(Decoder *d, const unsigned char *data, size_t size, int rate, int mp3)
{
    int codec = mp3 ? PSP_CODEC_MP3 : PSP_CODEC_AAC, samples = mp3 ? 1152 : 1024;
    unsigned long *a = d->audio;
    if (!d->codec) {
        sceKernelDcacheWritebackInvalidateRange(a, sizeof(d->audio));
        int rc = sceAudiocodecCheckNeedMem(a, codec);
        sceKernelDcacheWritebackInvalidateRange(a, sizeof(d->audio));
        hikari_log("Audio memory: rc=%08X size=%u", rc, (unsigned)a[4]);
        if (rc < 0 || !a[4] || a[4] > 256 * 1024) return -1;
        d->audio_memory = memalign(64, a[4]);
        if (!d->audio_memory) return -1;
        a[3] = (unsigned long)d->audio_memory;
        a[10] = mp3 ? 0 : rate;
        sceKernelDcacheWritebackInvalidateRange(a, sizeof(d->audio));
        rc = sceAudiocodecInit(a, codec);
        sceKernelDcacheWritebackInvalidateRange(a, sizeof(d->audio));
        hikari_log("Audio init: rc=%08X", rc);
        if (rc < 0) return -1;
        if (rate != 44100 && rate != 48000 && rate != 32000) return -1;
        d->channel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, samples, PSP_AUDIO_FORMAT_STEREO);
        if (d->channel < 0) { hikari_log("Audio reserve: %08X", d->channel); return -1; }
        d->output_samples = samples;
        d->codec = codec;
        d->rate = rate;
        hikari_log("Audio: codec=%04X rate=%d workspace=%u channel=%d", codec, rate, (unsigned)a[4], d->channel);
    }
    if (size > sizeof(d->input) || rate != d->rate || codec != d->codec) return -1;
    memcpy(d->input, data, size);
    a[6] = (unsigned long)d->input;
    a[7] = size;
    a[8] = (unsigned long)d->pcm;
    a[9] = samples * 4;
    if (mp3) a[10] = size;
    sceKernelDcacheWritebackRange(d->input, size);
    sceKernelDcacheWritebackInvalidateRange(d->pcm, sizeof(d->pcm));
    sceKernelDcacheWritebackInvalidateRange(a, sizeof(d->audio));
    uint64_t before = sceKernelGetSystemTimeWide();
    int rc = sceAudiocodecDecode(a, codec);
    unsigned elapsed = (unsigned)(sceKernelGetSystemTimeWide() - before);
    d->audio_stats.decode_us += elapsed;
    if (elapsed > d->audio_stats.decode_max_us) d->audio_stats.decode_max_us = elapsed;
    if (rc < 0) { hikari_log("Audio error: %08X", rc); return -1; }
    short *pcm = d->output[d->output_index];
    unsigned count = d->tail_samples;
    memcpy(pcm, d->audio_tail, count * 4);
    if (rate != 44100) {
        for (int i = 0; i < samples; ++i) {
            d->sample_credit += 44100;
            while (d->sample_credit >= (unsigned)rate) {
                pcm[2 * count] = d->pcm[2 * i];
                pcm[2 * count + 1] = d->pcm[2 * i + 1];
                ++count;
                d->sample_credit -= rate;
            }
        }
    } else {
        memcpy(pcm, d->pcm, samples * 4);
        count = samples;
    }
    /* The hardware accepts stereo output in multiples of 64 samples. */
    unsigned output_samples = count & ~63u;
    d->tail_samples = count - output_samples;
    memcpy(d->audio_tail, pcm + 2 * output_samples, d->tail_samples * 4);
    if (output_samples != d->output_samples) {
        rc = sceAudioSetChannelDataLen(d->channel, output_samples);
        if (rc < 0) { hikari_log("Audio output size: %08X", rc); return -1; }
        d->output_samples = output_samples;
    }
    sceKernelDcacheWritebackRange(pcm, output_samples * 4);
    /* One observation per submitted block. Never poll this value to pace audio. */
    int remaining = sceAudioGetChannelRestLen(d->channel);
    AudioDiagnostics *stats = &d->audio_stats;
    if (remaining < 0) ++stats->rest_errors;
    else {
        if (!stats->rest_observations || (unsigned)remaining < stats->rest_min) stats->rest_min = remaining;
        if ((unsigned)remaining > stats->rest_max) stats->rest_max = remaining;
        ++stats->rest_observations;
        if (!remaining && d->audio_submit_at) ++stats->empty_observations;
    }
    before = sceKernelGetSystemTimeWide();
    if (d->audio_submit_at) {
        unsigned gap = (unsigned)(before - d->audio_submit_at);
        if (gap > stats->submit_gap_max_us) stats->submit_gap_max_us = gap;
        if (gap > 50000) ++stats->gaps_over_50ms;
    }
    d->audio_submit_at = before;
    /* Let the firmware wait for a free output slot; polling the rest length can stall. */
    rc = sceAudioOutputBlocking(d->channel, 0x8000, pcm);
    elapsed = (unsigned)(sceKernelGetSystemTimeWide() - before);
    stats->output_us += elapsed;
    if (elapsed > stats->output_max_us) stats->output_max_us = elapsed;
    ++stats->calls;
    if (rc < 0) { hikari_log("Audio output: %08X", rc); return -1; }
    d->output_index ^= 1;
    return 0;
}

void decoder_audio_diagnostics(Decoder *d, AudioDiagnostics *stats)
{
    *stats = d->audio_stats;
    memset(&d->audio_stats, 0, sizeof(d->audio_stats));
}
