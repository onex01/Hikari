#ifndef HIKARI_HTTPS_H
#define HIKARI_HTTPS_H

#include "http_response.h"

/* Send GET or a form POST to the fixed Anixart host. Buffers exclude the NUL. */
int https_api_request(const char *path, const char *form, HttpResponse *response,
                      char *body, size_t capacity, char *diagnostic, size_t diagnostic_size);
int https_api_search(const char *path, const char *json, HttpResponse *response,
                     char *body, size_t capacity, char *diagnostic, size_t diagnostic_size);
int https_api_post(const char *path, const char *json, HttpResponse *response,
                   char *body, size_t capacity, char *diagnostic, size_t diagnostic_size);
int https_image_request(const char *url, HttpResponse *response, char *body, size_t capacity,
                        char *diagnostic, size_t diagnostic_size);
int https_libria_page(const char *url, HttpResponse *response, char *body, size_t capacity,
                      char *diagnostic, size_t diagnostic_size);

#endif
