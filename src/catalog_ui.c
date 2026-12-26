#include "catalog_ui.h"

#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { WIDTH = 480, HEIGHT = 272, STRIDE = 512,
       FRAME_BYTES = STRIDE * HEIGHT * 4, VISIBLE_ROWS = 10 };

/* PSPGU colors are ABGR. */
static const unsigned int background = 0xff1d1518;
static const unsigned int panel = 0xff302328;
static const unsigned int highlight = 0xff493039;
static const unsigned int accent = 0xff5858f8;
static const unsigned int white = 0xfffaf3f5;
static const unsigned int muted = 0xffbdadb5;
static unsigned int __attribute__((aligned(16))) display_list[4096];

typedef struct { unsigned int color; short x, y, z, padding; } Vertex;

static void rectangle(short x, short y, short w, short h, unsigned int color)
{
    Vertex *vertices = sceGuGetMemory(2 * sizeof(*vertices));
    vertices[0] = (Vertex){ color, x, y, 0, 0 };
    vertices[1] = (Vertex){ color, x + w, y + h, 0, 0 };
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                   2, NULL, vertices);
}

static void text(int x, int y, unsigned int color, const char *line)
{
    while (*line && x <= WIDTH - 8) {
        pspDebugScreenPutChar(x, y, color, (unsigned char)*line++);
        x += 7;
    }
}

static void init_display(void)
{
    pspDebugScreenInitEx(NULL, PSP_DISPLAY_PIXEL_FORMAT_8888, 0);
    pspDebugScreenEnableBackColor(0);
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
}

static size_t window_start(size_t selected)
{
    return selected / VISIBLE_ROWS * VISIBLE_ROWS;
}

static void draw_frame(const Catalog *catalog, const char *version, int log_status,
                       size_t selected, int details, int draw_offset)
{
    const size_t start = window_start(selected);
    const size_t end = start + VISIBLE_ROWS < catalog->count ? start + VISIBLE_ROWS : catalog->count;
    sceGuStart(GU_DIRECT, display_list);
    sceGuClearColor(background);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    rectangle(0, 0, WIDTH, 36, panel);
    rectangle(0, 35, WIDTH, 1, accent);
    rectangle(0, 240, WIDTH, 32, panel);
    if (details) {
        rectangle(14, 54, 452, 158, panel);
    } else if (catalog->count) {
        short y = (short)(47 + (selected - start) * 18);
        rectangle(12, y, 456, 17, highlight);
        rectangle(12, y, 3, 17, accent);
    }
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);

    /* The SDK's bitmap font writes directly to the uncached draw buffer. */
    pspDebugScreenSetOffset(draw_offset);
    text(14, 14, accent, "HIKARI");
    text(78, 14, white, details ? "RELEASE" : "DISCOVER");
    text(366, 14, muted, version);
    char label[96];
    if (details) {
        const Release *release = &catalog->items[selected];
        snprintf(label, sizeof(label), "%.60s", release->title);
        text(26, 69, white, label);
        if (strlen(release->title) > 60) text(26, 83, white, release->title + 60);
        snprintf(label, sizeof(label), "ID: %d", release->id);
        text(26, 111, muted, label);
        snprintf(label, sizeof(label), "Year: %s", release->year[0] ? release->year : "--");
        text(26, 130, muted, label);
        if (release->episodes_total > 0) {
            snprintf(label, sizeof(label), "Episodes: %d / %d", release->episodes_released, release->episodes_total);
        } else if (release->episodes_released > 0) {
            snprintf(label, sizeof(label), "Episodes released: %d", release->episodes_released);
        } else {
            snprintf(label, sizeof(label), "Episodes: --");
        }
        text(26, 149, muted, label);
        text(14, 247, white, "Circle: back");
    } else {
        if (!catalog->count) text(20, 56, muted, "No releases in supported arrays.");
        for (size_t i = start; i < end; ++i) {
            const Release *release = &catalog->items[i];
            int y = (int)(51 + (i - start) * 18);
            snprintf(label, sizeof(label), "%.45s%s", release->title,
                     strlen(release->title) > 45 ? "..." : "");
            text(20, y, i == selected ? white : muted, label);
            snprintf(label, sizeof(label), "%10d", release->id);
            text(388, y, muted, label);
        }
        snprintf(label, sizeof(label), "%u-%u / %u%s", (unsigned int)(catalog->count ? start + 1 : 0),
                 (unsigned int)end, (unsigned int)catalog->count, catalog->truncated ? "+" : "");
        text(360, 247, muted, label);
        text(14, 247, white, "Up/Down: select  L/R: page  X: details  O: exit");
    }
    if (log_status < 0) {
        snprintf(label, sizeof(label), "Log I/O error: 0x%08X", (unsigned int)log_status);
        text(14, 260, muted, label);
    }
}

void catalog_ui_run(const Catalog *catalog, const char *version, int log_status)
{
    size_t selected = 0;
    int details = 0, draw_offset = FRAME_BYTES, displayed = 0;
    unsigned int previous = PSP_CTRL_CROSS | PSP_CTRL_CIRCLE;
    init_display();
    for (;;) {
        draw_frame(catalog, version, log_status, selected, details, draw_offset);
        sceDisplayWaitVblankStart();
        draw_offset = (int)(uintptr_t)sceGuSwapBuffers();
        if (!displayed) {
            sceGuDisplay(GU_TRUE);
            displayed = 1;
        }
        sceDisplayWaitVblankStart();

        for (;;) {
            SceCtrlData pad;
            if (sceCtrlReadBufferPositive(&pad, 1) <= 0) continue;
            unsigned int pressed = pad.Buttons & ~previous;
            previous = pad.Buttons;
            if (pressed & PSP_CTRL_CIRCLE) {
                if (!details) goto done;
                details = 0;
                break;
            }
            if (details || !catalog->count) continue;
            if (pressed & PSP_CTRL_CROSS) details = 1;
            else if (pressed & PSP_CTRL_UP) selected = (selected + catalog->count - 1) % catalog->count;
            else if (pressed & PSP_CTRL_DOWN) selected = (selected + 1) % catalog->count;
            else if (pressed & PSP_CTRL_LTRIGGER) {
                size_t start = window_start(selected);
                selected = start ? start - VISIBLE_ROWS : 0;
            } else if (pressed & PSP_CTRL_RTRIGGER) {
                size_t next = window_start(selected) + VISIBLE_ROWS;
                if (next < catalog->count) selected = next;
            } else continue;
            break;
        }
    }
done:
    sceGuTerm();
}
