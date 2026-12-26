#include "ui_font.h"
#include "api.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include <pspge.h>
#include <stdint.h>
#include <string.h>

enum { GLYPHS = 164, CELL = 24, STRIDE = 512 };
typedef struct {
    unsigned char pixels[CELL * CELL];
    int width, height, left, top, advance;
} Glyph;

extern const unsigned char hikari_font_start[], hikari_font_end[];
extern const unsigned char hikari_symbols_start[], hikari_symbols_end[], hikari_cjk_start[], hikari_cjk_end[];
static Glyph cache[2][GLYPHS];
typedef struct { unsigned int cp; int large; Glyph glyph; } ExtraGlyph;
static ExtraGlyph extras[48];
static unsigned int replacement;
static FT_Library library;
static FT_Face faces[3];
static int initialized;
static unsigned int *target;
static const unsigned int symbols[] = { 0x401, 0x451, 0x2026, 0x25a1, 0x25b3 };

static int glyph_slot(unsigned int cp)
{
    if (cp == 0x2013 || cp == 0x2014) cp = '-';
    if (cp >= 32 && cp <= 126) return (int)cp - 32;
    if (cp >= 0x410 && cp <= 0x44f) return 95 + (int)cp - 0x410;
    for (int i = 0; i < 5; ++i)
        if (cp == symbols[i]) return 159 + i;
    return -1;
}

static void store_glyph(Glyph *glyph, FT_GlyphSlot slot)
{
    glyph->width = slot->bitmap.width > CELL ? CELL : (int)slot->bitmap.width;
    glyph->height = slot->bitmap.rows > CELL ? CELL : (int)slot->bitmap.rows;
    glyph->left = slot->bitmap_left;
    glyph->top = slot->bitmap_top;
    glyph->advance = (int)(slot->advance.x >> 6);
    for (int row = 0; row < glyph->height; ++row)
        memcpy(glyph->pixels + row * CELL, slot->bitmap.buffer + row * slot->bitmap.pitch,
               (size_t)glyph->width);
}

int ui_font_init(void)
{
    if (initialized) return 0;
    if (FT_Init_FreeType(&library)) return -1;
    const unsigned char *const start[] = { hikari_font_start, hikari_symbols_start, hikari_cjk_start };
    const unsigned char *const end[] = { hikari_font_end, hikari_symbols_end, hikari_cjk_end };
    int rc = 0;
    for (int i = 0; i < 3 && rc == 0; ++i)
        rc = FT_New_Memory_Face(library, start[i], (FT_Long)((uintptr_t)end[i] - (uintptr_t)start[i]), 0, &faces[i]);
    if (rc == 0) {
        for (int size = 0; size < 2 && rc == 0; ++size) {
            rc = FT_Set_Pixel_Sizes(faces[0], 0, size ? 20 : 13);
            for (int i = 0; i < GLYPHS && rc == 0; ++i) {
                unsigned int cp = i < 95 ? (unsigned int)i + 32 :
                    i < 159 ? (unsigned int)(i - 95) + 0x410 : symbols[i - 159];
                rc = FT_Load_Char(faces[0], cp, FT_LOAD_RENDER);
                if (rc) break;
                store_glyph(&cache[size][i], faces[0]->glyph);
            }
        }
    }
    if (rc) {
        for (int i = 0; i < 3; ++i) if (faces[i]) {
            FT_Done_Face(faces[i]);
            faces[i] = NULL;
        }
        FT_Done_FreeType(library);
    }
    else initialized = 1;
    return rc ? -1 : 0;
}

static const Glyph *find_glyph(unsigned int cp, int large)
{
    if (cp < 32 || cp == 127 || cp == 0xa0) cp = ' ';
    int slot = glyph_slot(cp);
    if (slot >= 0) return &cache[large][slot];
    for (size_t i = 0; i < sizeof(extras) / sizeof(extras[0]); ++i)
        if (extras[i].cp == cp && extras[i].large == large) return &extras[i].glyph;
    for (size_t i = 0; i < 3; ++i) {
        FT_Face face = faces[i];
        if (!FT_Get_Char_Index(face, cp) || FT_Set_Pixel_Sizes(face, 0, large ? 20 : 13) ||
            FT_Load_Char(face, cp, FT_LOAD_RENDER)) continue;
        ExtraGlyph *entry = &extras[replacement++ % (sizeof(extras) / sizeof(extras[0]))];
        entry->cp = cp;
        entry->large = large;
        store_glyph(&entry->glyph, face->glyph);
        return &entry->glyph;
    }
    return &cache[large][glyph_slot(0x25a1)];
}

void ui_font_target(int offset)
{
    target = (unsigned int *)(((uintptr_t)sceGeEdramGetAddr() | 0x40000000u) + (unsigned int)offset);
}

static const char *draw_line(int x, int y, int width, int large, unsigned int color, const char *value)
{
    int right = x + width;
    int baseline = y + (large ? 20 : 13);
    const unsigned char *p = (const unsigned char *)value;
    while (*p) {
        if (*p == '\n') return (const char *)p + 1;
        const unsigned char *start = p;
        const Glyph *g = find_glyph(utf8_next(&p), large);
        if (x + g->advance > right) return (const char *)start;
        for (int r = 0; r < g->height; ++r) {
            int py = baseline - g->top + r;
            if (py < 0 || py >= 272) continue;
            for (int c = 0; c < g->width; ++c) {
                int px = x + g->left + c;
                unsigned int alpha = g->pixels[r * CELL + c];
                if (!alpha || px < 0 || px >= 480 || px >= right) continue;
                unsigned int *pixel = &target[py * STRIDE + px];
                unsigned int previous = *pixel;
                unsigned int rb = ((color & 0xff00ff) * alpha + (previous & 0xff00ff) * (256 - alpha)) >> 8;
                unsigned int green = ((color & 0xff00) * alpha + (previous & 0xff00) * (256 - alpha)) >> 8;
                *pixel = 0xff000000 | (rb & 0xff00ff) | (green & 0xff00);
            }
        }
        x += g->advance;
    }
    return (const char *)p;
}

void ui_font_text(int x, int y, int width, int large, unsigned int color, const char *value)
{
    draw_line(x, y, width, large, color, value);
}

const char *ui_font_wrap(int x, int y, int width, int lines, unsigned int color, const char *value)
{
    for (int i = 0; i < lines && *value; ++i)
        value = draw_line(x, y + i * 17, width, 0, color, value);
    return value;
}
