#ifndef HIKARI_HOME_HUBS_H
#define HIKARI_HOME_HUBS_H

enum { HOME_HUB_LIMIT = 3 };
enum HubMode { HUB_PINNED = 0, HUB_HOME, HUB_OPEN, HUB_CLOSED };
typedef struct { char host[128], key[65], fingerprint[65]; enum HubMode mode; } HubEntry;
typedef struct { HubEntry entries[HOME_HUB_LIMIT]; int count; } HubList;

int home_hub_address(const char *host);
int home_hub_hostname(const char *host);
int home_hubs_load(const char *executable, HubList *list);
int home_hubs_save(const char *executable, const HubList *list);
int home_hub_certificate(const char *executable, char certificate[4096]);

#endif
