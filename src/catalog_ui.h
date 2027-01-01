#ifndef HIKARI_CATALOG_UI_H
#define HIKARI_CATALOG_UI_H

#include "api.h"
#include "history_queue.h"
#include "playback.h"
#include "settings.h"

enum LibraryList { WATCHING, PLANNED, COMPLETED, ON_HOLD, DROPPED, FAVORITES, HISTORY, SEARCH,
                   MORE_RECOMMENDED, MORE_WATCHING, MORE_RELEASES };
enum { CATALOG_AUTH_REQUIRED = -2 };
typedef struct {
    int (*discovery)(const char *token, Catalog *catalog);
    int (*page)(const char *token, enum LibraryList list, int page, const char *query,
                Catalog *catalog, int *has_next, int *total);
    int (*details)(const char *token, int id, ReleaseDetails *result);
    int (*comments)(const char *token, int id, int page, ReleaseComment *result, size_t capacity);
    int (*bookmark)(const char *token, int id, int old_status, int new_status);
    ProfileVerification (*profile)(const char *token, int id, Profile *result);
    void (*bind_profile)(int confirmed_id);
    int (*video_choices)(const char *token, Playback *video);
    int (*episode_watch)(const char *token, const Playback *video, int watched);
    int (*video_url)(const char *token, const Playback *video, char url[VIDEO_URL_SIZE]);
    int (*video_launch)(const char *url, const Playback *video, PlaybackStarted started, void *context,
                        PlaybackResult *played);
    int (*restore_wifi)(void);
    HistoryResult (*record_history)(const char *token, int release, int source, int episode);
} CatalogActions;

enum { UI_LOGOUT = 1 };
int catalog_ui_run(Catalog *catalog, Profile *profile, const char *version, int log_status,
                   const char *token, Settings *settings, const CatalogActions *actions);
int startup_screen(const Settings *settings, const char *ru, const char *en, int prompt,
                   int (*service_network)(void));

#endif
