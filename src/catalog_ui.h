#ifndef HIKARI_CATALOG_UI_H
#define HIKARI_CATALOG_UI_H

#include "api.h"

enum LibraryList { WATCHING, PLANNED, COMPLETED, ON_HOLD, DROPPED, FAVORITES, HISTORY, SEARCH };
typedef int (*LoadPage)(const char *token, enum LibraryList list, int page, const char *query,
                        Catalog *catalog, int *has_next, int *total);
int catalog_ui_run(const Catalog *catalog, const Profile *profile, const char *version, int log_status,
                   const char *token, LoadPage load_page);

#endif
