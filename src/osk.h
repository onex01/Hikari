#ifndef HIKARI_OSK_H
#define HIKARI_OSK_H
#include <stddef.h>
/* 0 success, 1 cancelled, negative error (including empty/oversized input).
   A stuck utility requests deferred exit and retains display ownership. */
int osk_input(const char *title, char *output, size_t capacity);
/* The utility still owns GU until NONE. During deferred exit the owner may
   poll it; if firmware never completes, leave GU and arguments to ExitGame. */
int osk_display_owned(void);
void osk_shutdown_poll(void);
#endif
