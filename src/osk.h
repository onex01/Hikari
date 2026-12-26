#ifndef HIKARI_OSK_H
#define HIKARI_OSK_H
#include <stddef.h>
/* 0 success, 1 cancelled, negative error (including empty/oversized input). */
int osk_input(const char *title, char *output, size_t capacity);
#endif
