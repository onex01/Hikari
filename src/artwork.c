#include "artwork.h"
#include "api.h"
#include "diagnostics.h"
#include "https.h"

#include <mbedtls/sha256.h>
#include <pspge.h>
#include <pspkernel.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>

enum { JPEG_LIMIT = 768 * 1024, CACHE_SLOTS = 96, RAM_SLOTS = 3, SCROLL_DELAY_US = 120000 };
typedef struct {
    char url[IMAGE_URL_CAPACITY];
    enum ArtworkSize size;
} ImageRequest;
typedef struct {
    int width, height;
    uint16_t *pixels;
} Image;
typedef struct { ImageRequest request; Image image; } CachedImage;

static char cache_dir[256];
static SceUID lock = -1, wake = -1, worker = -1;
static atomic_int stopping;
static int finished, queued;
static ImageRequest wanted;
static Image ready, displayed;
static atomic_uint serial;
static unsigned int ready_serial, displayed_serial, next_ram_slot;
static CachedImage ram_cache[RAM_SLOTS];
static uint64_t request_after;
static int state;
static ArtworkStats stats;

static int cache_path(const char *url, char path[300], unsigned char digest[32])
{
    if (!cache_dir[0] || mbedtls_sha256_ret((const unsigned char *)url, strlen(url), digest, 0)) return -1;
    unsigned int slot = ((unsigned int)digest[0] * 256 + digest[1]) % CACHE_SLOTS;
    snprintf(path, 300, "%s/%02u.jpg", cache_dir, slot);
    return 0;
}

static size_t cache_read(const char *path, const unsigned char digest[32], unsigned char *body)
{
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    unsigned char key[32];
    size_t length = 0;
    if (fread(key, 1, sizeof(key), file) == sizeof(key) && !memcmp(key, digest, sizeof(key))) {
        length = fread(body, 1, JPEG_LIMIT, file);
        if (ferror(file) || (length == JPEG_LIMIT && fgetc(file) != EOF)) length = 0;
    }
    fclose(file);
    return length;
}

static void cache_write(const char *path, const unsigned char digest[32], const unsigned char *body, size_t length)
{
    char staged[308];
    snprintf(staged, sizeof(staged), "%s.tmp", path);
    FILE *file = fopen(staged, "wb");
    if (!file) return;
    int ok = fwrite(digest, 1, 32, file) == 32 && fwrite(body, 1, length, file) == length;
    if (fclose(file) != 0) ok = 0;
    if (ok && rename(staged, path) != 0) {
        /* FAT implementations may reject replacement; losing an old cache entry is harmless. */
        if (remove(path) == 0) rename(staged, path);
    }
    remove(staged);
}

static Image decode(const unsigned char *body, size_t length, enum ArtworkSize size)
{
    Image image = {0};
    tjhandle jpeg = tjInitDecompress();
    int width, height, subsampling, space;
    if (jpeg && tjDecompressHeader3(jpeg, body, length, &width, &height, &subsampling, &space) == 0 &&
        width > 0 && width <= 4096 && height > 0 && height <= 4096 && width * height <= 4096 * 2160) {
        int count;
        static const int max_width[] = { 144, 192, 512 };
        static const int max_height[] = { 176, 256, 312 };
        const tjscalingfactor *scales = tjGetScalingFactors(&count);
        for (int i = 0; i < count; ++i) {
            if (scales[i].num > scales[i].denom) continue;
            int w = TJSCALED(width, scales[i]), h = TJSCALED(height, scales[i]);
            if (i + 1 < count && (w > max_width[size] || h > max_height[size])) continue;
            int out_w = w, out_h = h;
            if (w > max_width[size] || h > max_height[size]) {
                if (w * max_height[size] > h * max_width[size]) {
                    out_w = max_width[size];
                    out_h = (h * out_w + w - 1) / w;
                } else {
                    out_h = max_height[size];
                    out_w = (w * out_h + h - 1) / h;
                }
            }
            unsigned char *rgb = malloc((size_t)w * h * 3);
            if (rgb && tjDecompress2(jpeg, body, length, rgb, w, w * 3, h, TJPF_RGB, TJFLAG_LIMITSCANS) == 0)
                image.pixels = malloc((size_t)out_w * out_h * sizeof(*image.pixels));
            if (image.pixels) {
                for (int row = 0; row < out_h; ++row) {
                    const unsigned char *source = rgb + (size_t)(row * h / out_h) * w * 3;
                    for (int col = 0; col < out_w; ++col) {
                        const unsigned char *pixel = source + (col * w / out_w) * 3;
                        image.pixels[(size_t)row * out_w + col] =
                            (pixel[0] >> 3) | ((pixel[1] >> 2) << 5) | ((pixel[2] >> 3) << 11);
                    }
                }
                image.width = out_w;
                image.height = out_h;
            }
            free(rgb);
            break;
        }
    }
    if (jpeg) tjDestroy(jpeg);
    return image;
}

static int obsolete_image(void *context)
{
    return atomic_load(&stopping) || atomic_load(&serial) != *(const unsigned int *)context;
}

static Image load_image(const ImageRequest *request, ArtworkStats *delta, unsigned int job)
{
    Image image = {0};
    unsigned char *body = malloc(JPEG_LIMIT);
    if (!body) return image;
    diagnostics_sample_heap();
    char path[300], diagnostic[128];
    unsigned char digest[32];
    int disk = cache_path(request->url, path, digest) == 0;
    size_t length = disk ? cache_read(path, digest, body) : 0;
    if (length && !obsolete_image(&job)) image = decode(body, length, request->size);
    if (image.pixels) ++delta->hits;
    else if (!obsolete_image(&job)) {
        HttpResponse response;
        ++delta->downloads;
        int rc = https_image_request(request->url, &response, (char *)body, JPEG_LIMIT, diagnostic,
                                     sizeof(diagnostic), obsolete_image, &job);
        if (!rc && response.status == 200 && !obsolete_image(&job)) {
            delta->network_bytes = response.length;
            image = decode(body, response.length, request->size);
            if (image.pixels && disk) cache_write(path, digest, body, response.length);
        }
        if (!image.pixels && !obsolete_image(&job)) ++delta->failures;
    }
    diagnostics_sample_heap();
    free(body);
    return image;
}

static int image_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    unsigned int previous_job = 0;
    for (;;) {
        sceKernelWaitSema(wake, 1, NULL);
        sceKernelWaitSema(lock, 1, NULL);
        if (atomic_load(&stopping)) {
            sceKernelSignalSema(lock, 1);
            return 0;
        }
        ImageRequest request = wanted;
        unsigned int job = atomic_load(&serial);
        int pending = queued;
        queued = 0;
        sceKernelSignalSema(lock, 1);
        if (!pending || job == previous_job || !request.url[0]) continue;
        previous_job = job;
        ArtworkStats delta = {0};
        Image image = load_image(&request, &delta, job);
        sceKernelWaitSema(lock, 1, NULL);
        stats.hits += delta.hits;
        stats.downloads += delta.downloads;
        stats.network_bytes += delta.network_bytes;
        stats.failures += delta.failures;
        if (!obsolete_image(&job)) {
            free(ready.pixels);
            ready = image;
            ready_serial = job;
            finished = 1;
            image.pixels = NULL;
        }
        sceKernelSignalSema(lock, 1);
        free(image.pixels);
    }
}

int artwork_start(const char *executable)
{
    atomic_store(&stopping, 0);
    finished = queued = 0;
    request_after = 0;
    wanted = (ImageRequest){0};
    ready = displayed = (Image){0};
    displayed_serial = atomic_load(&serial);
    state = ART_EMPTY;
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (slash && (size_t)(slash - executable) + sizeof("/cache/artwork") <= sizeof(cache_dir)) {
        snprintf(cache_dir, sizeof(cache_dir), "%.*s/cache", (int)(slash - executable), executable);
        sceIoMkdir(cache_dir, 0777);
        strcat(cache_dir, "/artwork");
        sceIoMkdir(cache_dir, 0777);
    }
    lock = sceKernelCreateSema("Hikari artwork lock", 0, 1, 1, NULL);
    wake = sceKernelCreateSema("Hikari artwork job", 0, 0, 1, NULL);
    if (lock >= 0 && wake >= 0)
        worker = sceKernelCreateThread("Hikari artwork", image_thread, 0x30, 48 * 1024, PSP_THREAD_ATTR_USER, NULL);
    if (worker >= 0 && sceKernelStartThread(worker, 0, NULL) >= 0) return 0;
    if (worker >= 0) sceKernelDeleteThread(worker);
    if (wake >= 0) sceKernelDeleteSema(wake);
    if (lock >= 0) sceKernelDeleteSema(lock);
    worker = wake = lock = -1;
    return -1;
}

void artwork_stop(void)
{
    if (worker < 0) return;
    sceKernelWaitSema(lock, 1, NULL);
    atomic_store(&stopping, 1);
    sceKernelSignalSema(lock, 1);
    sceKernelSignalSema(wake, 1);
    sceKernelWaitThreadEnd(worker, NULL);
    sceKernelDeleteThread(worker);
    sceKernelDeleteSema(wake);
    sceKernelDeleteSema(lock);
    worker = wake = lock = -1;
    free(ready.pixels);
    free(displayed.pixels);
    for (unsigned int i = 0; i < RAM_SLOTS; ++i) {
        free(ram_cache[i].image.pixels);
        ram_cache[i] = (CachedImage){0};
    }
    next_ram_slot = 0;
}

void artwork_request(const char *url, enum ArtworkSize size)
{
    if (!strcmp(url, wanted.url) && size == wanted.size) return;
    if (worker < 0) { state = *url ? ART_FAILED : ART_EMPTY; return; }
    sceKernelWaitSema(lock, 1, NULL);
    if (displayed.pixels && wanted.size != ART_GALLERY) {
        CachedImage *entry = &ram_cache[next_ram_slot++ % RAM_SLOTS];
        free(entry->image.pixels);
        *entry = (CachedImage){ wanted, displayed };
    } else free(displayed.pixels);
    displayed = (Image){0};
    state = *url ? ART_LOADING : ART_EMPTY;
    for (unsigned int i = 0; *url && i < RAM_SLOTS; ++i) {
        CachedImage *entry = &ram_cache[i];
        if (entry->image.pixels && entry->request.size == size && !strcmp(entry->request.url, url)) {
            displayed = entry->image;
            *entry = (CachedImage){0};
            state = ART_READY;
            ++stats.hits;
            break;
        }
    }
    snprintf(wanted.url, sizeof(wanted.url), "%s", url);
    wanted.size = size;
    atomic_fetch_add(&serial, 1);
    free(ready.pixels);
    ready = (Image){0};
    finished = 0;
    queued = 0;
    request_after = state == ART_LOADING ? sceKernelGetSystemTimeWide() +
                    (size == ART_THUMBNAIL ? SCROLL_DELAY_US : 0) : 0;
    sceKernelSignalSema(lock, 1);
}

int artwork_poll(void)
{
    if (lock < 0 || sceKernelPollSema(lock, 1) < 0) return 0;
    if (request_after && (uint64_t)sceKernelGetSystemTimeWide() >= request_after) {
        request_after = 0;
        queued = 1;
        sceKernelSignalSema(wake, 1);
    }
    int changed = finished && ready_serial != displayed_serial;
    if (changed) {
        displayed_serial = ready_serial;
        displayed = ready;
        ready = (Image){0};
        state = displayed.pixels ? ART_READY : ART_FAILED;
    }
    sceKernelSignalSema(lock, 1);
    return changed;
}

int artwork_state(void) { return state; }

ArtworkStats artwork_stats(void)
{
    if (lock < 0) return (ArtworkStats){0};
    sceKernelWaitSema(lock, 1, NULL);
    ArtworkStats result = stats;
    result.image_bytes = ((size_t)displayed.width * displayed.height + (size_t)ready.width * ready.height) * sizeof(uint16_t);
    for (unsigned int i = 0; i < RAM_SLOTS; ++i)
        result.image_bytes += (size_t)ram_cache[i].image.width * ram_cache[i].image.height * sizeof(uint16_t);
    sceKernelSignalSema(lock, 1);
    return result;
}

void artwork_draw(int offset, int x, int y, int width, int height)
{
    if (!displayed.pixels) return;
    int drawn_width = width, drawn_height = height;
    if (width * displayed.height > height * displayed.width)
        drawn_width = height * displayed.width / displayed.height;
    else drawn_height = width * displayed.height / displayed.width;
    if (drawn_width < 1 || drawn_height < 1) return;
    x += (width - drawn_width) / 2;
    y += (height - drawn_height) / 2;
    volatile uint32_t *target = (volatile uint32_t *)(((uintptr_t)sceGeEdramGetAddr() | 0x40000000u) + (unsigned int)offset);
    int columns[480];
    for (int col = 0; col < drawn_width; ++col) columns[col] = col * displayed.width / drawn_width;
    for (int row = 0; row < drawn_height; ++row) {
        const uint16_t *source = displayed.pixels + (row * displayed.height / drawn_height) * displayed.width;
        volatile uint32_t *line = target + (y + row) * 512 + x;
        for (int col = 0; col < drawn_width; ++col) {
            unsigned pixel = source[columns[col]];
            unsigned red = pixel & 31, green = (pixel >> 5) & 63, blue = pixel >> 11;
            line[col] = 0xff000000u | (blue << 19) | ((blue >> 2) << 16) |
                        (green << 10) | ((green >> 4) << 8) | (red << 3) | (red >> 2);
        }
    }
}
