#include "catalog_ui.h"
#include "catalog_shutdown.h"
#include "artwork.h"
#include "diagnostics.h"
#include "log.h"
#include "osk.h"
#include "home_hubs.h"
#include "https.h"
#include "power_state.h"
#include "ui_font.h"

#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <pspge.h>
#include <pspkernel.h>
#include <psppower.h>
#include <stdatomic.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 480, HEIGHT = 272, STRIDE = 512, FRAME_BYTES = STRIDE * HEIGHT * 4, ROWS = 6 };
enum { DISCOVER, LIBRARY, FIND, ACCOUNT, OPTIONS, TABS };
enum { IDLE, LOADING, LOADED, FAILED };
static const unsigned int background = 0xff211a15, panel = 0xff30251d,
    highlight = 0xff514434, accent = 0xffffbc70, white = 0xfffaf6f0, muted = 0xffc9b9a4;
static const char *const tabs[] = { "Обзор", "Мои списки", "Поиск", "Профиль", "Настройки" };
static const char *const tabs_en[] = { "Discover", "My lists", "Search", "Profile", "Settings" };
static const char *const shelves[] = { "Все подборки", "Рекомендации", "Сейчас смотрят", "Обсуждают" };
static const char *const shelves_en[] = { "Highlights", "Recommendations", "Popular now", "Discussed" };
static const char *const lists[] = { "Смотрю", "В планах", "Просмотрено", "Отложено", "Брошено", "Избранное", "История" };
static const char *const lists_en[] = { "Watching", "Planning", "Completed", "On hold", "Dropped", "Favorites", "History" };
static const unsigned int sections[] = { 0, DISCOVER_RECOMMENDED, DISCOVER_WATCHING, DISCOVER_DISCUSSING };
static unsigned int __attribute__((aligned(16))) display_list[4096];
static Catalog library, search_results, more_results;
enum { INFO, DESCRIPTION, COMMENTS, GALLERY, BOOKMARK, VIDEO, DETAIL_TABS };
enum { SET_LANGUAGE, SET_POSTERS, SET_SPOILERS, SET_HUBS, SET_CONTROLS, SET_DEBUG, SET_LOGOUT, SET_EXIT, OPTIONS_COUNT };

typedef struct { unsigned int color; short x, y, z, padding; } Vertex;
typedef struct { int status, page, next, total; size_t selected; } Page;
typedef struct {
    int tab, shelf, list, details, offset, displayed, log_status, option, notice;
    int detail_tab, detail_status, bookmark, bookmark_changed, comment_count, comment_page, reveal;
    int fullscreen, debug, controls, video_status, confirm_logout, history_changed;
    int episode_watch_error;
    int show_hubs, hub_selection, hub_notice, hub_mode;
    int wifi_recovering, history_warning, history_auth_warning, progress_warning, progress_read_error;
    int discovery_needs_reload;
    HubList hubs;
    Playback video;
    size_t screenshot, comment;
    const char *description, *description_next;
    Settings *settings;
    ReleaseDetails release;
    ReleaseComment comments[25];
    size_t selected;
    Page library, search, more;
    char query[256];
} View;

enum { FETCH_PAGE, FETCH_DETAILS, FETCH_COUNTS, FETCH_HISTORY };
typedef struct {
    SceUID thread;
    atomic_int cancelled, done;
    const CatalogActions *actions;
    const char *token;
    int kind, tab, release, number, next, total, status;
    HistoryEntry history;
    enum LibraryList list;
    char query[256];
    Profile profile;
    union { Catalog page; ReleaseDetails details; } data;
} CatalogFetch;

static CatalogFetch fetch = { .thread = -1 };

enum { PAGE_CACHE_LIMIT = 2, DETAIL_CACHE_LIMIT = 8 };
typedef struct {
    uint64_t expires;
    enum LibraryList list;
    int number, next, total;
    char query[256];
    Catalog data;
} CachedPage;
typedef struct { uint64_t expires; ReleaseDetails data; } CachedDetails;
static CachedPage page_cache[PAGE_CACHE_LIMIT];
static CachedDetails detail_cache[DETAIL_CACHE_LIMIT];
static unsigned int next_page_cache, next_detail_cache;

static void clear_catalog_cache(void)
{
    secret_clear(page_cache, sizeof(page_cache));
    secret_clear(detail_cache, sizeof(detail_cache));
    next_page_cache = next_detail_cache = 0;
}

static void reset_profile_view(View *view)
{
    clear_catalog_cache();
    secret_clear(&library, sizeof(library));
    secret_clear(&search_results, sizeof(search_results));
    secret_clear(&more_results, sizeof(more_results));
    view->library = view->search = view->more = (Page){0};
    view->details = view->fullscreen = view->history_changed = view->selected = 0;
    view->progress_read_error = 0;
    view->episode_watch_error = 0;
    secret_clear(&view->video, sizeof(view->video));
    secret_clear(&view->release, sizeof(view->release));
    secret_clear(view->comments, sizeof(view->comments));
}

static void reject_profile(View *view, Catalog *catalog, Profile *profile, const CatalogActions *actions)
{
    actions->bind_profile(0);
    *profile = (Profile){ .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
    /* Discovery can also contain account-specific recommendations. */
    secret_clear(catalog, sizeof(*catalog));
    catalog->unavailable = 1;
    view->discovery_needs_reload = 1;
    reset_profile_view(view);
    view->notice = -1;
}

static void apply_page(View *view, Page *page, Profile *profile, Catalog *remote,
                       const Catalog *data, int next, int total)
{
    *remote = *data;
    page->status = LOADED;
    page->next = next;
    page->total = total;
    if (view->tab == LIBRARY && total >= 0) {
        if (view->list < FAVORITES) profile->counts[view->list] = total;
        if (view->list == FAVORITES) profile->favorites = total;
    }
}

static void apply_details(View *view, const ReleaseDetails *details)
{
    view->release = *details;
    view->detail_status = LOADED;
    view->bookmark = details->list_status <= 5 ? details->list_status : 0;
}

static int restore_cached_page(View *view, Page *page, Profile *profile, Catalog *remote, enum LibraryList list)
{
    uint64_t now = sceKernelGetSystemTimeWide();
    const char *query = list == SEARCH ? view->query : "";
    for (unsigned int i = 0; i < PAGE_CACHE_LIMIT; ++i) {
        const CachedPage *entry = &page_cache[i];
        if (entry->expires > now && entry->list == list && entry->number == page->page && !strcmp(entry->query, query)) {
            apply_page(view, page, profile, remote, &entry->data, entry->next, entry->total);
            hikari_log("Catalog cache: list %d, page %d (RAM)", list, page->page);
            return 1;
        }
    }
    return 0;
}

static int restore_cached_details(View *view)
{
    uint64_t now = sceKernelGetSystemTimeWide();
    for (unsigned int i = 0; i < DETAIL_CACHE_LIMIT; ++i) {
        const CachedDetails *entry = &detail_cache[i];
        if (entry->expires > now && entry->data.release.id == view->video.release) {
            apply_details(view, &entry->data);
            hikari_log("Catalog cache: release %d (RAM)", view->video.release);
            return 1;
        }
    }
    return 0;
}

static void remember_fetch(void)
{
    uint64_t now = sceKernelGetSystemTimeWide();
    if (fetch.kind == FETCH_PAGE) {
        CachedPage *entry = &page_cache[next_page_cache++ % PAGE_CACHE_LIMIT];
        entry->list = fetch.list;
        entry->number = fetch.number;
        entry->next = fetch.next;
        entry->total = fetch.total;
        strcpy(entry->query, fetch.list == SEARCH ? fetch.query : "");
        entry->data = fetch.data.page;
        /* Personal lists include frequently changing history; keep them briefly. */
        entry->expires = now + (fetch.list < SEARCH ? 60000000ULL :
                                fetch.list == SEARCH ? 600000000ULL : 300000000ULL);
    } else if (fetch.kind == FETCH_DETAILS) {
        CachedDetails *entry = &detail_cache[next_detail_cache++ % DETAIL_CACHE_LIMIT];
        entry->data = fetch.data.details;
        entry->expires = now + 3600000000ULL;
    }
}

#define TR(ru, en) ui_string(view->settings, (ru), (en))

static void rectangle(short x, short y, short w, short h, unsigned int color)
{
    Vertex *vertices = sceGuGetMemory(2 * sizeof(*vertices));
    vertices[0] = (Vertex){ color, x, y, 0, 0 };
    vertices[1] = (Vertex){ color, x + w, y + h, 0, 0 };
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2, NULL, vertices);
}

static void init_display(View *view)
{
    diagnostics_trace(TRACE_MAIN, 0x103, 0);
    int gu_status = sceGuInit();
    diagnostics_trace(TRACE_MAIN, 0x104, gu_status);
    diagnostics_trace(TRACE_MAIN, 0x105, 0);
    sceGuStart(GU_DIRECT, display_list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)FRAME_BYTES, STRIDE);
    sceGuDispBuffer(WIDTH, HEIGHT, NULL, STRIDE);
    sceGuOffset(2048 - WIDTH / 2, 2048 - HEIGHT / 2);
    sceGuViewport(2048, 2048, WIDTH, HEIGHT);
    sceGuScissor(0, 0, WIDTH, HEIGHT);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_TEXTURE_2D);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuFinish();
    diagnostics_trace(TRACE_MAIN, 0x106, 0);
    diagnostics_trace(TRACE_MAIN, 0x107, 0);
    int sync_status = sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    diagnostics_trace(TRACE_MAIN, 0x108, sync_status);
    view->offset = FRAME_BYTES;
    view->displayed = 0;
}

static const char *title(const View *view, const Release *release)
{
    if (release->title[0] && (!release->title_ru[0] || TR("", "1")[0])) return release->title;
    return release->title_ru;
}

static void present(View *view)
{
    diagnostics_trace(TRACE_MAIN, 0x109, 0);
    int vblank_status = sceDisplayWaitVblankStart();
    diagnostics_trace(TRACE_MAIN, 0x110, vblank_status);
    view->offset = (int)(uintptr_t)sceGuSwapBuffers();
    diagnostics_trace(TRACE_MAIN, 0x111, view->offset);
    if (!view->displayed) {
        sceGuDisplay(GU_TRUE);
        view->displayed = 1;
    }
    int final_vblank = sceDisplayWaitVblankStart();
    diagnostics_trace(TRACE_MAIN, 0x112, final_vblank);
}

int startup_screen(const Settings *settings, const char *ru, const char *en, int prompt,
                   int (*service_network)(void))
{
    if (power_state_exit_requested() || osk_display_owned()) return -1;
    if (ui_font_init() != 0) return -1;
    static View view;
    init_display(&view);
    sceGuStart(GU_DIRECT, display_list);
    sceGuClearColor(background);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    rectangle(26, 54, 428, 164, panel);
    rectangle(26, 54, 4, 164, accent);
    if (prompt) rectangle(47, 153, 385, 39, highlight);
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    ui_font_target(view.offset);
    ui_font_text(48, 72, 380, 1, accent, "Hikari");
    ui_font_text(48, 113, 380, 1, white, ui_string(settings, ru, en));
    if (prompt) {
        ui_font_text(58, 160, 362, 0, white, prompt == 1 ?
            ui_string(settings, "X  Почта и пароль", "X  Email and password") :
            ui_string(settings, "START  Закрыть приложение", "START  Close application"));
        if (prompt == 1) {
            ui_font_text(48, 197, 380, 0, muted,
                ui_string(settings, "Пароль может быть виден в клавиатуре PSP", "The PSP keyboard may display your password"));
            ui_font_text(48, 228, 380, 0, muted, ui_string(settings, "START: отменить вход", "START: cancel sign-in"));
        }
    }
    present(&view);
    int result = 0;
    if (prompt) {
        unsigned int previous = 0xffffffffu;
        while (!power_state_exit_requested()) {
            if (service_network && service_network()) { result = -1; break; }
            SceCtrlData pad;
            if (sceCtrlReadBufferPositive(&pad, 1) <= 0) continue;
            unsigned int pressed = pad.Buttons & ~previous;
            previous = pad.Buttons;
            if (pressed & PSP_CTRL_START) { result = -1; break; }
            if (prompt == 1 && (pressed & PSP_CTRL_CROSS)) {
                do { sceCtrlReadBufferPositive(&pad, 1); }
                while ((pad.Buttons & PSP_CTRL_CROSS) && !power_state_exit_requested());
                break;
            }
        }
    }
    sceGuTerm();
    return power_state_exit_requested() ? -1 : result;
}

static size_t visible_releases(const Catalog *catalog, unsigned int mask, const Release **items)
{
    size_t count = 0;
    for (size_t i = 0; i < catalog->count; ++i)
        if (!mask || (catalog->items[i].sections & mask)) items[count++] = &catalog->items[i];
    return count;
}

static void draw_image(View *view, int x, int y, int width, int height)
{
    if (view->wifi_recovering) return;
    int state = artwork_state();
    if (state == ART_READY) artwork_draw(view->offset, x, y, width, height);
    else if (state != ART_EMPTY) ui_font_text(x + 5, y + height / 2 - 7, width - 10, 0, muted,
        state == ART_LOADING ? TR("Загрузка…", "Loading…") : TR("Нет изображения", "Unavailable"));
}

static void render_debug(View *view)
{
    HeapStats heap = diagnostics_heap(0);
    ArtworkStats art = view->wifi_recovering ? (ArtworkStats){0} : artwork_stats();
    char line[150];
    snprintf(line, sizeof(line), "Heap: %u / %u KiB   %s: %u KiB", (unsigned)(heap.used / 1024),
             (unsigned)(heap.reserved / 1024), TR("пик выборки", "sampled peak"), (unsigned)(heap.peak / 1024));
    ui_font_text(24, 97, 432, 0, white, line);
    snprintf(line, sizeof(line), "%s: %u KiB   %s: %u KiB", TR("Память PSP свободна", "System RAM free"),
             (unsigned)(sceKernelTotalFreeMemSize() / 1024), TR("макс. блок", "largest block"),
             (unsigned)(sceKernelMaxFreeMemSize() / 1024));
    ui_font_text(24, 116, 432, 0, white, line);
    snprintf(line, sizeof(line), "VRAM: %u / %u KiB   cJSON %s: %u KiB", FRAME_BYTES * 2 / 1024,
             (unsigned)(sceGeEdramGetSize() / 1024), TR("пик", "peak"), (unsigned)(api_json_peak() / 1024));
    ui_font_text(24, 135, 432, 0, white, line);
    snprintf(line, sizeof(line), "%s: %u KiB   %s: %d MHz", TR("Буферы JPEG", "Decoded JPEG buffers"),
             (unsigned)(art.image_bytes / 1024), "CPU", scePowerGetCpuClockFrequencyInt());
    ui_font_text(24, 154, 432, 0, white, line);
    snprintf(line, sizeof(line), "%s: %u   %s: %u   %s: %u", TR("Чтения кэша", "Disk hits"), art.hits,
             TR("Запросы JPEG", "JPEG requests"), art.downloads, TR("Ошибки", "Failures"), art.failures);
    ui_font_text(24, 173, 432, 0, white, line);
    snprintf(line, sizeof(line), "%s: %u KiB   %s: %d%%", TR("JPEG получено", "JPEG received"),
             (unsigned)(art.network_bytes / 1024), TR("Батарея", "Battery"), scePowerGetBatteryLifePercent());
    ui_font_text(24, 192, 432, 0, white, line);
    if (view->notice) ui_font_text(24, 213, 432, 0, accent, TR("Снимок записан в hikari.log", "Snapshot written to hikari.log"));
}

static void render_video(View *view, const Profile *profile, HistoryPlayback policy)
{
    Playback *video = &view->video;
    static const char *const ru[] = { "Озвучка", "Источник", "Серия", "Плеер" };
    static const char *const en[] = { "Dub", "Source", "Episode", "Player" };
    ui_font_text(25, 97, 430, 0, accent, TR(ru[video->level], en[video->level]));
    if (profile->id <= 0) {
        ui_font_wrap(25, 125, 425, 3, white,
            TR("Для просмотра подтвердите свой ID: Профиль → SELECT.",
               "To watch, verify your ID: Profile → SELECT."));
        return;
    }
    if (view->wifi_recovering) {
        ui_font_text(25, 125, 420, 0, white, TR("Подождите восстановления Wi-Fi…", "Waiting for Wi-Fi…"));
        return;
    }
    if (view->progress_read_error) {
        ui_font_text(25, 125, 420, 0, accent, TR("Позиция недоступна. X: повторить", "Progress unavailable. X: retry"));
        return;
    }
    if (video->level == VIDEO_PLAYER) {
        ui_font_text(25, 121, 420, 0, accent,
                     TR("Нативный плеер Hikari", "Hikari native player"));
        if (policy == HISTORY_WAIT_STORAGE || policy == HISTORY_UNAVAILABLE) {
            ui_font_wrap(25, 150, 425, 3, accent, policy == HISTORY_WAIT_STORAGE ?
                TR("Очередь истории полна. Для запуска дождитесь записи на карту.",
                   "History queue full. Wait for it to save to storage before playing.") :
                TR("Дождитесь проверки профиля и загрузки истории.", "Wait for profile verification and history loading."));
            return;
        }
        if (policy == HISTORY_REPLACE_OLDEST && view->video_status != -1)
            ui_font_text(25, 147, 425, 0, accent,
                TR("Запуск может вытеснить старейшую запись из очереди", "Playback may replace the oldest pending history entry"));
        const char *message = "";
        switch (view->video_status) {
        case -1: message = TR("Проверяем поток и ждём первые сегменты. O: назад.",
                              "Checking stream and waiting for the first segments. O: back."); break;
        case VIDEO_SOURCE_ERROR: message = TR("У источника нет доступной ссылки для этого плеера", "No usable link for this player"); break;
        case VIDEO_PLAYER_MISSING: message = TR("Нативный видеоплеер недоступен",
                                                 "Native video player unavailable"); break;
        case VIDEO_LAUNCH_ERROR: message = TR("Не удалось воспроизвести поток", "Could not play the stream"); break;
        case VIDEO_HUB_REQUIRED: message = TR("Поток слишком тяжёл для PSP. Нужен домашний хаб или другой источник.",
                                              "Stream is too demanding for PSP. Use the home hub or choose another source."); break;
        case VIDEO_HUB_ERROR: message = TR("Домашний хаб не подготовил видео. Проверьте его журнал.",
                                            "Home hub could not prepare the video. Check its log."); break;
        case VIDEO_PROVIDER_PAGE: message = TR("Kodik прислал страницу плеера. Добавьте домашний хаб или выберите другой источник.",
                                               "Kodik returned a player page. Pair a home hub or choose another source."); break;
        }
        ui_font_wrap(25, 176, 425, 3, muted, *message ? message :
            TR("X: пауза  ←/→: перемотка  □: шкала  △: формат  O: назад.",
               "X: pause  Left/right: seek  Square: controls  Triangle: aspect  O: back."));
    } else if (view->video_status == LOADING) {
        ui_font_text(25, 125, 420, 0, white, TR("Загрузка…", "Loading…"));
    } else if (video->count <= 0) {
        ui_font_text(25, 125, 420, 0, white, video->count < 0 ?
                     TR("Запрос не удался. X: повторить", "Request failed. X: retry") :
                     TR("Нет доступных вариантов", "No options available"));
    } else {
        int first = video->selected / 5 * 5;
        if (view->episode_watch_error)
            ui_font_text(178, 97, 275, 0, accent, view->episode_watch_error == 2 ?
                TR("История в очереди. Подождите.", "Wait for history to sync.") : view->episode_watch_error == 3 ?
                TR("Не удалось сохранить историю", "Could not save history") :
                TR("Отметка не отправлена. □ повторить", "Mark not sent. □ retry"));
        for (int i = first; i < first + 5 && i < video->count; ++i) {
            const VideoChoice *choice = &video->choices[i];
            int y = 118 + (i - first) * 21;
            unsigned color = i == video->selected ? accent : white;
            ui_font_text(25, y, video->level == VIDEO_EPISODE ? 230 : 420, 0, color, choice->name);
            if (video->level == VIDEO_EPISODE) {
                char time[32];
                snprintf(time, sizeof(time), "%02u:%02u", choice->seconds / 60, choice->seconds % 60);
                ui_font_text(259, y, 133, 0, color, choice->watched ? TR("Просмотрено", "Watched") :
                             choice->seconds ? TR("Начато", "Started") : TR("Не просмотрено", "Unwatched"));
                if (choice->seconds) ui_font_text(395, y, 70, 0, color, time);
            }
        }
        if (video->level == VIDEO_EPISODE && view->notice < 0)
            ui_font_text(25, 224, 430, 0, accent, TR("Не удалось сохранить отметку", "Could not save status"));
    }
}

static void render_details(View *view, const Release *summary, const Profile *profile, HistoryPlayback policy)
{
    const ReleaseDetails *detail = &view->release;
    const Release *release = detail->release.id && (detail->release.title[0] || detail->release.title_ru[0]) ?
        &detail->release : summary;
    char label[192];
    if (view->detail_tab == INFO) {
        draw_image(view, 21, 99, 92, 130);
        ui_font_text(124, 99, 328, 1, white, title(view, release));
        if (view->detail_status == LOADING)
            snprintf(label, sizeof(label), "%s", TR("Загрузка…", "Loading…"));
        else if (detail->rating > 0)
            snprintf(label, sizeof(label), "%s %.2f  (%d)", TR("Оценка", "Rating"), detail->rating, detail->votes);
        else snprintf(label, sizeof(label), "%s", TR("Оценка не указана", "No rating available"));
        ui_font_text(124, 128, 320, 0, accent, label);
        snprintf(label, sizeof(label), "%s: %s   ID: %d", TR("Год", "Year"), release->year[0] ? release->year : "—", release->id);
        ui_font_text(124, 149, 320, 0, muted, label);
        snprintf(label, sizeof(label), "%s: %d / %d   %s: %d", TR("Серии", "Episodes"), release->episodes_released,
                 release->episodes_total, TR("Комментарии", "Comments"), detail->comments);
        ui_font_text(124, 168, 320, 0, muted, label);
        ui_font_text(124, 187, 320, 0, muted, detail->studio);
        ui_font_text(124, 208, 320, 0, muted, view->detail_status == FAILED ?
            TR("Данные карточки недоступны", "Release details unavailable") : detail->genres);
    } else if (view->detail_tab == DESCRIPTION) {
        const char *value = view->description ? view->description : detail->description;
        view->description_next = ui_font_wrap(25, 102, 430, 7, white,
            *value ? value : TR("Нет описания", "No description"));
        if (!*value) view->description_next = NULL;
    } else if (view->detail_tab == COMMENTS) {
        if (view->comment_count <= 0) {
            ui_font_text(25, 113, 430, 1, white, view->comment_count == -2 ? TR("Загрузка…", "Loading…") :
                view->comment_count < 0 ? TR("Комментарии недоступны", "Comments unavailable") :
                TR("Нет комментариев на странице", "No comments on this page"));
        } else {
            const ReleaseComment *comment = &view->comments[view->comment];
            snprintf(label, sizeof(label), "%s  %u/%d   %s %d", comment->author,
                (unsigned int)view->comment + 1, view->comment_count, TR("Стр.", "Page"), view->comment_page + 1);
            ui_font_text(25, 103, 430, 0, accent, label);
            ui_font_wrap(25, 128, 430, 5, white,
                comment->spoiler && view->settings->hide_spoilers && !view->reveal ?
                TR("Спойлер. X: показать", "Spoiler. X: reveal") : comment->message);
        }
    } else if (view->detail_tab == GALLERY) {
        if (!detail->screenshot_count) ui_font_text(25, 113, 430, 1, white, view->detail_status == FAILED ?
            TR("Скриншоты недоступны", "Screenshots unavailable") : TR("Нет скриншотов", "No screenshots"));
        else {
            draw_image(view, 80, 96, 320, 133);
            snprintf(label, sizeof(label), "%u / %u", (unsigned int)view->screenshot + 1, (unsigned int)detail->screenshot_count);
            ui_font_text(25, 104, 72, 0, white, label);
        }
    } else if (view->detail_tab == VIDEO) {
        render_video(view, profile, policy);
    } else {
        for (int i = 0; i <= 5; ++i) {
            snprintf(label, sizeof(label), "%s %s", view->bookmark == i ? ">" : " ",
                i ? TR(lists[i - 1], lists_en[i - 1]) : TR("Убрать из списка", "Remove from list"));
            ui_font_text(26, 98 + i * 21, 265, 0, view->bookmark == i ? accent : white, label);
        }
        if (view->notice) ui_font_wrap(285, 110, 155, 4, accent, view->notice > 0 ?
            TR("Список обновлён", "List updated") : TR("Не удалось сохранить", "Could not save"));
    }
}

static void render_account(const View *view, const Profile *profile)
{
    char label[128];
    ui_font_text(26, 100, 420, 1, white, profile->login[0] ? profile->login : TR("Мой профиль", "My profile"));
    if (profile->id <= 0) {
        ui_font_text(26, 130, 420, 0, accent, TR("Профиль ещё не подтверждён", "Profile not verified yet"));
        ui_font_wrap(26, 155, 420, 2, muted,
            TR("Введите ID своего профиля Anixart. Проверим, что он принадлежит текущему сеансу.",
               "Enter your Anixart profile ID. We will verify it belongs to the current session."));
        if (view->notice < 0) ui_font_text(26, 197, 420, 0, accent, TR("Не удалось подтвердить профиль", "Could not verify profile"));
        ui_font_text(26, 214, 420, 0, white, TR("SELECT  Проверить ID профиля", "SELECT  Verify profile ID"));
        return;
    }
    snprintf(label, sizeof(label), "ID Anixart %d", profile->id);
    ui_font_text(26, 130, 190, 0, white, label);
    ui_font_text(225, 130, 230, 0, muted, profile->sponsor ?
        TR("Подтверждён / Спонсор", "Verified / Sponsor") : TR("Профиль подтверждён", "Profile verified"));
    if (profile->rating >= 0)
        snprintf(label, sizeof(label), "%s: %d", TR("Рейтинг", "Rating"), profile->rating);
    else label[0] = 0;
    ui_font_text(26, 149, 190, 0, muted, label);
    if (profile->watched >= 0) {
        snprintf(label, sizeof(label), "%s: %d", TR("Просмотрено серий", "Episodes watched"), profile->watched);
        ui_font_text(225, 149, 230, 0, muted, label);
    }
    for (int i = 0; i <= FAVORITES; ++i) {
        int total = i == FAVORITES ? profile->favorites : profile->counts[i];
        char value[16] = "—";
        if (total >= 0) snprintf(value, sizeof(value), "%d", total);
        snprintf(label, sizeof(label), "%s: %s", TR(lists[i], lists_en[i]), value);
        ui_font_text(26 + (i % 3) * 144, 174 + (i / 3) * 19, 144, 0, muted, label);
    }
    ui_font_text(26, 214, 140, 0, accent, TR("X  Мои списки", "X  My lists"));
    if (view->notice < 0) ui_font_text(174, 214, 280, 0, accent, TR("Не удалось подтвердить профиль", "Could not verify profile"));
    else ui_font_text(174, 214, 280, 0, muted, TR("SELECT  Проверить другой ID", "SELECT  Verify another ID"));
}

static void render(View *view, const Profile *profile, const HistoryStore *history, const char *version,
                   const Release **items,
                   size_t count, size_t selected, const Page *page, const Catalog *source)
{
    size_t start = selected / ROWS * ROWS;
    size_t end = start + ROWS < count ? start + ROWS : count;
    int list_content = view->tab < ACCOUNT && !view->details && (!page || page->status == LOADED);
    sceGuStart(GU_DIRECT, display_list);
    sceGuClearColor(view->fullscreen && !view->debug ? 0xff000000 : background);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    if (view->fullscreen && !view->debug) {
        sceGuFinish();
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
        ui_font_target(view->offset);
        draw_image(view, 0, 0, WIDTH, HEIGHT);
        present(view);
        return;
    }
    rectangle(0, 0, WIDTH, 57, panel);
    rectangle(0, 56, WIDTH, 1, highlight);
    rectangle(14 + view->tab * 93, 54, 86, 3, accent);
    rectangle(12 + view->tab * 93, 32, 90, 21, highlight);
    rectangle(0, 240, WIDTH, 32, panel);
    if (view->debug || view->details || view->tab == ACCOUNT || !list_content || !count) {
        rectangle(14, 91, 452, 143, panel);
    } else {
        for (size_t i = start; i < end; ++i) {
            short y = (short)(88 + (i - start) * 25);
            rectangle(14, y, view->settings->list_posters ? 331 : 452, 22, i == selected ? highlight : panel);
            if (i == selected) rectangle(14, y, 3, 22, accent);
        }
        if (view->settings->list_posters) rectangle(351, 88, 115, 146, panel);
        if (count > ROWS) {
            short track = view->settings->list_posters ? 340 : 461;
            short thumb = (short)(146 * ROWS / count);
            if (thumb < 10) thumb = 10;
            short top = (short)(88 + (146 - thumb) * selected / (count - 1));
            rectangle(track, 88, 3, 146, panel);
            rectangle(track, top, 3, thumb, accent);
        }
    }
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    ui_font_target(view->offset);
    ui_font_text(14, 4, 120, 1, accent, "Hikari");
    ui_font_text(403, 9, 64, 0, muted, version);
    int pending = history_pending_count(history, profile->id);
    if (pending && !view->wifi_recovering) {
        char status[80];
        snprintf(status, sizeof(status), TR("История в очереди (%d)", "History pending (%d)"), pending);
        ui_font_text(106, 9, 285, 0, pending == HISTORY_QUEUE_LIMIT ? accent : muted, status);
    } else if (view->wifi_recovering)
        ui_font_text(220, 9, 172, 0, muted, TR("Восстанавливаем Wi-Fi…", "Restoring Wi-Fi…"));
    for (int i = 0; i < TABS; ++i)
        ui_font_text(17 + i * 93, 34, 86, 0, i == view->tab ? white : muted, TR(tabs[i], tabs_en[i]));

    const char *heading = view->tab == DISCOVER ? TR(shelves[view->shelf], shelves_en[view->shelf]) :
        view->tab == LIBRARY ? TR(lists[view->list], lists_en[view->list]) : view->tab == FIND ? view->query :
        view->tab == ACCOUNT ? TR("Аккаунт Anixart", "Anixart account") : TR("Настройки", "Preferences");
    static const char *const detail_ru[] = { "О тайтле", "Описание", "Комментарии", "Скриншоты", "Добавить в список", "Смотреть" };
    static const char *const detail_en[] = { "About", "Description", "Comments", "Screenshots", "Add to list", "Watch" };
    ui_font_text(14, 62, 300, 1, white, view->controls ? TR("Управление", "Controls") : view->debug ? "Debug" : view->details ?
                 TR(detail_ru[view->detail_tab], detail_en[view->detail_tab]) : heading);
    char label[128];
    const char *footer = TR("X открыть   L/R раздел   ←/→ подборка", "X open   L/R tabs   Left/right shelf");
    if (view->controls) {
        const char *const ru[] = { "X  Открыть или подтвердить     O  Назад",
            "L/R  Переключить раздел или вкладку тайтла",
            "←/→  Подборка или список     ↑/↓  Выбор",
            "□/△  Страницы списков и комментариев",
            "SELECT  Обновить список или серии из Anixart",
            "Плеер  X пауза   ←/→ 10 с   □ шкала   △ формат" };
        const char *const en[] = { "X  Open or confirm     O  Back",
            "L/R  Switch main tabs or release sections",
            "Left/right  Shelf or list     Up/down  Select",
            "□/△  List and comment pages",
            "SELECT  Refresh lists or episodes from Anixart",
            "Player  X pause   Left/right 10s   □ HUD   △ aspect" };
        for (int i = 0; i < 6; ++i) ui_font_text(25, 99 + i * 21, 430, 0, i ? muted : white, TR(ru[i], en[i]));
        ui_font_text(14, 240, 452, 0, muted, TR("O назад   START настройки", "O back   START settings"));
        present(view);
        return;
    } else if (view->debug) {
        render_debug(view);
        ui_font_text(14, 240, 452, 0, muted, TR("X: снимок в журнал  □: сброс пика heap  O: назад", "X: log snapshot  □: reset heap peak  O: back"));
        present(view);
        return;
    } else if (view->details) {
        HistoryPlayback policy = HISTORY_ALLOW;
        if (view->detail_tab == VIDEO && view->video.level == VIDEO_PLAYER)
            policy = history_playback_policy(history, profile->id, view->video.release);
        render_details(view, items[selected], profile, policy);
        footer = TR("L/R: раздел  Вверх/вниз: листать  O: назад", "L/R: section  Up/down: browse  O: back");
        if (view->detail_tab == BOOKMARK) footer = TR("L/R: раздел  Вверх/вниз: список  X: сохранить", "L/R: section  Up/down: list  X: save");
        if (view->detail_tab == INFO) footer = TR("L/R: раздел  X: смотреть  △: в список  O: назад", "L/R: section  X: watch  △: add to list  O: back");
        if (view->detail_tab == GALLERY) footer = TR("L/R: раздел  X: полный экран  O: назад", "L/R: section  X: fullscreen  O: back");
        if (view->detail_tab == VIDEO) footer = TR("L/R: раздел  Вверх/вниз: выбор  X: далее  O: назад", "L/R: section  Up/down: select  X: next  O: back");
        if (view->detail_tab == VIDEO && view->video.level == VIDEO_EPISODE)
            footer = TR("□ отметка Anixart   X плеер   O назад", "□ Anixart watched   X player   O back");
        if (view->detail_tab == VIDEO && view->video.level == VIDEO_PLAYER)
            footer = policy == HISTORY_WAIT_STORAGE || policy == HISTORY_UNAVAILABLE || view->wifi_recovering ||
                     view->progress_warning || view->video_status == -1 ?
                TR("O: назад", "O: back") : TR("X: запустить  O: назад", "X: play  O: back");
        if (view->detail_tab == VIDEO && view->progress_read_error)
            footer = TR("X: повторить чтение  O: назад", "X: retry reading  O: back");

    } else if (view->show_hubs) {
        ui_font_text(25, 91, 430, 0, white, TR("Домашние хабы в порядке подключения", "Home hubs in connection order"));
        for (int i = 0; i < view->hubs.count; ++i) {
            snprintf(label, sizeof(label), "%d. %s", i + 1, view->hubs.entries[i].host);
            ui_font_text(25, 114 + i * 20, 430, 0, i == view->hub_selection ? accent : muted, label);
        }
        if (!view->hubs.count) ui_font_text(25, 114, 430, 0, muted, TR("Хабы не добавлены", "No hubs paired"));
        const char *mode = view->hub_mode == HUB_HOME ? TR("Домашний по IP", "Home by IP") :
                           view->hub_mode == HUB_OPEN ? TR("Открытый HTTPS", "Open HTTPS") : TR("Закрытый HTTPS", "Closed HTTPS");
        snprintf(label, sizeof(label), "%s: %s", TR("←/→ Тип", "Left/right type"), mode);
        ui_font_text(25, 180, 430, 0, muted, label);
        if (view->hub_notice) ui_font_text(25, 210, 430, 0, accent, view->hub_notice == 1 ?
            TR("Неверные данные или список заполнен", "Invalid pairing details or list is full") : view->hub_notice == 2 ?
            TR("Не удалось прочитать или сохранить хабы", "Could not read or save hubs") :
            TR("Хаб отклонил подключение. Проверьте IP, режим и код.", "Hub connection failed. Check address, mode and code."));
        footer = TR("X: добавить  △: первым  □: удалить  O: назад", "X: add  △: make first  □: remove  O: back");
    } else if (view->tab == OPTIONS) {
        const char *language = view->settings->language == LANGUAGE_SYSTEM ? TR("Системный", "System") :
                               view->settings->language == LANGUAGE_RUSSIAN ? "Русский" : "English";
        const char *yes = TR("Вкл.", "On"), *no = TR("Выкл.", "Off");
        const char *values[] = { language, view->settings->list_posters ? yes : no, view->settings->hide_spoilers ? yes : no, "", "", "", "", "" };
        const char *const ru[] = { "Язык", "Постеры в списках", "Скрывать спойлеры", "Домашние хабы", "Управление", "Debug: память и ресурсы", "Выйти из аккаунта", "Закрыть Hikari" };
        const char *const en[] = { "Language", "List posters", "Hide spoilers", "Home hubs", "Controls", "Debug: memory and resources", "Sign out", "Close Hikari" };
        for (int i = 0; i < OPTIONS_COUNT; ++i) {
            ui_font_text(25, 91 + i * 16, 260, 0, i == view->option ? accent : white, TR(ru[i], en[i]));
            ui_font_text(290, 91 + i * 16, 140, 0, muted, values[i]);
        }
        if (view->confirm_logout) ui_font_text(25, 218, 430, 0, accent,
            TR("Удалить сеанс на PSP? X: выйти  O: отмена", "Remove session on PSP? X: sign out  O: cancel"));
        else if (view->notice) ui_font_text(25, 218, 430, 0, accent, view->notice < 0 ?
            TR("Не удалось удалить сеанс", "Could not remove session") : TR("Настройки не записаны", "Could not save settings"));
        footer = TR("L/R: раздел  Вверх/вниз: выбор  X: изменить или закрыть", "L/R: tab  Up/down: select  X: change or close");
    } else if (view->tab == ACCOUNT) {
        render_account(view, profile);
        footer = profile->id > 0 ?
            TR("L/R: раздел  X: мои списки  △: обновить статистику", "L/R: tab  X: my lists  △: refresh stats") :
            TR("L/R раздел   SELECT проверить ID", "L/R tabs   SELECT verify ID");
    } else if (view->tab == LIBRARY && profile->id <= 0) {
        ui_font_wrap(26, 111, 421, 3, white,
            TR("Для доступа к спискам подтвердите ID: Профиль → SELECT.",
               "To open your lists, verify your ID: Profile → SELECT."));
    } else if (page && page->status != LOADED) {
        const char *message = page->status == LOADING ? TR("Загрузка…", "Loading…") : page->status == FAILED ?
            TR("Не удалось загрузить данные", "Could not load data") : TR("Нажмите X, чтобы найти тайтл", "Press X to search");
        ui_font_text(26, 111, 421, 1, white, message);
        if (page->status == FAILED) ui_font_text(26, 148, 421, 0, muted, TR("X: повторить запрос", "X: retry"));
    } else if (!count) {
        const char *empty = view->tab == FIND ? TR("Ничего не найдено", "No results") :
            view->tab == LIBRARY ? TR("В этом списке нет тайтлов", "No titles in this list") :
            source->unavailable ? TR("Обзор сейчас недоступен", "Discovery unavailable") : TR("Здесь пока пусто", "Nothing here yet");
        ui_font_text(26, 111, 421, 1, white, empty);
        if (view->tab == DISCOVER && view->shelf == 1)
            ui_font_text(26, 146, 421, 0, muted, TR("Anixart пока не прислал рекомендации", "Anixart hasn't sent recommendations yet"));
    } else {
        for (size_t i = start; i < end; ++i) {
            const Release *release = items[i];
            int y = (int)(90 + (i - start) * 25);
            ui_font_text(25, y, view->settings->list_posters ? 275 : 360, 0, i == selected ? white : muted, title(view, release));
            ui_font_text(view->settings->list_posters ? 304 : 413, y, 42, 0, muted, release->year);
        }
        if (view->settings->list_posters) draw_image(view, 354, 91, 109, 140);
        if (page && page->total >= 0)
            snprintf(label, sizeof(label), TR("Стр. %d | всего %d", "Page %d | total %d"), page->page + 1, page->total);
        else if (page && (page->page || page->next))
            snprintf(label, sizeof(label), "%s %d%s", TR("Стр.", "Page"), page->page + 1, page->next ? " +" : "");
        else snprintf(label, sizeof(label), "%u-%u / %u%s", (unsigned int)(start + 1),
                      (unsigned int)end, (unsigned int)count, source->truncated ? "+" : "");
        ui_font_text(315, 67, 151, 0, muted, label);
    }
    if (!view->details && view->tab == LIBRARY) footer = TR("X открыть   L/R раздел   ←/→ список", "X open   L/R tabs   Left/right list");
    if (!view->details && view->tab == FIND) footer = TR("X открыть   L/R раздел   SELECT поиск", "X open   L/R tabs   SELECT search");
    ui_font_text(14, 240, 452, 0, view->log_status < 0 ? accent : muted, footer);
    if (view->progress_warning) {
        ui_font_text(14, 256, 432, 0, accent,
            TR("Позиция не сохранена. Повторяем запись…", "Progress not saved. Retrying…"));
    } else if (view->history_auth_warning || view->history_warning) {
        ui_font_text(14, 256, 432, 0, accent, view->history_auth_warning ?
            TR("История ждёт проверки профиля или входа", "History pending: verify profile or sign in") :
            TR("Хранилище истории недоступно. Повторяем…", "History storage unavailable. Retrying…"));
    } else if (view->log_status < 0) {
        snprintf(label, sizeof(label), "Log I/O: 0x%08X", (unsigned int)view->log_status);
        ui_font_text(14, 256, 432, 0, accent, label);
    } else if (view->details && view->detail_tab == COMMENTS) {
        ui_font_text(14, 256, 452, 0, muted, TR("□/△ страницы комментариев", "□/△ comment pages"));
    } else if (view->details && view->detail_tab == VIDEO && view->video.level == VIDEO_EPISODE) {
        ui_font_text(14, 256, 452, 0, muted, TR("SELECT обновить отметки с сервера", "SELECT refresh watched episodes from server"));
    } else if (!view->details && page && page->status == LOADING) {
        ui_font_text(14, 256, 452, 0, muted, TR("O отменить   L/R другой раздел", "O cancel   L/R another tab"));
    } else if (!view->details && ((page && page->status == LOADED) || view->tab == DISCOVER)) {
        ui_font_text(14, 256, 432, 0, muted, view->tab == LIBRARY ?
            TR("□/△ страницы   SELECT обновить   START настройки", "□/△ pages   SELECT refresh   START settings") :
            TR("□/△ страницы   START настройки", "□/△ pages   START settings"));
    }
    present(view);
}

static int fetch_cancelled(void *context)
{
    CatalogFetch *job = context;
    return power_state_exit_requested() || atomic_load(&job->cancelled);
}

static int fetch_catalog(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    /* The worker owns the API and JSON parser until the UI joins it. */
    https_api_interrupt_with(fetch_cancelled, &fetch);
    if (fetch.kind == FETCH_PAGE) {
        fetch.status = fetch.actions->page(fetch.token, fetch.list, fetch.number, fetch.query,
                                           &fetch.data.page, &fetch.next, &fetch.total);
    } else if (fetch.kind == FETCH_HISTORY) {
        fetch.status = fetch.actions->record_history(fetch.token, fetch.history.release,
                                                     fetch.history.source, fetch.history.episode);
    } else if (fetch.kind == FETCH_DETAILS) {
        fetch.status = fetch.actions->details(fetch.token, fetch.release, &fetch.data.details);
    } else {
        Profile *profile = &fetch.profile;
        fetch.status = PROFILE_UNAVAILABLE;
        if (profile->id > 0 && !fetch_cancelled(&fetch))
            fetch.status = fetch.actions->profile(fetch.token, profile->id, profile);
        for (int i = 0; i <= FAVORITES && fetch.status == PROFILE_CONFIRMED && !fetch_cancelled(&fetch); ++i) {
            int *count = i == FAVORITES ? &profile->favorites : &profile->counts[i];
            if (*count >= 0) continue;
            int next, total;
            int rc = fetch.actions->page(fetch.token, (enum LibraryList)i, 0, NULL, &fetch.data.page, &next, &total);
            if (rc == CATALOG_AUTH_REQUIRED) fetch.status = PROFILE_AUTH_REQUIRED;
            else if (rc == 0) {
                if (total >= 0) *count = total;
                else if (!next) *count = (int)fetch.data.page.count;
            }
        }
    }
    https_api_interrupt_with(NULL, NULL);
    atomic_store(&fetch.done, 1);
    return 0;
}

static void finish_fetch(void)
{
    if (fetch.thread < 0) return;
    sceKernelWaitThreadEnd(fetch.thread, NULL);
    sceKernelDeleteThread(fetch.thread);
    fetch.thread = -1;
    fetch.token = NULL;
    secret_clear(&fetch.data, sizeof(fetch.data));
    secret_clear(&fetch.profile, sizeof(fetch.profile));
    secret_clear(fetch.query, sizeof(fetch.query));
}

static int persist_history(HistoryStore *history, View *view)
{
    const char *executable = view->settings->executable;
    int rc = history->dirty ? history_store_persist(history, executable) : history_store_reload(history, executable);
    if (rc) {
        if (!view->history_warning) hikari_log("Record history: local outbox unavailable, keeping RAM state");
        view->history_warning = 1;
    } else view->history_warning = 0;
    return rc;
}

typedef struct {
    HistoryStore *store;
    View *view;
    const Playback *video;
} HistoryStart;

static void record_playback_start(void *context)
{
    HistoryStart *start = context;
    if (start->store->profile <= 0) return;
    const Playback *video = start->video;
    int dropped = history_queue_push(&start->store->queue, video->release, video->source, video->episode);
    start->store->dirty = 1;
    if (!power_state_video_interrupted()) {
        persist_history(start->store, start->view);
        if (dropped) hikari_log("Record history: queue full, dropped release %d", dropped);
    }
}

static void finish_history_fetch(View *view, HistoryStore *history, uint64_t *retry_at)
{
    /* A response already received before cancellation still confirms the write. */
    finish_fetch();
    history_queue_finish(&history->queue, fetch.number, fetch.status, sceKernelGetSystemTimeWide());
    if (fetch.status == HISTORY_AUTH_REQUIRED) {
        view->history_auth_warning = 1;
        hikari_log("Record history: outbox retained, sign-in required to retry");
    }
    if (fetch.status != HISTORY_RECORDED) return;
    history->dirty = 1;
    *retry_at = 0;
    for (unsigned int i = 0; i < PAGE_CACHE_LIMIT; ++i)
        if (page_cache[i].list == HISTORY) page_cache[i].expires = 0;
    if (view->list == HISTORY) {
        if (view->tab == LIBRARY && view->details) view->history_changed = 1;
        else if (view->library.status == LOADED) view->library = (Page){0};
    }
}

static int start_fetch(int kind, const View *view, const Profile *profile, enum LibraryList list, int number,
                       const CatalogActions *actions, const char *token)
{
    atomic_store(&fetch.cancelled, 0);
    atomic_store(&fetch.done, 0);
    fetch.kind = kind;
    fetch.tab = view->tab;
    fetch.list = list;
    fetch.number = number;
    fetch.release = view->video.release;
    fetch.profile = *profile;
    fetch.next = 0;
    fetch.total = -1;
    snprintf(fetch.query, sizeof(fetch.query), "%s", view->query);
    fetch.actions = actions;
    fetch.token = token;
    fetch.thread = sceKernelCreateThread("Hikari catalog", fetch_catalog, 0x30, 64 * 1024,
                                         PSP_THREAD_ATTR_USER, NULL);
    if (fetch.thread >= 0) {
        if (sceKernelStartThread(fetch.thread, 0, NULL) >= 0) return 0;
        sceKernelDeleteThread(fetch.thread);
        fetch.thread = -1;
    }
    fetch.token = NULL;
    secret_clear(fetch.query, sizeof(fetch.query));
    secret_clear(&fetch.profile, sizeof(fetch.profile));
    return -1;
}

static int cancel_fetch(View *view, HistoryStore *history, uint64_t *retry_at)
{
    if (fetch.thread < 0) return 0;
    atomic_store(&fetch.cancelled, 1);
    if (fetch.kind == FETCH_HISTORY) finish_history_fetch(view, history, retry_at);
    else finish_fetch();
    if (fetch.kind == FETCH_HISTORY) return fetch.status == HISTORY_AUTH_REQUIRED;
    if (fetch.kind == FETCH_COUNTS) return fetch.status == PROFILE_REJECTED || fetch.status == PROFILE_AUTH_REQUIRED;
    return fetch.status == CATALOG_AUTH_REQUIRED;
}


static void reject_active_profile(View *view, Catalog *catalog, Profile *profile, const CatalogActions *actions,
                                  HistoryStore *history)
{
    if (history->profile == profile->id && history->queue.count) history->queue.auth_blocked = 1;
    view->history_auth_warning = history->queue.auth_blocked;
    reject_profile(view, catalog, profile, actions);
}

static int history_can_leave(View *view, HistoryStore *history, uint64_t *retry_at,
                             Catalog *catalog, Profile *profile, const CatalogActions *actions)
{
    if (cancel_fetch(view, history, retry_at)) reject_active_profile(view, catalog, profile, actions, history);
    /* A clean, previously unreadable store does not contain any RAM-only data. */
    if (!history->dirty || (!power_state_wake_pending() && !persist_history(history, view))) return 1;
    *retry_at = sceKernelGetSystemTimeWide() + 5000000;
    return 0;
}

static int history_rebind_due(const HistoryStore *history, const Profile *profile)
{
    /* A rejected profile cannot send anything. Keep the blocked queue tied
       to its old owner until a confirmed ID can reauthorize or replace it. */
    return history->profile != profile->id && (profile->id > 0 || !history->queue.auth_blocked);
}

static int show_exit_warning(View *view, int *display_initialized, unsigned int pending, int final)
{
    if (osk_display_owned() || power_state_wake_pending()) return 0;
    if (!*display_initialized) {
        init_display(view);
        *display_initialized = 1;
    }
    sceGuStart(GU_DIRECT, display_list);
    sceGuClearColor(background);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    rectangle(26, 68, 428, 136, panel);
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    ui_font_target(view->offset);
    const char *data = pending == SHUTDOWN_OUTBOX ? TR("История не сохранена.", "History not saved.") :
        pending == SHUTDOWN_CHECKPOINT ? TR("Позиция не сохранена.", "Progress not saved.") :
        TR("История и позиция не сохранены.", "History and progress not saved.");
    ui_font_text(48, 104, 380, 1, accent, data);
    ui_font_wrap(48, 145, 380, 3, white, final ?
        TR("Закрываем Hikari. Последние несохранённые изменения могут пропасть.",
           "Closing Hikari. Recent unsaved changes may be lost.") :
        TR("Повторяем запись перед выходом. Если накопитель недоступен, изменения могут пропасть.",
           "Retrying before exit. If storage stays unavailable, changes may be lost."));
    present(view);
    return 1;
}

/* The callback only requests exit. The owner joins workers, then gives both
   RAM records a bounded chance to reach storage, even if one keeps failing. */
static void finish_catalog_shutdown(View *view, HistoryStore *history, PlaybackCheckpoint *checkpoint,
                                    int *display_initialized, int reset_display, unsigned int display_generation)
{
    CatalogShutdown save = { .start = sceKernelGetSystemTimeWide() };
    int had_pending = history->dirty || checkpoint->played.frames;
    unsigned int notice = 0, notice_generation = 0;
    for (;;) {
        power_state_poll_wake(1);
        osk_shutdown_poll();
        uint64_t now = sceKernelGetSystemTimeWide();
        unsigned int generation = power_state_network_generation();
        if (display_generation != generation) reset_display = 1;
        if (reset_display && *display_initialized && !osk_display_owned() && !power_state_wake_pending()) {
            sceGuTerm();
            *display_initialized = 0;
        }
        if (!power_state_wake_pending()) {
            reset_display = 0;
            display_generation = generation;
        }
        int rc = catalog_shutdown_step(&save, history, checkpoint, view->settings->executable,
                                       now, power_state_wake_pending());
        if (rc == SHUTDOWN_UNSAVED) {
            hikari_log("Shutdown: save budget exhausted (history=%d, progress=%d); exiting with possible data loss",
                       !!(save.pending & SHUTDOWN_OUTBOX), !!(save.pending & SHUTDOWN_CHECKPOINT));
            if (show_exit_warning(view, display_initialized, save.pending, 1)) sceKernelDelayThread(2500000);
            break;
        }
        if (rc == SHUTDOWN_DONE && (!osk_display_owned() || now - save.start >= SHUTDOWN_BUDGET_US)) {
            if (had_pending) hikari_log("Shutdown: pending history/progress saved after %u attempt(s)", save.attempts);
            break;
        }
        if (save.pending && (notice != save.pending || notice_generation != generation) &&
            show_exit_warning(view, display_initialized, save.pending, 0)) {
            notice = save.pending;
            notice_generation = generation;
        }
        sceKernelDelayThread(16000);
    }
    if (osk_display_owned()) hikari_log("Shutdown: OSK still owns GU; leaving cleanup to ExitGame");
}

typedef struct {
    SceUID thread;
    atomic_int done;
    unsigned int generation;
    int status;
    const CatalogActions *actions;
} WifiRecovery;

static int restore_network(SceSize args, void *argp)
{
    (void)args;
    WifiRecovery *job = *(WifiRecovery **)argp;
    hikari_log("Wi-Fi restore: stopping artwork, generation %u", job->generation);
    artwork_stop();
    /* Artwork cancellation can outlast another sleep cycle. */
    if (power_state_exit_requested() || power_state_wake_pending() ||
        job->generation != power_state_network_generation())
        job->status = -1;
    else job->status = job->actions->restore_wifi();
    atomic_store(&job->done, 1);
    return 0;
}

static int start_network_restore(WifiRecovery *job, unsigned int generation)
{
    job->generation = generation;
    atomic_store(&job->done, 0);
    job->thread = sceKernelCreateThread("Hikari Wi-Fi", restore_network, 0x30, 48 * 1024,
                                        PSP_THREAD_ATTR_USER, NULL);
    if (job->thread < 0) return job->thread;
    int rc = sceKernelStartThread(job->thread, sizeof(job), &job);
    if (rc < 0) {
        sceKernelDeleteThread(job->thread);
        job->thread = -1;
    }
    return rc;
}

static void service_wifi_restore(WifiRecovery *wifi, uint64_t *retry_at, int *artwork_paused)
{
    unsigned int generation = power_state_network_generation();
    if (!power_state_wifi_due(fetch.thread >= 0, wifi->thread >= 0, *retry_at, sceKernelGetSystemTimeWide())) return;
    int rc = start_network_restore(wifi, generation);
    if (rc < 0) {
        hikari_log("Wi-Fi restore: could not start worker (0x%08X)", (unsigned int)rc);
        *retry_at = sceKernelGetSystemTimeWide() + 5000000;
    } else {
        *artwork_paused = 1;
        *retry_at = 0;
    }
}

static void reload_video_choices(View *view, enum VideoLevel level)
{
    playback_reset_choices(&view->video, level);
    view->episode_watch_error = 0;
    view->video_status = LOADING;
    view->notice = 0;
    view->progress_read_error = 0;
}

static int foreground_details_request(const View *view, const Profile *profile)
{
    return view->details && ((view->detail_tab == VIDEO && profile->id > 0 &&
           view->video.level != VIDEO_PLAYER && view->video_status == LOADING) ||
           (view->detail_tab == COMMENTS && view->comment_count == -2));
}

int catalog_ui_run(Catalog *catalog, Profile *profile, const char *version, int log_status,
                   const char *token, Settings *settings, const CatalogActions *actions)
{
    if (ui_font_init() != 0) return -1;
    static View view;
    memset(&view, 0, sizeof(view));
    view.log_status = log_status;
    view.settings = settings;
    const Release *items[CATALOG_LIMIT];
    unsigned int previous = 0xffffffffu;
    unsigned int network_frames = 0;
    uint64_t retry_wifi_at = 0;
    WifiRecovery wifi = { .thread = -1, .actions = actions };
    unsigned int observed_generation = power_state_network_generation();
    int artwork_paused = 0;
    int stats_requested = 0, settings_from = DISCOVER, result = 0;
    HistoryStore history;
    uint64_t history_retry_at = 0;
    if (history_store_load(&history, settings->executable, profile->id)) {
        view.history_warning = 1;
        hikari_log("Record history: could not read local outbox");
    }
    int display_initialized = 0, reset_display = 1;
    PlaybackCheckpoint checkpoint = {0};
    uint64_t progress_retry_at = 0;
    while (!power_state_exit_requested()) {
        power_state_poll_wake(wifi.thread < 0);
        if (wifi.thread >= 0 && atomic_load(&wifi.done)) {
            sceKernelWaitThreadEnd(wifi.thread, NULL);
            sceKernelDeleteThread(wifi.thread);
            wifi.thread = -1;
            retry_wifi_at = 0;
            if (wifi.status >= 0 && !power_state_wake_pending() && wifi.generation == power_state_network_generation()) {
                power_state_acknowledge_network(wifi.generation);
                hikari_log("Wi-Fi restore: connected for generation %u", wifi.generation);
            } else if (wifi.status < 0 && !power_state_wake_pending() && wifi.generation == power_state_network_generation()) {
                retry_wifi_at = sceKernelGetSystemTimeWide() + 5000000;
            }
        }
        unsigned int generation = power_state_network_generation();
        if (observed_generation != generation) {
            retry_wifi_at = 0;
            reset_display = 1;
            if (view.details) reload_video_choices(&view, VIDEO_DUB);
        }
        observed_generation = generation;
        int waiting_for_wake = power_state_wake_pending();
        int network_changed = power_state_network_changed();
        if (network_changed) {
            if (fetch.thread >= 0 && !atomic_exchange(&fetch.cancelled, 1))
                hikari_log("Wi-Fi restore: requested catalog worker cancellation");
            stats_requested = 0;
        }
        service_wifi_restore(&wifi, &retry_wifi_at, &artwork_paused);
        if (waiting_for_wake) {
            /* No GU/VBlank or storage while firmware is suspending/resuming. */
            reset_display = 1;
            sceKernelDelayThread(16000);
            continue;
        }
        if (checkpoint.played.frames && (uint64_t)sceKernelGetSystemTimeWide() >= progress_retry_at) {
            unsigned int position = checkpoint.played.position;
            diagnostics_trace(TRACE_MAIN, 0x120, 0);
            int checkpoint_status = playback_flush_checkpoint(settings->executable, &checkpoint);
            diagnostics_trace(TRACE_MAIN, 0x121, checkpoint_status);
            if (checkpoint_status) {
                if (!view.progress_warning) hikari_log("Playback: final position write failed, retrying");
                view.progress_warning = 1;
                progress_retry_at = sceKernelGetSystemTimeWide() + 2000000;
            } else {
                view.progress_warning = 0;
                if (network_changed || progress_retry_at) hikari_log("Playback: saved pending position at %u s", position);
                if (view.details && view.video.level >= VIDEO_EPISODE)
                    view.progress_read_error = playback_progress(settings->executable, &view.video, profile->id) != 0;
                progress_retry_at = 0;
            }
        }
        if (power_state_exit_requested() || power_state_wake_pending() || generation != power_state_network_generation()) continue;
        if (reset_display) {
            if (osk_display_owned()) {
                /* All normal OSK returns have reported NONE; a HOME handoff
                   is handled by the shutdown owner, not by the catalog. */
                sceKernelDelayThread(16000);
                continue;
            }
            if (display_initialized) {
                hikari_log("Catalog: rebuilding display");
                diagnostics_trace(TRACE_MAIN, 0x101, 0);
                sceGuTerm();
                diagnostics_trace(TRACE_MAIN, 0x102, 0);
            }
            init_display(&view);
            diagnostics_trace(TRACE_MAIN, 0x113, 0);
            display_initialized = 1;
            previous = 0xffffffffu;
            reset_display = 0;
        }
        int network_ready = !network_changed && wifi.thread < 0 && !retry_wifi_at;
        if (artwork_paused && network_ready) {
            if (artwork_start(settings->executable) != 0) hikari_log("Artwork worker unavailable after wake");
            artwork_paused = 0;
        }
        view.wifi_recovering = !network_ready;
        if (fetch.thread >= 0 && fetch.kind == FETCH_HISTORY && atomic_load(&fetch.done)) {
            finish_history_fetch(&view, &history, &history_retry_at);
            if (fetch.status == HISTORY_AUTH_REQUIRED) {
                reject_active_profile(&view, catalog, profile, actions, &history);
                continue;
            }
        }
        if (!power_state_exit_requested() && fetch.thread < 0 &&
            (history_rebind_due(&history, profile) || (history.profile > 0 && (history.dirty || !history.loaded))) &&
            (uint64_t)sceKernelGetSystemTimeWide() >= history_retry_at) {
            if (history_rebind_due(&history, profile))
                view.history_warning = history_store_rebind(&history, settings->executable, profile->id) != 0;
            else persist_history(&history, &view);
            history_retry_at = sceKernelGetSystemTimeWide() + 5000000;
        }
        Page *page = view.tab == LIBRARY ? &view.library : view.tab == FIND ? &view.search :
                     view.tab == DISCOVER && view.more.status ? &view.more : NULL;
        Catalog *remote = view.tab == LIBRARY ? &library : view.tab == FIND ? &search_results : &more_results;
        size_t *selected = page ? &page->selected : &view.selected;
        if (view.tab == LIBRARY && page->status == IDLE) page->status = LOADING;
        enum LibraryList list = view.tab == FIND ? SEARCH : view.tab == LIBRARY ? (enum LibraryList)view.list :
            view.shelf == 1 ? MORE_RECOMMENDED : view.shelf == 2 ? MORE_WATCHING : MORE_RELEASES;
        int page_pending = page && page->status == LOADING && (list > HISTORY || profile->id > 0);
        int details_pending = view.details && view.detail_status == LOADING;
        int counts_pending = view.tab == ACCOUNT && profile->id > 0 && !stats_requested &&
            (profile->counts[0] < 0 || profile->counts[1] < 0 || profile->favorites < 0);
        if (network_ready && fetch.thread >= 0 && fetch.kind == FETCH_HISTORY &&
            (page_pending || details_pending || counts_pending || foreground_details_request(&view, profile) ||
             (view.discovery_needs_reload && view.tab == DISCOVER)))
            atomic_store(&fetch.cancelled, 1);
        int profile_rejected = 0;
        int foreground_finished = 0;
        if (fetch.thread >= 0 && fetch.kind != FETCH_HISTORY) {
            int current = fetch.tab == view.tab;
            if (fetch.kind == FETCH_PAGE)
                current = current && page && page->status == LOADING && fetch.list == list &&
                          fetch.number == page->page && !strcmp(fetch.query, view.query);
            else if (fetch.kind == FETCH_DETAILS)
                current = current && view.details && fetch.release == view.video.release;
            if (!current) atomic_store(&fetch.cancelled, 1);
            if (atomic_load(&fetch.done)) {
                if (fetch.kind == FETCH_COUNTS ? (fetch.status == PROFILE_REJECTED || fetch.status == PROFILE_AUTH_REQUIRED) :
                    fetch.status == CATALOG_AUTH_REQUIRED) {
                    /* Ownership evidence applies even if the user left the tab. */
                    profile_rejected = 1;
                } else if (!fetch_cancelled(&fetch) && power_state_network_current(generation)) {
                    if (fetch.status == 0 && fetch.kind != FETCH_COUNTS && profile->id > 0) remember_fetch();
                    if (fetch.kind == FETCH_PAGE) {
                        if (fetch.status == 0)
                            apply_page(&view, page, profile, remote, &fetch.data.page, fetch.next, fetch.total);
                        else page->status = FAILED;
                    } else if (fetch.kind == FETCH_DETAILS) {
                        if (fetch.status == 0) apply_details(&view, &fetch.data.details);
                        else view.detail_status = FAILED;
                    } else if (fetch.status == PROFILE_CONFIRMED) {
                        *profile = fetch.profile;
                        if (history.profile == profile->id) history_queue_reauthorize(&history.queue);
                    }
                } else if (fetch.kind == FETCH_COUNTS) stats_requested = 0;
                finish_fetch();
                foreground_finished = 1;
            }
        }
        if (profile_rejected) {
            reject_active_profile(&view, catalog, profile, actions, &history);
            history_retry_at = 0; /* Detach only after saving the old outbox. */
            continue;
        }
        /* A disk retry or unrelated ACK cannot remove an auth block. */
        view.history_auth_warning = history.queue.auth_blocked;
        /* Joining the last HTTPS owner can make recovery runnable even when
           neither the wake flag nor the generation has just changed. */
        if (generation != power_state_network_generation() || power_state_wake_pending() ||
            power_state_exit_requested()) continue;
        service_wifi_restore(&wifi, &retry_wifi_at, &artwork_paused);
        network_changed = power_state_network_changed();
        if (generation != power_state_network_generation() || power_state_wake_pending()) continue;
        network_ready = !network_changed && wifi.thread < 0 && !retry_wifi_at;
        view.wifi_recovering = !network_ready;
        if (view.discovery_needs_reload && view.tab == DISCOVER && network_ready && fetch.thread < 0) {
            if (!power_state_network_current(generation)) continue;
            if (actions->discovery(token, catalog) == CATALOG_AUTH_REQUIRED) {
                reject_active_profile(&view, catalog, profile, actions, &history);
                continue;
            }
            view.discovery_needs_reload = !power_state_network_current(generation);
            if (view.discovery_needs_reload) continue;
        }
        /* Re-evaluate after applying the fetch. Pre-join LOADING is not a
           reason to launch another request once its result is applied. */
        page_pending = page && page->status == LOADING && (list > HISTORY || profile->id > 0);
        details_pending = view.details && view.detail_status == LOADING;
        if (fetch.thread < 0 && !foreground_finished && !power_state_exit_requested()) {
            if (page_pending) {
                if (!(profile->id > 0 && restore_cached_page(&view, page, profile, remote, list)) && network_ready &&
                    power_state_network_current(generation) && start_fetch(FETCH_PAGE, &view, profile, list, page->page, actions, token))
                    page->status = FAILED;
            } else if (details_pending) {
                if (!(profile->id > 0 && restore_cached_details(&view)) && network_ready && power_state_network_current(generation) &&
                    start_fetch(FETCH_DETAILS, &view, profile, list, 0, actions, token)) view.detail_status = FAILED;
            } else if (view.tab == ACCOUNT && profile->id > 0 && !stats_requested && network_ready &&
                       power_state_network_current(generation)) {
                stats_requested = 1;
                if (counts_pending)
                    start_fetch(FETCH_COUNTS, &view, profile, list, 0, actions, token);
            }
        }
        const Catalog *source = page ? remote : catalog;
        size_t count = view.tab >= ACCOUNT || (page && page->status != LOADED) ? 0 :
            visible_releases(source, page ? 0 : sections[view.shelf], items);
        if (*selected >= count) *selected = 0;
        if (network_ready && profile->id > 0 && fetch.thread < 0 && view.details && view.detail_tab == VIDEO &&
            view.video.level != VIDEO_PLAYER && view.video_status == LOADING) {
            if (!power_state_network_current(generation)) continue;
            artwork_request("", ART_THUMBNAIL);
            if (!power_state_network_current(generation)) continue;
            render(&view, profile, &history, version, items, count, *selected, page, source);
            int choices = actions->video_choices(token, &view.video);
            if (choices == CATALOG_AUTH_REQUIRED) {
                reject_active_profile(&view, catalog, profile, actions, &history);
                continue;
            }
            if (!power_state_network_current(generation)) {
                reload_video_choices(&view, VIDEO_DUB);
                continue;
            }
            view.video.count = choices;
            if (view.video.level == VIDEO_EPISODE)
                view.progress_read_error = playback_progress(settings->executable, &view.video, profile->id) != 0;
            view.video.selected = 0;
            view.video_status = LOADED;
        }
        if (network_ready && fetch.thread < 0 && view.details && view.detail_tab == COMMENTS && view.comment_count == -2) {
            if (!power_state_network_current(generation)) continue;
            render(&view, profile, &history, version, items, count, *selected, page, source);
            int comments = actions->comments(token, view.video.release, view.comment_page,
                view.comments, sizeof(view.comments) / sizeof(view.comments[0]));
            if (comments == CATALOG_AUTH_REQUIRED) {
                reject_active_profile(&view, catalog, profile, actions, &history);
                continue;
            }
            if (!power_state_network_current(generation)) continue;
            view.comment_count = comments;
        }
        const char *image = "";
        if (count) {
            if (view.details && view.detail_tab == GALLERY && view.release.screenshot_count)
                image = view.release.screenshots[view.screenshot];
            else if ((view.details && view.detail_tab == INFO) || (!view.details && settings->list_posters))
                image = view.details && view.release.release.image[0] ? view.release.release.image : items[*selected]->image;
        }
        enum ArtworkSize image_size = ART_THUMBNAIL;
        if (view.details) image_size = view.detail_tab == GALLERY ? ART_GALLERY : ART_CARD;
        if (network_ready) {
            artwork_request(image, image_size);
            artwork_poll();
        }
        if (power_state_exit_requested() || power_state_wake_pending() ||
            generation != power_state_network_generation() || (network_ready && !power_state_network_current(generation))) continue;
        render(&view, profile, &history, version, items, count, *selected, page, source);
        unsigned int pressed = 0, idle_frames = 0;
        /* Only a failed thread start can change the queue inside this input loop. */
        uint64_t history_due = history_queue_due_at(&history.queue);
        while (!pressed && !power_state_exit_requested()) {
            power_state_poll_wake(wifi.thread < 0);
            if (generation != power_state_network_generation() ||
                waiting_for_wake != power_state_wake_pending()) {
                previous = 0xffffffffu;
                break;
            }
            if ((wifi.thread >= 0 && atomic_load(&wifi.done)) ||
                power_state_wifi_due(fetch.thread >= 0, wifi.thread >= 0, retry_wifi_at,
                                     sceKernelGetSystemTimeWide())) break;
            if (checkpoint.played.frames && (uint64_t)sceKernelGetSystemTimeWide() >= progress_retry_at) break;
            if (fetch.thread >= 0 && atomic_load(&fetch.done)) break;
            SceCtrlData pad;
            if (sceCtrlPeekBufferPositive(&pad, 1) <= 0) {
                sceKernelDelayThread(16000);
                continue;
            }
            if (++network_frames >= 60) {
                network_frames = 0;
                if (network_ready && fetch.thread < 0) https_api_maintain();
            }
            pressed = pad.Buttons & ~previous;
            previous = pad.Buttons;
            /* A cancelled request can leave a different screen loading. Give
               that screen the next iteration, never the stale completion's. */
            if (!pressed && foreground_finished && network_ready &&
                ((page_pending && page->status == LOADING) || (details_pending && view.detail_status == LOADING) ||
                 (view.tab == ACCOUNT && profile->id > 0 && !stats_requested))) break;
            if (!pressed && fetch.thread < 0) {
                uint64_t now = sceKernelGetSystemTimeWide();
                if ((history_rebind_due(&history, profile) || (history.profile > 0 && (history.dirty || !history.loaded))) &&
                    now >= history_retry_at) break;
                /* Poll input first, then yield the idle worker to the outbox. */
                if (now >= history_due && network_ready && !power_state_exit_requested() && !power_state_network_changed() &&
                    !view.confirm_logout && profile->id > 0 && history.profile == profile->id && history.loaded) {
                    int index = history_queue_dispatch(&history.queue, now, foreground_details_request(&view, profile));
                    if (index >= 0) {
                        fetch.history = history.queue.entries[index];
                        if (start_fetch(FETCH_HISTORY, &view, profile, HISTORY, index, actions, token)) {
                            history_queue_finish(&history.queue, index, HISTORY_RETRY, now);
                            history_due = history_queue_due_at(&history.queue);
                        }
                    }
                }
            }
            if (!pressed && ((network_ready && artwork_poll()) || (view.debug && ++idle_frames >= 20))) {
                if (power_state_exit_requested() || power_state_wake_pending() ||
                    generation != power_state_network_generation()) break;
                idle_frames = 0;
                render(&view, profile, &history, version, items, count, *selected, page, source);
            }
            if (!pressed) sceKernelDelayThread(16000);
        }
        if (power_state_exit_requested()) break;
        if (!pressed) continue;
        if (view.show_hubs) {
            if (pressed & PSP_CTRL_CIRCLE) {
                view.show_hubs = 0;
                secret_clear(&view.hubs, sizeof(view.hubs));
                continue;
            }
            int count = view.hubs.count, index = view.hub_selection;
            HubList updated = view.hubs;
            int changed = 0;
            if (pressed & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT)) {
                int step = pressed & PSP_CTRL_RIGHT ? 1 : 2;
                view.hub_mode = HUB_HOME + (view.hub_mode - HUB_HOME + step) % 3;
                view.hub_notice = 0;
            }
            if (count && pressed & PSP_CTRL_UP) view.hub_selection = (index + count - 1) % count;
            if (count && pressed & PSP_CTRL_DOWN) view.hub_selection = (index + 1) % count;
            if (count && pressed & PSP_CTRL_SQUARE) {
                memmove(updated.entries + index, updated.entries + index + 1, (count - index - 1) * sizeof(HubEntry));
                --updated.count;
                changed = 1;
            } else if (index && pressed & PSP_CTRL_TRIANGLE) {
                HubEntry first = updated.entries[index];
                memmove(updated.entries + 1, updated.entries, index * sizeof(HubEntry));
                updated.entries[0] = first;
                secret_clear(&first, sizeof(first));
                index = 0;
                changed = 1;
            } else if (network_ready && (pressed & PSP_CTRL_CROSS)) {
                HubEntry item = {.mode = view.hub_mode};
                char credential[65] = "";
                sceGuTerm();
                display_initialized = 0;
                int rc = osk_input(item.mode == HUB_HOME ? ui_string(settings, "IPv4 домашнего хаба", "Home hub IPv4") :
                                   ui_string(settings, "Домен или IPv4 сервера HTTPS", "HTTPS server domain or IPv4"),
                                   item.host, sizeof(item.host));
                if (!rc && !(item.mode == HUB_HOME ? home_hub_address(item.host) : home_hub_hostname(item.host))) rc = -1;
                if (!rc && item.mode == HUB_CLOSED) {
                    rc = osk_input(ui_string(settings, "Код из 8 цифр или ключ хаба", "8-digit code or hub key"), credential, sizeof(credential));
                    if (!rc && !((strlen(credential) == 8 && strspn(credential, "0123456789") == 8) ||
                                 strspn(credential, "0123456789abcdef") == 64)) rc = -1;
                }
                reset_display = 1;
                previous = 0xffffffffu;
                if (!rc) {
                    for (index = 0; index < count; ++index) {
                        HubEntry *existing = &updated.entries[index];
                        if (!strcmp(existing->host, item.host) && ((existing->mode <= HUB_HOME) == (item.mode <= HUB_HOME))) break;
                    }
                    if (index == HOME_HUB_LIMIT) rc = -1;
                    else if (power_state_network_changed() ||
                             https_hub_pair(item.host, item.mode != HUB_HOME, credential, item.key, item.fingerprint)) rc = -2;
                    else {
                        updated.entries[index] = item;
                        if (index == count) ++updated.count;
                        changed = 1;
                    }
                }
                view.hub_notice = rc == -2 ? 3 : rc < 0;
                secret_clear(credential, sizeof(credential));
                secret_clear(&item, sizeof(item));
            }
            if (changed) {
                view.hub_notice = home_hubs_save(settings->executable, &updated) ? 2 : 0;
                if (!view.hub_notice) {
                    view.hubs = updated;
                    view.hub_selection = index < updated.count ? index : updated.count ? updated.count - 1 : 0;
                }
            }
            secret_clear(&updated, sizeof(updated));
            continue;
        }
        if (view.confirm_logout) {
            if (pressed & PSP_CTRL_CIRCLE) view.confirm_logout = 0;
            else if (wifi.thread < 0 && !power_state_wake_pending() && (pressed & PSP_CTRL_CROSS)) {
                if (checkpoint.played.frames) {
                    progress_retry_at = 0;
                    continue;
                }
                if (!history_can_leave(&view, &history, &history_retry_at, catalog, profile, actions)) continue;
                if (power_state_exit_requested() || power_state_wake_pending()) continue;
                if (token_file_logout(settings->executable) == 0) {
                    result = UI_LOGOUT;
                    break;
                }
                view.notice = -1;
                view.confirm_logout = 0;
            }
            continue;
        }
        if ((previous & (PSP_CTRL_START | PSP_CTRL_SELECT)) == (PSP_CTRL_START | PSP_CTRL_SELECT)) {
            view.debug = !view.debug;
            view.notice = 0;
        } else if (view.debug) {
            if (pressed & PSP_CTRL_CIRCLE) view.debug = view.notice = 0;
            else if (pressed & PSP_CTRL_SQUARE) { diagnostics_heap(1); view.notice = 0; }
            else if (pressed & PSP_CTRL_CROSS) {
                HeapStats heap = diagnostics_heap(0);
                ArtworkStats art = view.wifi_recovering ? (ArtworkStats){0} : artwork_stats();
                hikari_log("Debug: heap=%u peak_sample=%u arena=%u system_free=%u system_largest=%u vram_frames=%u json_peak=%u artwork=%u hits=%u downloads=%u failures=%u jpeg_bytes=%u cpu_mhz=%d",
                    (unsigned)heap.used, (unsigned)heap.peak, (unsigned)heap.arena,
                    (unsigned)sceKernelTotalFreeMemSize(), (unsigned)sceKernelMaxFreeMemSize(), FRAME_BYTES * 2,
                    (unsigned)api_json_peak(), (unsigned)art.image_bytes, art.hits, art.downloads, art.failures,
                    (unsigned)art.network_bytes, scePowerGetCpuClockFrequencyInt());
                hikari_log_sync();
                view.notice = log_status >= 0;
            }
        } else if (view.controls) {
            if (pressed & (PSP_CTRL_CIRCLE | PSP_CTRL_START)) view.controls = 0;
        } else if (view.fullscreen) {
            if (pressed & (PSP_CTRL_CIRCLE | PSP_CTRL_CROSS)) view.fullscreen = 0;
            else if (pressed & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT | PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)) {
                size_t shots = view.release.screenshot_count;
                int forward = !!(pressed & (PSP_CTRL_RIGHT | PSP_CTRL_RTRIGGER));
                view.screenshot = (view.screenshot + (forward ? 1 : shots - 1)) % shots;
            }
        } else if (pressed & PSP_CTRL_CIRCLE) {
            if (view.details && view.detail_tab == VIDEO && view.video.level > VIDEO_DUB) {
                reload_video_choices(&view, view.video.level - 1);
            } else if (view.details && view.detail_tab != INFO) view.detail_tab = INFO;
            else if (view.details) {
                view.details = 0;
                if (view.tab == LIBRARY && (view.bookmark_changed || view.history_changed))
                    view.library = (Page){ .status = LOADING };
                view.history_changed = 0;
            }
            else if (view.tab == DISCOVER && view.more.status) view.more = (Page){0};
            else if ((view.tab == LIBRARY || view.tab == FIND) && page->status == LOADING) {
                view.tab = DISCOVER;
                view.notice = 0;
            }
            else if (view.tab == OPTIONS) { view.tab = settings_from; view.notice = 0; }
        } else if (view.details) {
            if (pressed & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT | PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)) {
                int forward = !!(pressed & (PSP_CTRL_RIGHT | PSP_CTRL_RTRIGGER));
                view.detail_tab = (view.detail_tab + (forward ? 1 : DETAIL_TABS - 1)) % DETAIL_TABS;
                view.notice = 0;
            } else if ((pressed & PSP_CTRL_TRIANGLE) && view.detail_tab == INFO && view.detail_status != LOADING) {
                view.detail_tab = BOOKMARK;
            } else if ((pressed & PSP_CTRL_CROSS) && view.detail_tab == INFO) {
                view.detail_tab = VIDEO;
            } else if (view.detail_tab == VIDEO) {
                Playback *video = &view.video;
                if (profile->id <= 0 || history.profile != profile->id || checkpoint.played.frames ||
                    !network_ready || power_state_network_changed() || generation != power_state_network_generation())
                    continue;
                if (view.progress_read_error) {
                    if (pressed & PSP_CTRL_CROSS)
                        view.progress_read_error = playback_progress(settings->executable, video, profile->id) != 0;
                    continue;
                }
                if (video->level == VIDEO_PLAYER) {
                    if (pressed & (PSP_CTRL_UP | PSP_CTRL_DOWN)) {
                        video->player = (video->player + 1) % PLAYER_COUNT;
                        view.video_status = VIDEO_OK;
                    } else if ((pressed & PSP_CTRL_CROSS) && (fetch.thread < 0 || fetch.kind == FETCH_HISTORY)) {
                        HistoryPlayback policy = history_playback_policy(&history, profile->id, video->release);
                        if (policy == HISTORY_UNAVAILABLE || policy == HISTORY_WAIT_STORAGE) continue;
                        if (cancel_fetch(&view, &history, &history_retry_at)) {
                            reject_active_profile(&view, catalog, profile, actions, &history);
                            continue;
                        }
                        if (!power_state_network_current(generation)) continue;
                        char url[VIDEO_URL_SIZE];
                        view.video_status = -1;
                        render(&view, profile, &history, version, items, count, *selected, page, source);
                        view.video_status = actions->video_url(token, video, url);
                        if (view.video_status == CATALOG_AUTH_REQUIRED) {
                            secret_clear(url, sizeof(url));
                            reject_active_profile(&view, catalog, profile, actions, &history);
                            continue;
                        }
                        if (view.video_status == VIDEO_OK && power_state_network_current(generation)) {
                            artwork_stop();
                            HistoryStart start = { &history, &view, video };
                            PlaybackResult played = {0};
                            view.video_status = actions->video_launch(url, video, record_playback_start, &start, &played);
                            previous = 0xffffffffu;
                            /* The playback owner has already released the power lock.
                               Keep off GU until the outer loop has processed wake. */
                            reset_display = 1;
                            if (playback_set_checkpoint(&checkpoint, video, profile->id, &played))
                                hikari_log("Playback: invalid progress checkpoint");
                            progress_retry_at = 0;
                            history_retry_at = 0;
                            artwork_paused = 1;
                        }
                        secret_clear(url, sizeof(url));
                    }
                } else if (view.video_status == LOADED && video->count > 0) {
                    if (video->level == VIDEO_EPISODE && (pressed & PSP_CTRL_SQUARE) && !power_state_network_changed()) {
                        if (cancel_fetch(&view, &history, &history_retry_at)) {
                            reject_active_profile(&view, catalog, profile, actions, &history);
                            continue;
                        }
                        if (!power_state_network_current(generation)) continue;
                        VideoChoice *choice = &video->choices[video->selected];
                        int watched = !choice->watched;
                        int pending = !watched && history.profile == profile->id ?
                            history_store_prepare_unwatch(&history, settings->executable,
                                                          video->release, video->source, choice->id) : 0;
                        if (pending) {
                            view.episode_watch_error = pending > 0 ? 2 : 3;
                            if (pending < 0) view.history_warning = 1;
                            history_retry_at = 0;
                            continue;
                        }
                        int result = actions->episode_watch(token, video, watched);
                        if (result == CATALOG_AUTH_REQUIRED) {
                            reject_active_profile(&view, catalog, profile, actions, &history);
                            continue;
                        }
                        view.episode_watch_error = result != 0;
                        if (!result) {
                            choice->remote_watched = choice->watched ? 1 : 2;
                            if (playback_toggle(settings->executable, video, profile->id)) view.progress_read_error = 1;
                            choice->remote_watched = watched ? 1 : 2;
                            choice->watched = watched;
                        }
                        continue;
                    }
                    if (video->level == VIDEO_EPISODE && (pressed & PSP_CTRL_SELECT)) {
                        view.episode_watch_error = 0;
                        reload_video_choices(&view, VIDEO_EPISODE);
                        continue;
                    }
                    if (pressed & PSP_CTRL_UP) video->selected = (video->selected + video->count - 1) % video->count;
                    if (pressed & PSP_CTRL_DOWN) video->selected = (video->selected + 1) % video->count;
                    if ((pressed & PSP_CTRL_CROSS) && !playback_select_choice(video, !power_state_network_changed() &&
                        generation == power_state_network_generation())) {
                        view.video_status = video->level == VIDEO_PLAYER ? VIDEO_OK : LOADING;
                    }
                } else if (video->count < 0 && (pressed & PSP_CTRL_CROSS)) view.video_status = LOADING;
            } else if (view.detail_tab == BOOKMARK && view.detail_status != LOADING) {
                if (pressed & PSP_CTRL_UP) view.bookmark = (view.bookmark + 5) % 6;
                if (pressed & PSP_CTRL_DOWN) view.bookmark = (view.bookmark + 1) % 6;
                if (network_ready && profile->id > 0 && (pressed & PSP_CTRL_CROSS) &&
                    (fetch.thread < 0 || fetch.kind == FETCH_HISTORY)) {
                    if (cancel_fetch(&view, &history, &history_retry_at)) {
                        reject_active_profile(&view, catalog, profile, actions, &history);
                        continue;
                    }
                    if (!power_state_network_current(generation)) continue;
                    int old_status = view.detail_status == LOADED || view.bookmark_changed ? view.release.list_status :
                        view.tab == LIBRARY && view.list < FAVORITES ? view.list + 1 : -1;
                    int bookmark = actions->bookmark(token, items[*selected]->id, old_status, view.bookmark);
                    if (bookmark == CATALOG_AUTH_REQUIRED) {
                        reject_active_profile(&view, catalog, profile, actions, &history);
                        continue;
                    }
                    view.notice = bookmark == 0 ? 1 : -1;
                    if (view.notice > 0) {
                        clear_catalog_cache();
                        view.release.list_status = view.bookmark;
                        view.bookmark_changed = 1;
                        stats_requested = 0;
                        if (old_status > 0) profile->counts[old_status - 1] = -1;
                        if (view.bookmark) profile->counts[view.bookmark - 1] = -1;
                        if (view.tab != LIBRARY) view.library = (Page){0};
                    }
                }
            } else if (view.detail_tab == DESCRIPTION) {
                if ((pressed & PSP_CTRL_DOWN) && view.description_next && *view.description_next)
                    view.description = view.description_next;
                if (pressed & PSP_CTRL_UP) view.description = NULL;
            } else if (view.detail_tab == GALLERY && view.release.screenshot_count) {
                size_t shots = view.release.screenshot_count;
                if (pressed & PSP_CTRL_DOWN) view.screenshot = (view.screenshot + 1) % shots;
                if (pressed & PSP_CTRL_UP) view.screenshot = (view.screenshot + shots - 1) % shots;
                if (pressed & PSP_CTRL_CROSS) view.fullscreen = 1;
            } else if (view.detail_tab == COMMENTS) {
                if ((pressed & PSP_CTRL_TRIANGLE && view.comment_count > 0 && view.comment_page < 9999) ||
                    (pressed & PSP_CTRL_SQUARE && view.comment_page > 0) ||
                    (pressed & PSP_CTRL_CROSS && view.comment_count < 0)) {
                    if ((pressed & PSP_CTRL_TRIANGLE) && view.comment_count > 0 && view.comment_page < 9999)
                        ++view.comment_page;
                    else if ((pressed & PSP_CTRL_SQUARE) && view.comment_page > 0) --view.comment_page;
                    view.comment_count = -2;
                    view.comment = 0;
                    view.reveal = 0;
                } else if (view.comment_count > 0) {
                    if (pressed & PSP_CTRL_CROSS) view.reveal = 1;
                    if (pressed & PSP_CTRL_UP) { view.comment = (view.comment + view.comment_count - 1) % view.comment_count; view.reveal = 0; }
                    if (pressed & PSP_CTRL_DOWN) { view.comment = (view.comment + 1) % view.comment_count; view.reveal = 0; }
                }
            }
        }
        else if (pressed & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)) {
            int shift = pressed & PSP_CTRL_RTRIGGER ? 1 : TABS - 1;
            if ((view.tab + shift) % TABS == OPTIONS) settings_from = view.tab;
            view.tab = (view.tab + shift) % TABS;
            view.notice = 0;
        } else if (pressed & PSP_CTRL_START) {
            if (view.tab != OPTIONS) settings_from = view.tab;
            view.tab = OPTIONS;
            view.notice = 0;
        } else if (view.tab == OPTIONS) {
            if (pressed & PSP_CTRL_UP) view.option = (view.option + OPTIONS_COUNT - 1) % OPTIONS_COUNT;
            if (pressed & PSP_CTRL_DOWN) view.option = (view.option + 1) % OPTIONS_COUNT;
            if (pressed & PSP_CTRL_CROSS) {
                if (view.option == SET_EXIT) {
                    if (checkpoint.played.frames) { progress_retry_at = 0; continue; }
                    if (!history_can_leave(&view, &history, &history_retry_at, catalog, profile, actions)) continue;
                    break;
                }
                if (view.option == SET_LOGOUT) { view.confirm_logout = 1; view.notice = 0; continue; }
                if (view.option == SET_DEBUG) { view.debug = 1; view.notice = 0; continue; }
                if (view.option == SET_CONTROLS) { view.controls = 1; continue; }
                if (view.option == SET_HUBS) {
                    view.show_hubs = 1;
                    view.hub_selection = 0;
                    view.hub_mode = HUB_HOME;
                    view.hub_notice = home_hubs_load(settings->executable, &view.hubs) ? 2 : 0;
                    continue;
                }
                if (view.option == SET_LANGUAGE) settings->language = (settings->language + 1) % 3;
                if (view.option == SET_POSTERS) settings->list_posters = !settings->list_posters;
                if (view.option == SET_SPOILERS) settings->hide_spoilers = !settings->hide_spoilers;
                view.notice = settings_save(settings) != 0;
            }
        } else if (view.tab == ACCOUNT) {
            if (pressed & PSP_CTRL_CROSS) view.tab = LIBRARY;
            if (network_ready && !checkpoint.played.frames && (pressed & PSP_CTRL_SELECT)) {
                char id_text[16];
                if (cancel_fetch(&view, &history, &history_retry_at)) {
                    reject_active_profile(&view, catalog, profile, actions, &history);
                    history_retry_at = 0;
                }
                if (power_state_exit_requested() || power_state_network_changed()) continue;
                sceGuTerm();
                display_initialized = 0;
                if (osk_input(ui_string(settings, "ID профиля Anixart", "Anixart profile ID"), id_text, sizeof(id_text)) == 0) {
                    char *end;
                    long id = strtol(id_text, &end, 10);
                    Profile verified = { .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
                    ProfileVerification status = PROFILE_UNAVAILABLE;
                    if (end != id_text && !*end && id > 0 && id <= INT_MAX && power_state_network_current(generation))
                        status = actions->profile(token, (int)id, &verified);
                    if (status == PROFILE_CONFIRMED && power_state_network_current(generation)) {
                        if (profile->id != verified.id) reject_profile(&view, catalog, profile, actions);
                        else reset_profile_view(&view);
                        *profile = verified;
                        actions->bind_profile(profile->id);
                        if (history.profile == profile->id) history_queue_reauthorize(&history.queue);
                        profile_id_save(settings->executable, token, profile->id);
                        stats_requested = 0;
                        history_retry_at = 0;
                        view.notice = 1;
                    } else if (api_profile_invalidates(profile->id, (int)id, status)) {
                        reject_active_profile(&view, catalog, profile, actions, &history);
                        history_retry_at = 0;
                    } else view.notice = -1;
                }
                reset_display = 1;
                previous = 0xffffffffu;
            }
            if (pressed & PSP_CTRL_TRIANGLE) {
                if (fetch.kind != FETCH_HISTORY) atomic_store(&fetch.cancelled, 1);
                profile->favorites = -1;
                for (int i = 0; i < 5; ++i) profile->counts[i] = -1;
                stats_requested = 0;
            }
        } else if (view.tab == LIBRARY && (pressed & PSP_CTRL_SELECT)) {
            if (fetch.thread >= 0) atomic_store(&fetch.cancelled, 1);
            clear_catalog_cache();
            view.library = (Page){ .status = LOADING };
            view.notice = 0;
        } else if (view.tab == FIND && ((pressed & PSP_CTRL_SELECT) ||
                   ((pressed & PSP_CTRL_CROSS) && page->status == IDLE))) {
            char query[sizeof(view.query)];
            sceGuTerm();
            display_initialized = 0;
            int result = osk_input(ui_string(settings, "Поиск аниме", "Search anime"), query, sizeof(query));
            if (result == 0) {
                snprintf(view.query, sizeof(view.query), "%s", query);
                *page = (Page){ .status = LOADING };
            }
            reset_display = 1;
            previous = 0xffffffffu;
        } else if (pressed & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT)) {
            int forward = !!(pressed & PSP_CTRL_RIGHT);
            if (view.tab == DISCOVER) {
                view.shelf = (view.shelf + (forward ? 1 : 3)) % 4;
                view.selected = 0;
                view.more = (Page){0};
                if (view.shelf == 1 && visible_releases(catalog, DISCOVER_RECOMMENDED, items) == 0)
                    view.more.status = LOADING;
            } else if (view.tab == LIBRARY) {
                view.list = (view.list + (forward ? 1 : 6)) % 7;
                *page = (Page){ .status = LOADING };
            }
        } else if (view.tab == DISCOVER && (pressed & PSP_CTRL_TRIANGLE) &&
                   (!page || (view.shelf == 1 && page->status == LOADED && !count))) {
            int first = view.shelf == 2 ? 1 : view.shelf == 1 && !page && count ? catalog->recommendations_page + 1 : 0;
            view.more = (Page){ .status = LOADING, .page = first };
        } else if (page && page->status == LOADED && (pressed & (PSP_CTRL_SQUARE | PSP_CTRL_TRIANGLE))) {
            if ((pressed & PSP_CTRL_TRIANGLE) && page->next && page->page < 9999) ++page->page;
            else if ((pressed & PSP_CTRL_SQUARE) && page->page > 0) --page->page;
            else if ((pressed & PSP_CTRL_SQUARE) && view.tab == DISCOVER) { view.more = (Page){0}; continue; }
            else continue;
            page->status = LOADING;
            *selected = 0;
        } else if ((pressed & PSP_CTRL_CROSS) && page && page->status == FAILED) page->status = LOADING;
        else if (count) {
            if (pressed & PSP_CTRL_CROSS) {
                view.details = 1;
                view.detail_tab = INFO;
                view.description = NULL;
                view.screenshot = view.comment = 0;
                view.comment_count = -2;
                view.comment_page = view.reveal = view.notice = 0;
                view.bookmark_changed = 0;
                view.video.release = items[*selected]->id;
                reload_video_choices(&view, VIDEO_DUB);
                view.release = (ReleaseDetails){0};
                view.detail_status = LOADING;
                view.bookmark = 0;
            }
            else if (pressed & PSP_CTRL_UP) *selected = (*selected + count - 1) % count;
            else if (pressed & PSP_CTRL_DOWN) *selected = (*selected + 1) % count;
        }
    }
    cancel_fetch(&view, &history, &history_retry_at);
    if (wifi.thread >= 0) {
        sceKernelWaitThreadEnd(wifi.thread, NULL);
        sceKernelDeleteThread(wifi.thread);
    }
    finish_catalog_shutdown(&view, &history, &checkpoint, &display_initialized, reset_display, observed_generation);
    clear_catalog_cache();
    if (display_initialized && !osk_display_owned() && !power_state_wake_pending()) sceGuTerm();
    if (result == UI_LOGOUT) {
        secret_clear(&view, sizeof(view));
        secret_clear(&library, sizeof(library));
        secret_clear(&search_results, sizeof(search_results));
        secret_clear(&more_results, sizeof(more_results));
    }
    return result;
}
