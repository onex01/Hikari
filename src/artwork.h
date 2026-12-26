#ifndef HIKARI_ARTWORK_H
#define HIKARI_ARTWORK_H

#include <stddef.h>

enum { ART_EMPTY, ART_LOADING, ART_READY, ART_FAILED };
enum ArtworkSize { ART_THUMBNAIL, ART_CARD, ART_GALLERY };
typedef struct { unsigned int hits, downloads, failures; size_t image_bytes, network_bytes; } ArtworkStats;

int artwork_start(const char *executable);
void artwork_stop(void);
void artwork_request(const char *url, enum ArtworkSize size);
int artwork_poll(void);
int artwork_state(void);
ArtworkStats artwork_stats(void);
void artwork_draw(int offset, int x, int y, int width, int height);

#endif
