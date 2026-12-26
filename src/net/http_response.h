#ifndef HIKARI_HTTP_RESPONSE_H
#define HIKARI_HTTP_RESPONSE_H

#include <stddef.h>

typedef int (*HttpRead)(void *context, unsigned char *buffer, size_t capacity);

typedef int (*HttpSink)(void *context, const unsigned char *bytes, size_t size);

typedef struct {
    unsigned long long start, end;
} HttpRange;

typedef struct {
    int status;
    int is_json, reusable;
    char location[512];
    size_t length;
    unsigned long long range_start, range_end, total;
} HttpResponse;

/* Return NULL on success or a diagnostic on malformed/short input. A negative
 * transport result is also preserved in io_error. */
const char *http_read_response(HttpRead read, void *context, HttpResponse *response,
                               char *body, size_t capacity, int *io_error);

const char *http_stream_response(HttpRead read, void *context, HttpResponse *response,
                                 HttpSink sink, void *sink_context, size_t limit,
                                 const HttpRange *range, int *io_error);
#endif
