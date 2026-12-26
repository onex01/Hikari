#include "native_ts.h"
#include <string.h>

static unsigned word(const unsigned char *p)
{
    return p[0] * 256u + p[1];
}

void native_ts_init(NativeTsDemux *ts, void *video, void *audio, MediaSample sample, void *context)
{
    *ts = (NativeTsDemux){ .pmt = -1, .video = { .data = video, .pid = -1, .continuity = -1 },
        .audio = { .data = audio, .pid = -1, .continuity = -1 }, .sample = sample, .context = context };
}

static int table(NativeTsDemux *ts, int pid, const unsigned char *data, size_t size)
{
    if (!size || data[0] >= size) return -1;
    size_t skip = 1 + data[0];
    data += skip;
    size -= skip;
    if (size < 12 || data[0] != (pid ? 2 : 0)) return -1;
    size_t end = 3 + (word(data + 1) & 4095);
    if (end > size || end < 12) return -1;
    end -= 4;
    if (!pid) {
        for (size_t i = 8; i + 4 <= end; i += 4) {
            if (word(data + i)) {
                ts->pmt = word(data + i + 2) & 8191;
                return 0;
            }
        }
        return -1;
    }
    if (end < 12) return -1;
    size_t i = 12 + (word(data + 10) & 4095);
    while (i + 5 <= end) {
        int type = data[i], stream = word(data + i + 1) & 8191;
        Pes *pes = type == 0x1b ? &ts->video : type == 15 || type == 3 || type == 4 ? &ts->audio : NULL;
        if (pes && pes->pid < 0) {
            pes->type = type;
            pes->pid = stream;
        }
        i += 5 + (word(data + i + 3) & 4095);
    }
    if (i != end) return -1;
    return ts->video.pid < 0 ? TS_UNSUPPORTED : 0;
}

static int flush(NativeTsDemux *ts, Pes *pes)
{
    if (!pes->used) return 0;
    if (pes->expected && pes->used != pes->expected) return -1;
    int rc = ts->sample(ts->context, pes->type, pes->data, pes->used, pes->pts);
    pes->used = 0;
    return rc;
}

static int consume_packet(NativeTsDemux *ts, const unsigned char *p)
{
    if (p[0] != 0x47 || (p[1] & 128) || (p[3] & 192) || !(p[3] & 48)) return -1;
    if (!(p[3] & 16)) return 0;
    int pid = word(p + 1) & 8191, first = p[1] & 64, cc = p[3] & 15;
    size_t offset = (p[3] & 32) ? 5 + p[4] : 4;
    if (offset >= TS_PACKET) return -1;
    size_t size = TS_PACKET - offset;
    p += offset;
    if (pid == 0 || pid == ts->pmt) return first ? table(ts, pid, p, size) : 0;
    Pes *pes = pid == ts->video.pid ? &ts->video : pid == ts->audio.pid ? &ts->audio : NULL;
    if (!pes) return 0;
    if (pes->continuity == cc) return 0;
    if (pes->continuity >= 0 && cc != ((pes->continuity + 1) & 15)) return -1;
    pes->continuity = cc;
    if (first) {
        if (flush(ts, pes) || size < 9 || memcmp(p, "\0\0\1", 3)) return -1;
        size_t header = 9 + p[8], length = word(p + 4);
        if (header > size || (length && length + 6 <= header)) return -1;
        pes->expected = length ? length + 6 - header : 0;
        pes->pts = UINT64_MAX;
        if (p[7] & 128) {
            if (header < 14 || !(p[9] & p[11] & p[13] & 1)) return -1;
            pes->pts = ((uint64_t)(p[9] & 14) << 29) | ((uint64_t)p[10] << 22) |
                       ((uint64_t)(p[11] & 254) << 14) | (p[12] << 7) | (p[13] >> 1);
        }
        p += header;
        size -= header;
    } else if (!pes->used) return 0;
    size_t limit = pes == &ts->video ? VIDEO_LIMIT : AUDIO_LIMIT;
    if (size > limit - pes->used || (pes->expected && size > pes->expected - pes->used)) return -1;
    memcpy(pes->data + pes->used, p, size);
    pes->used += size;
    if (pes->expected && pes->used == pes->expected) return flush(ts, pes);
    return 0;
}

int native_ts_consume(NativeTsDemux *ts, const unsigned char *data, size_t size)
{
    while (size) {
        size_t n = TS_PACKET - ts->partial;
        if (n > size) n = size;
        memcpy(ts->packet + ts->partial, data, n);
        ts->partial += n;
        data += n;
        size -= n;
        if (ts->partial == TS_PACKET) {
            ts->partial = 0;
            int rc = consume_packet(ts, ts->packet);
            if (rc) return rc;
        }
    }
    return 0;
}

int native_ts_finish(NativeTsDemux *ts)
{
    return ts->partial || ts->video.pid < 0 || flush(ts, &ts->video) || flush(ts, &ts->audio) ? -1 : 0;
}
