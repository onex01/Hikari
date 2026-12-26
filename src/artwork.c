#include "artwork.h"
#include "api.h"
#include "diagnostics.h"
#include "https.h"

#include <mbedtls/sha256.h>
#include <pspge.h>
#include <pspkernel.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>

enum { JPEG_LIMIT = 768 * 1024, CACHE_SLOTS = 96, MAX_PIXELS = 512 * 312 };
typedef struct {
    char url[IMAGE_URL_CAPACITY];
    int wide;
} ImageRequest;
typedef struct {
    int width, height;
    uint32_t *pixels;
} Image;

static char cache_dir[256];
static SceUID lock = -1, wake = -1, worker = -1;
static int stopping, finished;
static ImageRequest wanted;
static Image ready, displayed;
static unsigned int serial, ready_serial, displayed_serial;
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

static Image decode(const unsigned char *body, size_t length, int wide)
{
    Image image = {0};
    tjhandle jpeg = tjInitDecompress();
    int width, height, subsampling, space;
    if (jpeg && tjDecompressHeader3(jpeg, body, length, &width, &height, &subsampling, &space) == 0 &&
        width > 0 && width <= 4096 && height > 0 && height <= 4096 && width * height <= 4096 * 2160) {
        int count;
        const tjscalingfactor *scales = tjGetScalingFactors(&count);
        for (int i = 0; i < count; ++i) {
            if (scales[i].num > scales[i].denom) continue;
            int w = TJSCALED(width, scales[i]), h = TJSCALED(height, scales[i]);
            if (w > (wide ? 512 : 320) || h > (wide ? 312 : 400) || w * h > MAX_PIXELS) continue;
            image.pixels = malloc((size_t)w * h * sizeof(*image.pixels));
            if (image.pixels && tjDecompress2(jpeg, body, length, (unsigned char *)image.pixels,
                                               w, w * 4, h, TJPF_RGBA, TJFLAG_LIMITSCANS) == 0) {
                image.width = w;
                image.height = h;
            } else {
                free(image.pixels);
                image.pixels = NULL;
            }
            break;
        }
    }
    if (jpeg) tjDestroy(jpeg);
    return image;
}

static Image load_image(const ImageRequest *request, ArtworkStats *delta)
{
    Image image = {0};
    unsigned char *body = malloc(JPEG_LIMIT);
    if (!body) return image;
    diagnostics_sample_heap();
    char path[300], diagnostic[128];
    unsigned char digest[32];
    int disk = cache_path(request->url, path, digest) == 0;
    size_t length = disk ? cache_read(path, digest, body) : 0;
    if (length) image = decode(body, length, request->wide);
    if (image.pixels) ++delta->hits;
    else {
        HttpResponse response;
        ++delta->downloads;
        int rc = https_image_request(request->url, &response, (char *)body, JPEG_LIMIT, diagnostic, sizeof(diagnostic));
        if (!rc && response.status == 200) {
            delta->network_bytes = response.length;
            image = decode(body, response.length, request->wide);
            if (image.pixels && disk) cache_write(path, digest, body, response.length);
        }
        if (!image.pixels) ++delta->failures;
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
        if (stopping) {
            sceKernelSignalSema(lock, 1);
            return 0;
        }
        ImageRequest request = wanted;
        unsigned int job = serial;
        sceKernelSignalSema(lock, 1);
        if (job == previous_job || !request.url[0]) continue;
        previous_job = job;
        ArtworkStats delta = {0};
        Image image = load_image(&request, &delta);
        sceKernelWaitSema(lock, 1, NULL);
        stats.hits += delta.hits;
        stats.downloads += delta.downloads;
        stats.network_bytes += delta.network_bytes;
        stats.failures += delta.failures;
        if (!stopping && serial == job) {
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
    stopping = finished = 0;
    wanted = (ImageRequest){0};
    ready = displayed = (Image){0};
    displayed_serial = serial;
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
    stopping = 1;
    sceKernelSignalSema(lock, 1);
    sceKernelSignalSema(wake, 1);
    sceKernelWaitThreadEnd(worker, NULL);
    sceKernelDeleteThread(worker);
    sceKernelDeleteSema(wake);
    sceKernelDeleteSema(lock);
    worker = wake = lock = -1;
    free(ready.pixels);
    free(displayed.pixels);
}

void artwork_request(const char *url, int wide)
{
    if (!strcmp(url, wanted.url) && wide == wanted.wide) return;
    free(displayed.pixels);
    displayed = (Image){0};
    state = !*url ? ART_EMPTY : worker < 0 ? ART_FAILED : ART_LOADING;
    if (worker < 0) return;
    sceKernelWaitSema(lock, 1, NULL);
    snprintf(wanted.url, sizeof(wanted.url), "%s", url);
    wanted.wide = wide;
    ++serial;
    free(ready.pixels);
    ready = (Image){0};
    finished = 0;
    sceKernelSignalSema(lock, 1);
    sceKernelSignalSema(wake, 1);
}

int artwork_poll(void)
{
    if (lock < 0 || sceKernelPollSema(lock, 1) < 0) return 0;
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
    result.image_bytes = ((size_t)displayed.width * displayed.height + (size_t)ready.width * ready.height) * 4;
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
        const uint32_t *source = displayed.pixels + (row * displayed.height / drawn_height) * displayed.width;
        volatile uint32_t *line = target + (y + row) * 512 + x;
        for (int col = 0; col < drawn_width; ++col) line[col] = source[columns[col]];
    }
}
