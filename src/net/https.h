#ifndef HIKARI_HTTPS_H
#define HIKARI_HTTPS_H

#include "http_response.h"

typedef enum { API_READ, API_FORM, API_SEARCH_JSON, API_JSON } ApiRequest;

/* Single owner (currently the UI thread). API_READ permits a stale GET retry;
 * API_FORM also handles writes which Anixart exposes as GET. Buffers exclude the NUL. */
int https_api_request(ApiRequest kind, const char *path, const char *form, HttpResponse *response,
                      char *body, size_t capacity, char *diagnostic, size_t diagnostic_size);
/* Release idle connections from the owner's event loop. */
void https_api_maintain(void);
void https_api_close(void);
void https_api_interrupt_with(int (*interrupt)(void *), void *context);
int https_image_request(const char *url, HttpResponse *response, char *body, size_t capacity,
                         char *diagnostic, size_t diagnostic_size, int (*interrupt)(void *), void *context);
int https_libria_page(const char *url, HttpResponse *response, char *body, size_t capacity,
                      char *diagnostic, size_t diagnostic_size);

typedef struct MediaConnection MediaConnection;
MediaConnection *https_media_create(void);
MediaConnection *https_media_create_hub(const char *host, const char *certificate, const char *fingerprint, int public_tls);
int https_hub_pair(const char *host, int public_tls, const char *credential, char key[65], char fingerprint[65]);
int https_hub_submit(MediaConnection *media, const char *key, const char *source, HttpSink sink,
                     void *context, size_t limit, HttpResponse *response, char viewer[33]);
void https_hub_release(MediaConnection *media, const char *key, const char *playlist, const char viewer[33]);
void https_media_set_interrupt(MediaConnection *media, int (*interrupt)(void *), void *context);
void https_media_cancel(MediaConnection *media);
void https_media_destroy(MediaConnection *media);
int https_media_get(MediaConnection *media, char *url, HttpSink sink, void *context, size_t limit,
                    const HttpRange *range, HttpResponse *response);
#endif
