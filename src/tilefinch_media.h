#ifndef HIKARI_TILEFINCH_MEDIA_H
#define HIKARI_TILEFINCH_MEDIA_H

#include <stddef.h>

/* One isolated Tilefinch reader page; no changes to the browser's offline library. */
enum { TF_PAGE_ID = 1, TF_INDEX_CAPACITY = 320, TF_HTML_CAPACITY = 1024 };
#define TF_STARTUP_URL "https://tilefinch.local/offline/article?id=1"
int tilefinch_media_document(const char *url, char html[TF_HTML_CAPACITY],
                             unsigned char index[TF_INDEX_CAPACITY], size_t *index_size);

#endif
