#include "native_avc.h"
#include "native_ts.h"
#include <string.h>

int avc_hardware_supported(unsigned profile, unsigned width, unsigned height)
{
    if (!width || !height) return 0;
    if (profile == 66) return width <= 480 && height <= 272;
    return profile == 77 && width <= 640 && height <= 368;
}

int avc_frame_hardware_supported(const AvcFrame *frame)
{
    return frame->level <= 30 && frame->references <= 3 &&
           avc_hardware_supported(frame->profile, frame->width, frame->height);
}

typedef struct { const unsigned char *data; unsigned bit, limit; int error; } Bits;

static unsigned bits(Bits *b, unsigned n)
{
    if (n > b->limit - b->bit) { b->error = 1; return 0; }
    unsigned value = 0;
    while (n--) {
        value = value * 2 + ((b->data[b->bit / 8] >> (7 - b->bit % 8)) & 1);
        ++b->bit;
    }
    return value;
}

static unsigned ue(Bits *b)
{
    unsigned count = 0;
    while (!bits(b, 1)) {
        if (++count > 20) { b->error = 1; return 0; }
    }
    return (1u << count) - 1 + bits(b, count);
}

static int dimensions(AvcFrame *frame)
{
    unsigned char rbsp[1024];
    unsigned n = 0;
    for (unsigned i = 1; i < frame->sps_size; ++i) {
        if (i > 2 && frame->sps[i] == 3 && !frame->sps[i-1] && !frame->sps[i-2]) continue;
        rbsp[n++] = frame->sps[i];
    }
    Bits b = { .data = rbsp, .limit = n * 8 };
    frame->profile = bits(&b, 8);
    if (frame->profile != 66 && frame->profile != 77 && frame->profile != 100) return -1;
    bits(&b, 8);
    frame->level = bits(&b, 8);
    if (frame->level > 41 || ue(&b) > 31) return -1;
    if (frame->profile == 100) {
        if (ue(&b) != 1 || ue(&b) || ue(&b) || bits(&b, 1) || bits(&b, 1)) return -1;
    }
    if (ue(&b) > 12) return -1;
    unsigned order = ue(&b);
    if (order == 0) ue(&b);
    else if (order == 1) {
        bits(&b, 1); ue(&b); ue(&b);
        unsigned count = ue(&b);
        if (count > 255) return -1;
        while (count--) ue(&b);
    } else if (order != 2) return -1;
    frame->references = ue(&b);
    if (frame->references > 16) return -1;
    bits(&b, 1);
    unsigned width = 16 * (ue(&b) + 1), height = 16 * (ue(&b) + 1);
    frame->width = width;
    frame->height = height;
    if (!bits(&b, 1) || width > 640 || height > 480) return -1;
    bits(&b, 1);
    if (bits(&b, 1)) {
        unsigned left = ue(&b), right = ue(&b), top = ue(&b), bottom = ue(&b);
        if (left || top || right * 2 >= width || bottom * 2 >= height) return -1;
        width -= right * 2;
        height -= bottom * 2;
    }
    if (b.error) return -1;
    frame->width = width;
    frame->height = height;
    frame->sar_num = frame->sar_den = 1;
    if (b.bit < b.limit && bits(&b, 1) && bits(&b, 1)) {
        static const unsigned sar[][2] = {{0,0}, {1,1}, {12,11}, {10,11}, {16,11}, {40,33},
            {24,11}, {20,11}, {32,11}, {80,33}, {18,11}, {15,11}, {64,33}, {160,99},
            {4,3}, {3,2}, {2,1}};
        unsigned id = bits(&b, 8), num = 0, den = 0;
        if (id == 255) {
            num = bits(&b, 16);
            den = bits(&b, 16);
        } else if (id < sizeof(sar) / sizeof(sar[0])) {
            num = sar[id][0];
            den = sar[id][1];
        }
        if (!b.error && num && den) {
            frame->sar_num = num;
            frame->sar_den = den;
        }
    }
    return 0;
}

static size_t start_code(const unsigned char *p, size_t size)
{
    for (size_t i = 2; i < size; ++i)
        if (p[i] == 1 && !p[i-1] && !p[i-2]) return i + 1;
    return size;
}

int avc_sample(AvcFrame *frame, const unsigned char *data, size_t size, int prefix)
{
    frame->size = frame->key = 0;
    if (!prefix) {
        size_t skip = start_code(data, size);
        if (skip > 4 || skip == size) return -1;
        data += skip;
        size -= skip;
    }
    while (size) {
        size_t length = 0, skip = 0;
        if (prefix) {
            if (prefix > 4 || size < (size_t)prefix) return -1;
            for (int i = 0; i < prefix; ++i) length = length * 256 + data[i];
            data += prefix;
            size -= prefix;
            if (length > size) return -1;
        } else {
            length = start_code(data, size);
            if (length < size || (length >= 3 && data[length-1] == 1 && !data[length-2] && !data[length-3])) {
                skip = 3;
                while (length > skip && !data[length - skip - 1]) ++skip;
                length -= skip;
            }
        }
        if (!length || (*data & 128)) return -1;
        int type = *data & 31;
        if (type == 7 || type == 8) {
            if (length > sizeof(frame->sps)) return -1;
            if (type == 7) {
                memcpy(frame->sps, data, length);
                frame->sps_size = length;
                if (dimensions(frame)) return -1;
            } else {
                memcpy(frame->pps, data, length);
                frame->pps_size = length;
            }
        } else if (type == 1 || type == 5) {
            if (length + 4 > VIDEO_LIMIT - frame->size) return -1;
            unsigned char *out = frame->packet + frame->size;
            out[0] = length >> 24; out[1] = length >> 16; out[2] = length >> 8; out[3] = length;
            memcpy(out + 4, data, length);
            frame->size += length + 4;
            if (type == 5) frame->key = 1;
        }
        data += length + skip;
        size -= length + skip;
    }
    return frame->size && (!frame->sps_size || !frame->pps_size) ? -1 : 0;
}
