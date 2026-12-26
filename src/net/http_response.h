#ifndef HIKARI_HTTP_RESPONSE_H
#define HIKARI_HTTP_RESPONSE_H

#include <stddef.h>

typedef int (*HttpRead)(void *context, unsigned char *buffer, size_t capacity);

typedef struct {
    int status;
    int is_json;
    size_t length;
} HttpResponse;

/* Return NULL on success or a diagnostic on malformed/short input. A negative
 * transport result is also preserved in io_error. */
const char *http_read_response(HttpRead read, void *context, HttpResponse *response,
                               char *body, size_t capacity, int *io_error);

#endif
