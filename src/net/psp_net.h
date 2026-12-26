#ifndef HIKARI_PSP_NET_H
#define HIKARI_PSP_NET_H

#include <stdint.h>
#include <time.h>
#include <pspnet_resolver.h>

/* Prefers the requested profile, otherwise uses the first saved one.
 * Reports the chosen profile (0 if none), even if connecting later fails. */
int psp_net_start(int preferred_profile, int *selected_profile, const char **stage);
void psp_net_stop(void);
int psp_net_resolve(const char *host, struct in_addr *address);
int psp_net_nonblocking_socket(int type);
int psp_net_wait(int fd, short events, uint64_t deadline_us);
int psp_net_connect(struct in_addr address, unsigned short port, int (*interrupt)(void *), void *context);
int psp_net_seed(void);
int psp_net_entropy(void *context, unsigned char *output, size_t length);

/* Installs an application-local UTC clock without changing the PSP RTC. */
int psp_net_sync_clock(const char *host);
int psp_net_use_rtc(void);
time_t psp_net_utc(void);

#endif
