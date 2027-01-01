#include "native_player.h"
#include "native_hls.h"
#include "native_ts.h"
#include "native_codec.h"
#include "diagnostics.h"
#include "log.h"
#include "power_state.h"
#include "ui_font.h"
#include <libavformat/avformat.h>
#include <libavutil/log.h>
#include <pspctrl.h>
#include <pspkernel.h>
#include <psppower.h>
#include <pspdisplay.h>
#include <stdatomic.h>
#include <malloc.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MP4_RANGE_BYTES = 256 * 1024, MIN_BUFFER = MP4_RANGE_BYTES, MAX_BUFFER = 1024 * 1024,
       BUFFER_RESERVE = 5 * 1024 * 1024, AUDIO_QUEUE = 64 * 1024, EXIT = -1, SEEK = -2 };
typedef struct {
    MediaConnection *net;
    NativeHlsPlaylist playlist;
    NativeTsDemux ts;
    Decoder *codec;
    AvcFrame frame;
    PlaybackResult *result;
    PlaybackStarted on_started;
    void *started_context;
    unsigned char *video, *audio, *queue, *buffer;
    unsigned buffer_size;
    size_t queued;
    int audio_type, command;
    unsigned target, start, buttons, position;
    uint64_t first_pts, first_audio_pts, clock, audio_time, last_pts;
    uint64_t pts[32];
    unsigned pending;
    uint64_t bytes_received;
    uint64_t decode_us, audio_us, convert_us, display_us;
    uint64_t audio_diag_at;
    unsigned late_max_us, late_over_20ms;
    atomic_uint read, written;
    atomic_int stop, done;
    SceUID worker;
    atomic_uint peak;
    unsigned dropped;
    uint64_t started;
    int prefix, submitted;
    int needs_hub;
    char hub_path[64], hub_viewer[33];
    int wide, picture_ready;
    unsigned sar_num, sar_den;
    uint64_t hud_until;
    atomic_int growing;
    const HomeHub *hub;
    atomic_uint duration, prepared, buffered;
} Player;

static uint64_t now(void)
{
    return sceKernelGetSystemTimeWide();
}

static void present(Player *p, int paused)
{
    char status[96];
    unsigned duration = atomic_load(&p->duration), position = p->position / 1000, end = duration / 1000;
    int visible = paused || now() < p->hud_until;
    if (visible) {
        if (duration)
            snprintf(status, sizeof(status), "%02u:%02u / %02u:%02u    %s    %s", position / 60, position % 60,
                     end / 60, end % 60, paused ? "PAUSE" : "PLAY", p->wide ? "16:9" : "AUTO");
        else snprintf(status, sizeof(status), "%02u:%02u / --:--    %s    %s", position / 60, position % 60,
                      paused ? "PAUSE" : "PLAY", p->wide ? "16:9" : "AUTO");
    }
    unsigned scale = duration ? duration : atomic_load(&p->prepared);
    unsigned progress = scale ? (uint64_t)p->position * 456 / scale : 0;
    unsigned buffered = scale ? (uint64_t)atomic_load(&p->buffered) * 456 / scale : 0;
    if (buffered < progress) buffered = progress;
    decoder_present(p->codec, p->sar_num ? p->sar_num : 1, p->sar_den ? p->sar_den : 1,
                    p->wide, visible ? status : NULL, progress > 456 ? 456 : progress,
                    progress > 456 ? 456 : progress,
                    buffered > 456 ? 456 : buffered);
}

static int controls(Player *p)
{
    if (power_state_video_interrupted()) return p->command = EXIT;
    SceCtrlData pad;
    if (sceCtrlPeekBufferPositive(&pad, 1) <= 0) return 0;
    unsigned pressed = pad.Buttons & ~p->buttons;
    p->buttons = pad.Buttons;
    if (pressed & PSP_CTRL_CIRCLE) return p->command = EXIT;
    if (pressed & PSP_CTRL_SQUARE) p->hud_until = p->hud_until > now() ? 0 : now() + 5000000;
    if (pressed & PSP_CTRL_TRIANGLE) {
        p->wide = !p->wide;
        p->hud_until = now() + 5000000;
    }
    unsigned duration = atomic_load(&p->prepared);
    if (duration && (pressed & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT))) {
        unsigned ms = p->position;
        if (pressed & PSP_CTRL_LEFT) ms = ms > 10000 ? ms - 10000 : 0;
        else ms += 10000;
        p->target = ms < duration ? ms : duration - 1;
        p->hud_until = now() + 5000000;
        return p->command = SEEK;
    }
    if (pressed & (PSP_CTRL_CROSS | PSP_CTRL_START)) {
        uint64_t pause = now();
        if (p->picture_ready) present(p, 1);
        do {
            sceKernelDelayThread(16000);
            if (power_state_video_interrupted()) return p->command = EXIT;
            if (sceCtrlPeekBufferPositive(&pad, 1) <= 0) continue;
            pressed = pad.Buttons & ~p->buttons;
            p->buttons = pad.Buttons;
            if (pressed & PSP_CTRL_CIRCLE) return p->command = EXIT;
        } while (!(pressed & (PSP_CTRL_CROSS | PSP_CTRL_START)));
        if (p->clock) p->clock += now() - pause;
        p->hud_until = now() + 5000000;
    }
    return 0;
}

static int network_controls(void *context)
{
    return controls(context);
}

static int stream_interrupted(void *context)
{
    Player *p = context;
    return atomic_load(&p->stop) || power_state_video_interrupted();
}

static int enqueue(void *context, const unsigned char *bytes, size_t size)
{
    Player *p = context;
    while (size) {
        if (stream_interrupted(p)) return -1;
        unsigned written = atomic_load(&p->written), used = written - atomic_load(&p->read);
        if (used == p->buffer_size) { sceKernelDelayThread(2000); continue; }
        size_t index = written % p->buffer_size, n = p->buffer_size - index;
        if (n > p->buffer_size - used) n = p->buffer_size - used;
        if (n > size) n = size;
        memcpy(p->buffer + index, bytes, n);
        if (used + n > atomic_load(&p->peak)) atomic_store(&p->peak, used + n);
        atomic_store(&p->written, written + n);
        bytes += n;
        size -= n;
    }
    return 0;
}

static int open_playlist(Player *p, const char *url, char *buffer, unsigned minimum);

static int download(SceSize size, void *argument)
{
    (void)size;
    Player *p = *(Player **)argument;
    char url[VIDEO_URL_SIZE];
    unsigned ms, position = p->start;
    char *playlist_buffer = p->playlist.growing ? malloc(PLAYLIST_LIMIT + 1) : NULL;
    int rc = 0;
    while (!stream_interrupted(p)) {
        rc = native_hls_next(&p->playlist, url, &ms);
        if (!rc && p->playlist.growing) {
            char base[VIDEO_URL_SIZE];
            strcpy(base, p->playlist.base);
            if (!playlist_buffer || open_playlist(p, base, playlist_buffer, position) ||
                p->playlist.duration < position ||
                (position < p->playlist.duration && native_hls_seek(&p->playlist, position) != position)) { rc = -1; break; }
            if (position == p->playlist.duration) break;
            continue;
        }
        if (rc <= 0) break;
        HttpResponse response = {0};
        unsigned start = atomic_load(&p->written);
        char original[VIDEO_URL_SIZE];
        strcpy(original, url);
        for (int retry = 0; retry < 3; ++retry) {
            unsigned received = atomic_load(&p->written) - start;
            const size_t segment_limit = 32 * 1024 * 1024;
            if (received >= segment_limit) { rc = -1; break; }
            HttpRange range = {received, ULLONG_MAX};
            strcpy(url, original);
            rc = https_media_get(p->net, url, enqueue, p, segment_limit - received,
                                 received ? &range : NULL, &response);
            p->bytes_received += atomic_load(&p->written) - start - received;
            if (!rc && response.length) break;
            if (stream_interrupted(p)) break;
            hikari_log("Segment retry %d offset=%u", retry + 1, received);
            rc = -1;
        }
        if (rc || !response.length) { rc = -1; break; }
        position += ms;
        atomic_store(&p->buffered, position);
    }
    free(playlist_buffer);
    atomic_store(&p->done, atomic_load(&p->stop) || rc < 0 ? -1 : 1);
    return 0;
}

static int collect(void *context, const unsigned char *data, size_t size)
{
    char **cursor = context;
    memcpy(*cursor, data, size);
    *cursor += size;
    return 0;
}

static int open_playlist(Player *p, const char *url, char *buffer, unsigned minimum)
{
    char path[VIDEO_URL_SIZE], variant[VIDEO_URL_SIZE];
    strcpy(path, url);
    uint64_t deadline = now() + 600000000ULL;
    for (int variants = 0; variants < 3;) {
        char *cursor = buffer;
        HttpResponse response;
        if (https_media_get(p->net, path, collect, &cursor, PLAYLIST_LIMIT, NULL, &response)) {
            if (!p->hub || response.status != 503 || now() >= deadline || stream_interrupted(p)) return -1;
            sceKernelDelayThread(500000);
            continue;
        }
        if (memchr(buffer, 0, response.length)) return -1;
        *cursor = 0;
        NativeHlsPlaylist next;
        int rc = p->hub ? native_hls_parse_hub(&next, path, buffer, variant) : native_hls_parse(&next, path, buffer, variant);
        if (rc <= 0) {
            if (!p->hub && rc == HLS_UNSUPPORTED) p->needs_hub = 1;
            if (rc) return -1;
            if (next.growing && next.duration <= minimum) {
                if (now() >= deadline || stream_interrupted(p)) return -1;
                sceKernelDelayThread(500000);
                continue;
            }
            size_t length = next.end - buffer;
            char *body = malloc(length + 1);
            if (!body) return -1;
            memcpy(body, buffer, length + 1);
            if (p->playlist.body) free(p->playlist.body - 8);
            next.end = body + length;
            next.body = next.cursor = body + 8;
            p->playlist = next;
            atomic_store(&p->growing, next.growing);
            atomic_store(&p->prepared, next.duration);
            unsigned total = next.total_duration;
            if (!total && p->hub) total = p->hub->duration_ms;
            atomic_store(&p->duration, total);
            return 0;
        }
        ++variants;
        strcpy(path, variant);
    }
    return -1;
}

static int play_audio(Player *p, uint64_t until)
{
    if (!p->audio_time && p->first_audio_pts != UINT64_MAX && p->first_pts != UINT64_MAX &&
        p->first_audio_pts > p->first_pts && p->first_audio_pts - p->first_pts < 90000)
        p->audio_time = (p->first_audio_pts - p->first_pts) * 100 / 9;
    size_t used = 0;
    while (used < p->queued && p->audio_time <= until) {
        if (power_state_video_interrupted()) return p->command = EXIT;
        const unsigned char *a = p->queue + used;
        size_t left = p->queued - used, size, skip = 0;
        int mp3 = p->audio_type != 15, rate;
        if (left < 7) break;
        if (a[0] != 0xff || (a[1] & 0xe0) != 0xe0) return -1;
        if (mp3) {
            static const int bitrate[] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
            static const int rates[] = {44100,48000,32000,0};
            rate = rates[(a[2] >> 2) & 3];
            if ((a[1] & 0xfe) != 0xfa || !rate) {
                p->needs_hub = 1;
                return -1;
            }
            size = 144000 * bitrate[a[2] >> 4] / rate + ((a[2] >> 1) & 1);
        } else {
            static const int rates[] = {96000,88200,64000,48000,44100,32000,24000,22050,16000,12000,11025,8000,7350,0,0,0};
            rate = rates[(a[2] >> 2) & 15];
            unsigned channels = ((a[2] & 1) << 2) | (a[3] >> 6);
            if ((rate != 44100 && rate != 48000 && rate != 32000) || channels != 2 ||
                (a[2] >> 6) != 1 || (a[1] & 6) || (a[6] & 3)) {
                p->needs_hub = 1;
                return -1;
            }
            size = ((a[3] & 3) << 11) | (a[4] << 3) | (a[5] >> 5);
            skip = a[1] & 1 ? 7 : 9;
        }
        if (size <= skip) return -1;
        if (size > left) break;
        if (controls(p)) return -1;
        uint64_t before = now();
        int rc = decoder_audio(p->codec, a + skip, size - skip, rate, mp3);
        p->audio_us += now() - before;
        if (rc) return -1;
        p->result->audio_frames++;
        p->audio_time += (mp3 ? 1152 : 1024) * 1000000ull / rate;
        used += size;
    }
    p->queued -= used;
    if (used && p->queued) memmove(p->queue, p->queue + used, p->queued);
    return 0;
}

static int show(Player *p, int count)
{
    if (count < 0 || (unsigned)count > p->pending) return -1;
    while (count--) {
        uint64_t time = p->pts[0];
        memmove(p->pts, p->pts + 1, --p->pending * sizeof(*p->pts));
        if (controls(p)) return -1;
        if (!p->clock) p->clock = now() - time;
        if (play_audio(p, time)) return -1;
        while (now() < p->clock + time) {
            if (controls(p)) return -1;
            sceKernelDelayThread(2000);
        }
        if (decoder_is_software(p->codec) && now() > p->clock + time + 120000 && p->result->frames) {
            decoder_drop_picture(p->codec);
            ++p->dropped;
            if (now() > p->clock + time + 200000) p->clock = now() - time;
            continue;
        }
        uint64_t before = now();
        unsigned late = before > p->clock + time ? (unsigned)(before - p->clock - time) : 0;
        if (late > p->late_max_us) p->late_max_us = late;
        if (late > 20000) ++p->late_over_20ms;
        if (decoder_picture(p->codec) < 0) {
            if (!p->result->frames) p->needs_hub = 1;
            return -1;
        }
        uint64_t converted = now();
        p->convert_us += converted - before;
        p->position = p->start + time / 1000;
        if (!p->result->frames) p->hud_until = now() + 5000000;
        p->picture_ready = 1;
        present(p, 0);
        p->display_us += now() - converted;
        p->result->position = p->position / 1000;
        ++p->result->frames;
        if (p->result->frames == 1 && p->on_started) {
            uint64_t checkpoint = now();
            p->on_started(p->started_context);
            p->clock += now() - checkpoint; /* Do not count local storage as a late frame. */
        }
        if (p->result->frames == 1 || !(p->result->frames % 120)) {
            HeapStats heap = diagnostics_heap(0);
            hikari_log("Video frames=%u audio=%u time=%u ms elapsed=%u ms heap=%u peak=%u ring=%u",
                       p->result->frames, p->result->audio_frames, p->position, (unsigned)((now() - p->started) / 1000),
                       (unsigned)heap.used, (unsigned)heap.peak, atomic_load(&p->peak));
        }
        uint64_t measured_at = now();
        if (measured_at >= p->audio_diag_at && !power_state_video_interrupted()) {
            AudioDiagnostics stats;
            decoder_audio_diagnostics(p->codec, &stats);
            if (stats.calls) {
                hikari_log("Audio timing: blocks=%u decode_us=%llu max=%u output_us=%llu max=%u gap_max=%u gap50=%u",
                           stats.calls, (unsigned long long)stats.decode_us, stats.decode_max_us,
                           (unsigned long long)stats.output_us, stats.output_max_us,
                           stats.submit_gap_max_us, stats.gaps_over_50ms);
                hikari_log("Audio queue: rest=%u..%u observations=%u empty=%u errors=%u compressed=%u ring=%u late_max_us=%u late20=%u",
                           stats.rest_min, stats.rest_max, stats.rest_observations, stats.empty_observations,
                           stats.rest_errors, (unsigned)p->queued, atomic_load(&p->written) - atomic_load(&p->read),
                           p->late_max_us, p->late_over_20ms);
            }
            p->audio_diag_at = measured_at + 5000000;
            p->late_max_us = p->late_over_20ms = 0;
        }
    }
    return 0;
}

static int sample(void *context, int type, const unsigned char *data, size_t size, uint64_t pts)
{
    Player *p = context;
    if (controls(p)) return -1;
    if (type != 0x1b) {
        if (size > AUDIO_QUEUE - p->queued) return -1;
        if (p->first_audio_pts == UINT64_MAX) p->first_audio_pts = pts;
        p->audio_type = type;
        memcpy(p->queue + p->queued, data, size);
        p->queued += size;
        return 0;
    }
    if (avc_sample(&p->frame, data, size, p->prefix)) {
        hikari_log("AVC rejected: bytes=%u profile=%u width=%u height=%u SPS=%u", (unsigned)size,
                   p->frame.profile, p->frame.width, p->frame.height, p->frame.sps_size);
        if (p->frame.sps_size) p->needs_hub = 1;
        return -1;
    }
    if (p->frame.sps_size && !avc_frame_hardware_supported(&p->frame)) {
        hikari_log("Video needs hub: AVC profile=%u level=%u size=%ux%u references=%u",
                   p->frame.profile, p->frame.level, p->frame.width, p->frame.height, p->frame.references);
        p->needs_hub = 1;
        return -1;
    }
    if (!p->prefix) {
        p->sar_num = p->frame.sar_num;
        p->sar_den = p->frame.sar_den;
    }
    if (!p->frame.size) return 0;
    if (!p->submitted && !p->frame.key) return 0;
    if (p->first_pts == UINT64_MAX && pts != UINT64_MAX) p->first_pts = pts;
    uint64_t time = pts == UINT64_MAX || pts < p->first_pts ? p->last_pts + 40000 : (pts - p->first_pts) * 100 / 9;
    if (time > p->last_pts + 2000000 || p->pending >= 32) return -1;
    if (p->submitted && decoder_is_software(p->codec) && !(p->frame.packet[4] & 0x60)) {
        ++p->dropped;
        return 0;
    }
    p->last_pts = time;
    unsigned index = p->pending++;
    while (index && p->pts[index - 1] > time) {
        p->pts[index] = p->pts[index - 1];
        --index;
    }
    p->pts[index] = time;
    uint64_t before = now();
    int pictures = decoder_video(p->codec, &p->frame);
    ++p->submitted;
    p->decode_us += now() - before;
    if (pictures < 0 && p->submitted <= 12) p->needs_hub = 1;
    return show(p, pictures);
}

static int run_hls(Player *p)
{
    https_media_set_interrupt(p->net, stream_interrupted, p);
    p->start = p->position = native_hls_seek(&p->playlist, p->target);
    atomic_store(&p->buffered, p->start);
    native_ts_init(&p->ts, p->video, p->audio, sample, p);
    atomic_store(&p->read, 0);
    atomic_store(&p->written, 0);
    atomic_store(&p->stop, 0);
    atomic_store(&p->done, 0);
    p->worker = sceKernelCreateThread("Hikari stream", download, 0x28, 48 * 1024, PSP_THREAD_ATTR_USER, NULL);
    if (p->worker < 0) return -1;
    if (sceKernelStartThread(p->worker, sizeof(p), &p) < 0) {
        sceKernelDeleteThread(p->worker);
        return -1;
    }
    int rc = -1;
    for (;;) {
        if (controls(p)) break;
        unsigned read = atomic_load(&p->read), written = atomic_load(&p->written), available = written - read;
        if (!available) {
            int done = atomic_load(&p->done);
            /* The producer may publish the last bytes between the first
               written load and done. Drain them before finishing the TS. */
            available = native_hls_tail(read, written, &p->written, done);
            if (done && !available) {
                if (done > 0 && !native_ts_finish(&p->ts)) rc = 0;
                break;
            }
            if (!available) {
                sceKernelDelayThread(2000);
                continue;
            }
        }
        unsigned index = read % p->buffer_size, n = p->buffer_size - index;
        if (n > available) n = available;
        if (n > 4096) n = 4096;
        int status = native_ts_consume(&p->ts, p->buffer + index, n);
        if (status) {
            if (status == TS_UNSUPPORTED) p->needs_hub = 1;
            hikari_log("TS stopped: bytes=%u video=%d audio=%d type=%d", read, p->ts.video.pid,
                       p->ts.audio.pid, p->ts.audio.type);
            break;
        }
        atomic_store(&p->read, read + n);
    }
    atomic_store(&p->stop, 1);
    diagnostics_trace(TRACE_STREAM, 0x401, atomic_load(&p->done));
    if (!atomic_load(&p->done)) https_media_cancel(p->net);
    diagnostics_trace(TRACE_STREAM, 0x402, p->worker);
    int joined = sceKernelWaitThreadEnd(p->worker, NULL);
    diagnostics_trace(TRACE_STREAM, 0x403, joined);
    int deleted = sceKernelDeleteThread(p->worker);
    diagnostics_trace(TRACE_STREAM, 0x404, deleted);
    return rc;
}

typedef struct {
    Player *player;
    char url[VIDEO_URL_SIZE];
    uint64_t offset, total, start;
    size_t size;
} Mp4Reader;

static int read_mp4(void *context, unsigned char *data, int size)
{
    Mp4Reader *r = context;
    Player *p = r->player;
    if (controls(p)) return AVERROR_EXIT;
    if (r->total && r->offset >= r->total) return AVERROR_EOF;
    if (r->offset < r->start || r->offset >= r->start + r->size) {
        HttpRange range = {r->offset, r->offset + MP4_RANGE_BYTES - 1};
        char *cursor = (char *)p->buffer;
        HttpResponse response;
        if (https_media_get(p->net, r->url, collect, &cursor, MP4_RANGE_BYTES, &range, &response) ||
            response.total > INT64_MAX ||
            (r->total && r->total != response.total)) return AVERROR(EIO);
        r->total = response.total;
        p->bytes_received += response.length;
        r->start = r->offset;
        r->size = response.length;
        if (r->size > atomic_load(&p->peak)) atomic_store(&p->peak, r->size);
    }
    size_t offset = r->offset - r->start;
    if ((size_t)size > r->size - offset) size = r->size - offset;
    memcpy(data, p->buffer + offset, size);
    r->offset += size;
    return size;
}

static int64_t seek_mp4(void *context, int64_t offset, int whence)
{
    Mp4Reader *r = context;
    if (whence == AVSEEK_SIZE) return r->total ? (int64_t)r->total : -1;
    int64_t base = 0;
    if (whence == SEEK_CUR) base = r->offset;
    else if (whence == SEEK_END && r->total) base = r->total;
    else if (whence != SEEK_SET) return AVERROR(EINVAL);
    if (offset < -base || offset > INT64_MAX - base) return AVERROR(EINVAL);
    offset += base;
    if (r->total && (uint64_t)offset > r->total) return AVERROR(EINVAL);
    r->offset = offset;
    return offset;
}

static int mp4_config(Player *p, const AVCodecParameters *video)
{
    const unsigned char *config = video->extradata;
    size_t size = video->extradata_size;
    if (!config || size < 7 || config[0] != 1) return -1;
    p->prefix = (config[4] & 3) + 1;
    if ((config[5] & 31) != 1) return -1;
    config += 6;
    size -= 6;
    for (int i = 0; i < 2; ++i) {
        if (i) {
            if (!size || *config++ != 1) return -1;
            --size;
        }
        if (size < 2) return -1;
        unsigned n = config[0] * 256 + config[1];
        if (n > size - 2 || avc_sample(&p->frame, config, n + 2, 2)) return -1;
        config += n + 2;
        size -= n + 2;
    }
    return p->frame.sps_size && p->frame.pps_size ? 0 : -1;
}

static int queue_mp4_audio(Player *p, const AVCodecParameters *track, const AVPacket *packet)
{
    if (packet->size <= 0 || packet->size > 8184) return -1;
    if (track->codec_id == AV_CODEC_ID_MP3)
        return sample(p, 3, packet->data, packet->size, UINT64_MAX);
    const unsigned char *config = track->extradata;
    if (!config || track->extradata_size < 2 || (config[0] >> 3) != 2) return -1;
    unsigned rate = ((config[0] & 7) << 1) | (config[1] >> 7);
    unsigned channels = (config[1] >> 3) & 15;
    unsigned size = packet->size + 7;
    if ((rate != 3 && rate != 4 && rate != 5) || channels != 2 || size > AUDIO_QUEUE - p->queued) return -1;
    unsigned char header[] = {0xff, 0xf1, 0x40 | (rate << 2), 0x80 | (size >> 11),
                              (size >> 3) & 255, ((size & 7) << 5) | 31, 0xfc};
    if (sample(p, 15, header, sizeof(header), UINT64_MAX)) return -1;
    return sample(p, 15, packet->data, packet->size, UINT64_MAX);
}

static int run_mp4(Player *p, const char *url)
{
    Mp4Reader reader = { .player = p };
    strcpy(reader.url, url);
    av_log_set_level(AV_LOG_QUIET);
    AVFormatContext *format = avformat_alloc_context();
    unsigned char *buffer = av_malloc(16384);
    AVIOContext *io = buffer ? avio_alloc_context(buffer, 16384, 0, &reader, read_mp4, NULL, seek_mp4) : NULL;
    AVPacket *packet = av_packet_alloc();
    AVDictionary *options = NULL;
    int rc = -1, video = -1, audio = -1, has_audio = 0;
    if (!format || !io || !packet) goto done;
    format->pb = io;
    format->flags |= AVFMT_FLAG_CUSTOM_IO;
    format->max_streams = 16;
    format->max_index_size = 512 * 1024;
    if (av_dict_set(&options, "enable_drefs", "0", 0) < 0) goto done;
    int status = avformat_open_input(&format, NULL, av_find_input_format("mov"), &options);
    if (status < 0) { hikari_log("MP4 open: %d", status); goto done; }
    for (unsigned i = 0; i < format->nb_streams; ++i) {
        AVCodecParameters *par = format->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_AUDIO) has_audio = 1;
        if (par->codec_id == AV_CODEC_ID_H264 && video < 0) video = i;
        if ((par->codec_id == AV_CODEC_ID_AAC || par->codec_id == AV_CODEC_ID_MP3) && audio < 0) audio = i;
    }
    if (video < 0 || (has_audio && audio < 0)) {
        p->needs_hub = 1;
        goto done;
    }
    AVStream *track = format->streams[video];
    AVRational sar = av_guess_sample_aspect_ratio(format, track, NULL);
    int64_t duration = format->duration;
    if (duration == AV_NOPTS_VALUE && track->duration != AV_NOPTS_VALUE)
        duration = av_rescale_q(track->duration, track->time_base, AV_TIME_BASE_Q);
    if (duration <= 0 || duration > 86400000000LL) {
        hikari_log("MP4 duration unavailable: %lld", (long long)duration);
        goto done;
    }
    atomic_store(&p->duration, duration / 1000);
    atomic_store(&p->prepared, duration / 1000);
    if (mp4_config(p, track->codecpar) || !avc_frame_hardware_supported(&p->frame)) {
        p->needs_hub = 1;
        hikari_log("MP4 needs hub: profile=%u level=%u size=%ux%u references=%u", p->frame.profile,
                   p->frame.level, p->frame.width, p->frame.height, p->frame.references);
        goto done;
    }
    p->sar_num = sar.num > 0 && sar.den > 0 ? (unsigned)sar.num : p->frame.sar_num;
    p->sar_den = sar.num > 0 && sar.den > 0 ? (unsigned)sar.den : p->frame.sar_den;
    AVRational rate = track->avg_frame_rate;
    if (rate.den > 0 && (int64_t)rate.num > (int64_t)rate.den * 30) {
        p->needs_hub = 1;
        hikari_log("MP4 needs hub: frame rate %d/%d", rate.num, rate.den);
        goto done;
    }
    p->result->duration = duration / 1000;
    atomic_store(&p->duration, p->result->duration);
    if (p->target >= p->result->duration) p->target = 0;
    if (p->target && av_seek_frame(format, video, av_rescale_q(p->target, (AVRational){1,1000},
                                                               track->time_base), AVSEEK_FLAG_BACKWARD) < 0) goto done;
    while ((status = av_read_frame(format, packet)) >= 0) {
        int index = packet->stream_index;
        if (controls(p)) goto done;
        if (index == video) {
            int64_t pts = av_rescale_q(packet->pts == AV_NOPTS_VALUE ? packet->dts : packet->pts,
                                       track->time_base, (AVRational){1,90000});
            if (pts < 0) pts = 0;
            if (p->first_pts == UINT64_MAX) p->position = p->start = pts / 90;
            /* Show a fetched packet timestamp without estimating time from
               byte offsets in a variable-bitrate MP4. */
            atomic_store(&p->buffered, pts / 90);
            if (sample(p, 0x1b, packet->data, packet->size, pts)) goto done;
        } else if (index == audio) {
            if (queue_mp4_audio(p, format->streams[audio]->codecpar, packet)) {
                hikari_log("MP4 audio rejected: bytes=%d", packet->size);
                p->needs_hub = 1;
                goto done;
            }
        }
        av_packet_unref(packet);
    }
    if (status == AVERROR_EOF && !io->error) rc = 0;
    else hikari_log("MP4 read: %d, I/O: %d", status, io->error);
done:
    av_dict_free(&options);
    av_packet_free(&packet);
    avformat_close_input(&format);
    if (io) av_freep(&io->buffer);
    else av_free(buffer);
    avio_context_free(&io);
    return rc;
}

int native_play(const char *url, unsigned resume, const HomeHub *hub, PlaybackResult *result,
                PlaybackStarted started, void *context)
{
    if (power_state_video_interrupted()) return 0;
    Player *p = calloc(1, sizeof(*p));
    if (!p) return -1;
    p->result = result;
    p->on_started = started;
    p->started_context = context;
    p->hub = hub;
    uint64_t began = now();
    hikari_log("Media display: framebuffer VRAM=%u bytes", 2u * 512 * 272 * 4);
    p->target = resume <= 86400 ? resume * 1000 : 0;
    p->buttons = PSP_CTRL_CROSS;
    p->net = hub ? https_media_create_hub(hub->host, hub->certificate, hub->fingerprint, hub->public_tls) : https_media_create();
    p->video = malloc(VIDEO_LIMIT);
    p->audio = malloc(AUDIO_LIMIT);
    p->queue = malloc(AUDIO_QUEUE);
    p->buffer_size = MIN_BUFFER;
    p->buffer = malloc(p->buffer_size);
    p->frame.packet = memalign(64, VIDEO_LIMIT + 64);
    int rc = -1;
    if (p->net) https_media_set_interrupt(p->net, network_controls, p);
    if (!p->net || !p->video || !p->audio || !p->queue || !p->buffer || !p->frame.packet) goto done;
    size_t len = strcspn(url, "?#");
    int mp4 = !hub && len >= 4 && !memcmp(url + len - 4, ".mp4", 4);
    char hub_url[VIDEO_URL_SIZE];
    if (hub) {
        char path[64], *cursor = path;
        HttpResponse response;
        if (https_hub_submit(p->net, hub->key, url, collect, &cursor, sizeof(path) - 1, &response, p->hub_viewer)) goto done;
        *cursor = 0;
        static const char suffix[] = "/index.m3u8";
        if (response.length != 6 + 32 + sizeof(suffix) - 1 || strncmp(path, "/jobs/", 6) ||
            strspn(path + 6, "0123456789abcdef") != 32 || strcmp(path + 38, suffix)) goto done;
        strcpy(p->hub_path, path);
        snprintf(hub_url, sizeof(hub_url), "https://%s%s", hub->host, path);
        url = hub_url;
    }
    if (!mp4 && open_playlist(p, url, (char *)p->buffer, p->target)) goto done;
    if (!mp4 && p->target >= p->playlist.duration) p->target = 0;
    do {
        rc = -1;
        p->command = p->pending = p->queued = 0;
        p->submitted = p->picture_ready = 0;
        p->first_pts = p->first_audio_pts = UINT64_MAX;
        p->last_pts = p->clock = p->audio_time = 0;
        p->codec = decoder_create();
        if (!p->codec) break;
        if (!mp4 && p->buffer_size == MIN_BUFFER) {
            HeapStats heap = diagnostics_heap(0);
            /* Leave room for playback's lazy codec allocations. Keep ring sizes powers of two. */
            for (unsigned capacity = MAX_BUFFER; capacity > MIN_BUFFER; capacity /= 2) {
                if (heap.used + BUFFER_RESERVE + capacity > heap.reserved) continue;
                unsigned char *larger = realloc(p->buffer, capacity);
                if (!larger) continue;
                p->buffer = larger;
                p->buffer_size = capacity;
                break;
            }
            hikari_log("HLS buffer: %u KiB; playback starts as data arrives", p->buffer_size / 1024);
        }
        p->started = now();
        p->audio_diag_at = p->started + 5000000;
        p->late_max_us = p->late_over_20ms = 0;
        rc = mp4 ? run_mp4(p, url) : run_hls(p);
        if (!rc) {
            int count;
            while ((count = decoder_drain(p->codec)) > 0) {
                if (show(p, count)) { rc = -1; break; }
                if (!p->pending) break;
            }
            if (count < 0) rc = -1;
        }
        if (!rc) rc = play_audio(p, UINT64_MAX);
        if (!rc && p->queued) rc = -1;
        decoder_destroy(p->codec);
        p->codec = NULL;
        if (p->command == SEEK) {
            https_media_destroy(p->net);
            p->net = hub ? https_media_create_hub(hub->host, hub->certificate, hub->fingerprint, hub->public_tls) : https_media_create();
            if (!p->net) break;
            if (mp4) https_media_set_interrupt(p->net, network_controls, p);
        }
    } while (p->command == SEEK);
    result->completed = !rc && !p->command && result->frames > 0;
    if (!result->frames && p->command != EXIT) rc = -1;
done:
    int interrupted = power_state_video_interrupted();
    if (interrupted) {
        p->command = EXIT;
        result->completed = 0;
    } else if (hub && p->net && p->hub_path[0]) https_hub_release(p->net, hub->key, p->hub_path, p->hub_viewer);
    result->duration = atomic_load(&p->duration);
    if (p->command == EXIT) rc = 0;
    else if (p->needs_hub) rc = NATIVE_NEEDS_HUB;
    if (!interrupted) {
        uint64_t elapsed = now() - began;
        hikari_log("Dropped video frames=%u", p->dropped);
        hikari_log("Media transfer: %llu bytes / %llu ms, average %llu kbit/s",
                   (unsigned long long)p->bytes_received, (unsigned long long)(elapsed / 1000),
                   (unsigned long long)(elapsed ? p->bytes_received * 8000 / elapsed : 0));
        hikari_log("Media time: decode=%u ms audio=%u ms color=%u ms display=%u ms",
                   (unsigned)(p->decode_us / 1000), (unsigned)(p->audio_us / 1000),
                   (unsigned)(p->convert_us / 1000), (unsigned)(p->display_us / 1000));
        hikari_log("Playback rc=%d frames=%u audio=%u position=%u ring=%u/%u heap_peak=%u free=%u cpu=%d",
                   rc, result->frames, result->audio_frames, result->position, atomic_load(&p->peak), p->buffer_size,
                   (unsigned)diagnostics_heap(0).peak, (unsigned)sceKernelTotalFreeMemSize(), scePowerGetCpuClockFrequencyInt());
    }
    diagnostics_trace(TRACE_VIDEO, 0x220, 0);
    https_media_destroy(p->net);
    diagnostics_trace(TRACE_VIDEO, 0x221, 0);
    if (p->playlist.body) free(p->playlist.body - 8);
    free(p->frame.packet);
    free(p->buffer);
    free(p->queue);
    free(p->audio);
    free(p->video);
    free(p);
    diagnostics_trace(TRACE_VIDEO, 0x222, 0);
    return rc;
}
