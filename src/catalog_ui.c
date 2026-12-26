#include "catalog_ui.h"
#include "osk.h"
#include "ui_font.h"

#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <stdint.h>
#include <stdio.h>

enum { WIDTH = 480, HEIGHT = 272, STRIDE = 512, FRAME_BYTES = STRIDE * HEIGHT * 4, ROWS = 6 };
enum { DISCOVER, LIBRARY, FIND, ACCOUNT, TABS };
enum { IDLE, LOADING, LOADED, FAILED };
static const unsigned int background = 0xff21191c, panel = 0xff33282c,
    highlight = 0xff4c343d, accent = 0xff5858f8, white = 0xfffaf3f5, muted = 0xffc6b8bf;
static const char *const tabs[] = { "Обзор", "Мои списки", "Поиск", "Профиль" };
static const char *const shelves[] = { "Все подборки", "Рекомендации", "Сейчас смотрят", "Обсуждают" };
static const char *const lists[] = { "Смотрю", "В планах", "Просмотрено", "Отложено", "Брошено", "Избранное", "История" };
static const unsigned int sections[] = { 0, DISCOVER_RECOMMENDED, DISCOVER_WATCHING, DISCOVER_DISCUSSING };
static unsigned int __attribute__((aligned(16))) display_list[4096];
static Catalog library, search_results;

typedef struct { unsigned int color; short x, y, z, padding; } Vertex;
typedef struct { int status, page, next, total; size_t selected; } Page;
typedef struct {
    int tab, shelf, list, details, offset, displayed, log_status;
    size_t selected;
    Page library, search;
    char query[256];
} View;

static void rectangle(short x, short y, short w, short h, unsigned int color)
{
    Vertex *vertices = sceGuGetMemory(2 * sizeof(*vertices));
    vertices[0] = (Vertex){ color, x, y, 0, 0 };
    vertices[1] = (Vertex){ color, x + w, y + h, 0, 0 };
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2, NULL, vertices);
}

static void init_display(View *view)
{
    sceGuInit();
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
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    view->offset = FRAME_BYTES;
    view->displayed = 0;
}

static const char *title(const Release *release)
{
    return release->title_ru[0] ? release->title_ru : release->title;
}

static size_t visible_releases(const Catalog *catalog, unsigned int mask, const Release **items)
{
    size_t count = 0;
    for (size_t i = 0; i < catalog->count; ++i)
        if (!mask || (catalog->items[i].sections & mask)) items[count++] = &catalog->items[i];
    return count;
}

static void render(View *view, const Profile *profile, const char *version, const Release **items,
                   size_t count, size_t selected, const Page *page, const Catalog *source)
{
    size_t start = selected / ROWS * ROWS;
    size_t end = start + ROWS < count ? start + ROWS : count;
    int list_content = view->tab != ACCOUNT && !view->details && (!page || page->status == LOADED);
    sceGuStart(GU_DIRECT, display_list);
    sceGuClearColor(background);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    rectangle(0, 0, WIDTH, 57, panel);
    rectangle(0, 56, WIDTH, 1, accent);
    rectangle(14 + view->tab * 116, 32, 106, 21, highlight);
    rectangle(0, 244, WIDTH, 28, panel);
    if (view->details || view->tab == ACCOUNT || !list_content || !count) {
        rectangle(14, 91, 452, 143, panel);
    } else {
        for (size_t i = start; i < end; ++i) {
            short y = (short)(88 + (i - start) * 25);
            rectangle(14, y, 452, 22, i == selected ? highlight : panel);
            if (i == selected) rectangle(14, y, 3, 22, accent);
        }
    }
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    ui_font_target(view->offset);
    ui_font_text(14, 4, 120, 1, accent, "Hikari");
    ui_font_text(403, 9, 64, 0, muted, version);
    for (int i = 0; i < TABS; ++i)
        ui_font_text(23 + i * 116, 34, 100, 0, i == view->tab ? white : muted, tabs[i]);

    const char *heading = view->tab == DISCOVER ? shelves[view->shelf] :
        view->tab == LIBRARY ? lists[view->list] : view->tab == FIND ? view->query : "Аккаунт Anixart";
    ui_font_text(14, 62, 330, 1, white, view->details ? "О тайтле" : heading);
    char label[128];
    const char *footer = "L/R: раздел  Влево/вправо: подборка  X: открыть  O: выход";
    if (view->details) {
        const Release *release = items[selected];
        ui_font_text(26, 102, 421, 1, white, title(release));
        snprintf(label, sizeof(label), "Год: %s     ID: %d", release->year[0] ? release->year : "—", release->id);
        ui_font_text(26, 147, 418, 0, muted, label);
        if (release->episodes_total > 0)
            snprintf(label, sizeof(label), "Серии: %d / %d", release->episodes_released, release->episodes_total);
        else if (release->episodes_released > 0)
            snprintf(label, sizeof(label), "Вышло серий: %d", release->episodes_released);
        else snprintf(label, sizeof(label), "Число серий не указано");
        ui_font_text(26, 169, 418, 0, muted, label);
        footer = "O: вернуться к списку";
    } else if (view->tab == ACCOUNT) {
        ui_font_text(26, 100, 420, 1, white, profile->login[0] ? profile->login : "Мой профиль");
        if (profile->id > 0) {
            snprintf(label, sizeof(label), "ID: %d", profile->id);
            ui_font_text(26, 130, 420, 0, muted, label);
        }
        if (profile->rating >= 0)
            snprintf(label, sizeof(label), "Рейтинг: %d%s", profile->rating, profile->sponsor ? "   /   Спонсор" : "");
        else snprintf(label, sizeof(label), "%s", profile->sponsor ? "Спонсор" : "Вход подтверждён");
        ui_font_text(26, 149, 420, 0, muted, label);
        if (profile->watched >= 0) {
            snprintf(label, sizeof(label), "Просмотрено серий: %d", profile->watched);
            ui_font_text(26, 171, 420, 0, muted, label);
        }
        if (profile->counts[0] >= 0 && profile->counts[1] >= 0 && profile->favorites >= 0) {
            snprintf(label, sizeof(label), "Смотрю: %d   В планах: %d   Избранное: %d",
                     profile->counts[0], profile->counts[1], profile->favorites);
            ui_font_text(26, 193, 420, 0, muted, label);
        }
        ui_font_text(26, 214, 430, 0, accent, "X  Мои списки");
        footer = "L/R: раздел  X: мои списки  O: выход";
    } else if (page && page->status != LOADED) {
        const char *message = page->status == LOADING ? "Загрузка…" : page->status == FAILED ?
            "Не удалось загрузить данные" : "Нажмите X, чтобы найти тайтл";
        ui_font_text(26, 111, 421, 1, white, message);
        if (page->status == FAILED) ui_font_text(26, 148, 421, 0, muted, "X: повторить запрос");
    } else if (!count) {
        const char *empty = view->tab == FIND ? "Ничего не найдено" :
            source->unavailable ? "Обзор сейчас недоступен" : "Здесь пока пусто";
        ui_font_text(26, 111, 421, 1, white, empty);
    } else {
        for (size_t i = start; i < end; ++i) {
            const Release *release = items[i];
            int y = (int)(90 + (i - start) * 25);
            ui_font_text(25, y, 360, 0, i == selected ? white : muted, title(release));
            ui_font_text(413, y, 46, 0, muted, release->year);
        }
        if (page && (page->page || page->next))
            snprintf(label, sizeof(label), "Стр. %d%s", page->page + 1, page->next ? " >" : "");
        else snprintf(label, sizeof(label), "%u-%u / %u%s", (unsigned int)(start + 1),
                      (unsigned int)end, (unsigned int)count, source->truncated ? "+" : "");
        ui_font_text(379, 67, 90, 0, muted, label);
    }
    if (!view->details && view->tab == LIBRARY) footer = "L/R: раздел  Влево/вправо: список  X: открыть";
    if (!view->details && view->tab == FIND) footer = "L/R: раздел  SELECT: новый запрос  X: открыть";
    ui_font_text(14, 246, 452, 0, view->log_status < 0 ? accent : muted, footer);
    if (view->log_status < 0) {
        snprintf(label, sizeof(label), "Log I/O: 0x%08X", (unsigned int)view->log_status);
        ui_font_text(14, 258, 432, 0, accent, label);
    } else if (!view->details && page && page->status == LOADED) {
        ui_font_text(14, 258, 432, 0, muted, "□: предыдущая  △: следующая  O: выход");
    }
    sceDisplayWaitVblankStart();
    view->offset = (int)(uintptr_t)sceGuSwapBuffers();
    if (!view->displayed) {
        sceGuDisplay(GU_TRUE);
        view->displayed = 1;
    }
    sceDisplayWaitVblankStart();
}

int catalog_ui_run(const Catalog *catalog, const Profile *profile, const char *version, int log_status,
                   const char *token, LoadPage load_page)
{
    if (ui_font_init() != 0) return -1;
    View view = { .log_status = log_status };
    const Release *items[CATALOG_LIMIT];
    unsigned int previous = 0xffffffffu;
    init_display(&view);
    for (;;) {
        Page *page = view.tab == LIBRARY ? &view.library : view.tab == FIND ? &view.search : NULL;
        Catalog *remote = view.tab == LIBRARY ? &library : &search_results;
        size_t *selected = page ? &page->selected : &view.selected;
        if (view.tab == LIBRARY && page->status == IDLE) page->status = LOADING;
        if (page && page->status == LOADING) {
            render(&view, profile, version, items, 0, 0, page, remote);
            enum LibraryList list = view.tab == FIND ? SEARCH : (enum LibraryList)view.list;
            page->status = load_page(token, list, page->page, view.query, remote, &page->next,
                                     &page->total) == 0 ? LOADED : FAILED;
        }
        const Catalog *source = page ? remote : catalog;
        size_t count = view.tab == ACCOUNT || (page && page->status != LOADED) ? 0 :
            visible_releases(source, page ? 0 : sections[view.shelf], items);
        if (*selected >= count) *selected = 0;
        render(&view, profile, version, items, count, *selected, page, source);

        unsigned int pressed = 0;
        while (!pressed) {
            SceCtrlData pad;
            if (sceCtrlReadBufferPositive(&pad, 1) <= 0) continue;
            pressed = pad.Buttons & ~previous;
            previous = pad.Buttons;
        }
        if (pressed & PSP_CTRL_CIRCLE) {
            if (view.details) view.details = 0;
            else break;
        } else if (view.details) continue;
        else if (pressed & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)) {
            int shift = pressed & PSP_CTRL_RTRIGGER ? 1 : TABS - 1;
            view.tab = (view.tab + shift) % TABS;
        } else if (view.tab == ACCOUNT) {
            if (pressed & PSP_CTRL_CROSS) view.tab = LIBRARY;
        } else if (view.tab == FIND && ((pressed & PSP_CTRL_SELECT) ||
                   ((pressed & PSP_CTRL_CROSS) && page->status == IDLE))) {
            char query[sizeof(view.query)];
            sceGuTerm();
            int result = osk_input("Search anime", query, sizeof(query));
            if (result == 0) {
                snprintf(view.query, sizeof(view.query), "%s", query);
                *page = (Page){ .status = LOADING };
            }
            init_display(&view);
            previous = 0xffffffffu;
        } else if (pressed & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT)) {
            int forward = !!(pressed & PSP_CTRL_RIGHT);
            if (view.tab == DISCOVER) {
                view.shelf = (view.shelf + (forward ? 1 : 3)) % 4;
                *selected = 0;
            } else if (view.tab == LIBRARY) {
                view.list = (view.list + (forward ? 1 : 6)) % 7;
                *page = (Page){ .status = LOADING };
            }
        } else if (page && page->status == LOADED && (pressed & (PSP_CTRL_SQUARE | PSP_CTRL_TRIANGLE))) {
            if ((pressed & PSP_CTRL_TRIANGLE) && page->next && page->page < 9999) ++page->page;
            else if ((pressed & PSP_CTRL_SQUARE) && page->page > 0) --page->page;
            else continue;
            page->status = LOADING;
            *selected = 0;
        } else if ((pressed & PSP_CTRL_CROSS) && page && page->status == FAILED) page->status = LOADING;
        else if (count) {
            if (pressed & PSP_CTRL_CROSS) view.details = 1;
            else if (pressed & PSP_CTRL_UP) *selected = (*selected + count - 1) % count;
            else if (pressed & PSP_CTRL_DOWN) *selected = (*selected + 1) % count;
        }
    }
    sceGuTerm();
    return 0;
}
