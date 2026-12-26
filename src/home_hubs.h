#ifndef HIKARI_HOME_HUBS_H
#define HIKARI_HOME_HUBS_H

enum { HOME_HUB_LIMIT = 3 };
typedef struct { char host[16], key[65], fingerprint[65]; } HubEntry;
typedef struct { HubEntry entries[HOME_HUB_LIMIT]; int count; } HubList;

int home_hub_address(const char *host);
int home_hubs_load(const char *executable, HubList *list);
int home_hubs_save(const char *executable, const HubList *list);
int home_hub_certificate(const char *executable, char certificate[4096]);

#endif
