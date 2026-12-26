#include "artwork.h"
#include "api.h"
#include "https.h"
#include "log.h"

#include <pspge.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>

enum { ART_WIDTH = 240, ART_HEIGHT = 135, ART_LIMIT = 384 * 1024 };
typedef struct {
    char url[IMAGE_URL_CAPACITY];
    int width, height;
    unsigned char pixels[ART_WIDTH * ART_HEIGHT * 4];
} Artwork;
static Artwork cache[3];
static Artwork *current;
static unsigned int replacement;

void artwork_load(const char *url)
{
    current = NULL;
    if (!url || !*url || strlen(url) >= IMAGE_URL_CAPACITY) return;
    for (size_t i = 0; i < sizeof(cache) / sizeof(cache[0]); ++i) {
        if (cache[i].width && strcmp(cache[i].url, url) == 0) {
            current = &cache[i];
            return;
        }
    }
    Artwork *art = &cache[replacement++ % (sizeof(cache) / sizeof(cache[0]))];
    art->width = 0;
    strcpy(art->url, url);
    current = art;
    unsigned char *body = malloc(ART_LIMIT);
    if (!body) return;
    HttpResponse response;
    char diagnostic[128];
    int rc = https_image_request(url, &response, (char *)body, ART_LIMIT, diagnostic, sizeof(diagnostic));
    if (rc || response.status != 200) {
        hikari_log("Artwork: transport %d, HTTP %d", rc, response.status);
        free(body);
        return;
    }
    tjhandle jpeg = tjInitDecompress();
    int width, height, subsampling, space;
    if (jpeg && tjDecompressHeader3(jpeg, body, response.length, &width, &height, &subsampling, &space) == 0 &&
        width > 0 && height > 0 && width <= 1920 && height <= 1920 && width * height <= 1920 * 1080) {
        int n;
        tjscalingfactor *scales = tjGetScalingFactors(&n);
        for (int i = 0; i < n; ++i) {
            int w = TJSCALED(width, scales[i]), h = TJSCALED(height, scales[i]);
            if (w > ART_WIDTH || h > ART_HEIGHT) continue;
            if (tjDecompress2(jpeg, body, response.length, art->pixels, w, w * 4, h, TJPF_RGBA, 0) == 0) {
                art->width = w;
                art->height = h;
            }
            break;
        }
    }
    if (jpeg) tjDestroy(jpeg);
    free(body);
    if (!art->width) hikari_log("Artwork: unsupported JPEG or dimensions");
}

void artwork_draw(int offset, int x, int y, int width, int height)
{
    if (!current || !current->width || width <= 0 || height <= 0) return;
    int drawn_width = width, drawn_height = height;
    if (width * current->height > height * current->width)
        drawn_width = height * current->width / current->height;
    else drawn_height = width * current->height / current->width;
    x += (width - drawn_width) / 2;
    y += (height - drawn_height) / 2;
    volatile uint32_t *target = (volatile uint32_t *)(((uintptr_t)sceGeEdramGetAddr() | 0x40000000u) + (unsigned int)offset);
    for (int row = 0; row < drawn_height; ++row) {
        int source_row = row * current->height / drawn_height * current->width;
        for (int col = 0; col < drawn_width; ++col) {
            const unsigned char *p = current->pixels + (source_row + col * current->width / drawn_width) * 4;
            target[(y + row) * 512 + x + col] = 0xff000000u | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
        }
    }
}
