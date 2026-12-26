#include "ui_font.h"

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
static Glyph cache[2][GLYPHS];
static unsigned int *target;

static int glyph_slot(unsigned int cp)
{
    if (cp == 0x2013 || cp == 0x2014) cp = '-';
    static const unsigned int symbols[] = { 0x401, 0x451, 0x2026, 0x25a1, 0x25b3 };
    if (cp >= 32 && cp <= 126) return (int)cp - 32;
    if (cp >= 0x410 && cp <= 0x44f) return 95 + (int)cp - 0x410;
    for (int i = 0; i < 5; ++i)
        if (cp == symbols[i]) return 159 + i;
    return '?' - 32;
}

int ui_font_init(void)
{
    FT_Library library;
    FT_Face face;
    if (FT_Init_FreeType(&library)) return -1;
    int rc = FT_New_Memory_Face(library, hikari_font_start,
        (FT_Long)((uintptr_t)hikari_font_end - (uintptr_t)hikari_font_start), 0, &face);
    if (rc == 0) {
        for (int size = 0; size < 2 && rc == 0; ++size) {
            static const unsigned int symbols[] = { 0x401, 0x451, 0x2026, 0x25a1, 0x25b3 };
            rc = FT_Set_Pixel_Sizes(face, 0, size ? 20 : 13);
            for (int i = 0; i < GLYPHS && rc == 0; ++i) {
                unsigned int cp = i < 95 ? (unsigned int)i + 32 :
                    i < 159 ? (unsigned int)(i - 95) + 0x410 : symbols[i - 159];
                rc = FT_Load_Char(face, cp, FT_LOAD_RENDER);
                if (rc) break;
                FT_GlyphSlot slot = face->glyph;
                Glyph *glyph = &cache[size][i];
                glyph->width = slot->bitmap.width > CELL ? CELL : (int)slot->bitmap.width;
                glyph->height = slot->bitmap.rows > CELL ? CELL : (int)slot->bitmap.rows;
                glyph->left = slot->bitmap_left;
                glyph->top = slot->bitmap_top;
                glyph->advance = (int)(slot->advance.x >> 6);
                for (int row = 0; row < glyph->height; ++row)
                    memcpy(glyph->pixels + row * CELL, slot->bitmap.buffer + row * slot->bitmap.pitch,
                           (size_t)glyph->width);
            }
        }
        FT_Done_Face(face);
    }
    FT_Done_FreeType(library);
    return rc ? -1 : 0;
}

void ui_font_target(int offset)
{
    target = (unsigned int *)(((uintptr_t)sceGeEdramGetAddr() | 0x40000000u) + (unsigned int)offset);
}

static unsigned int next_char(const unsigned char **text)
{
    const unsigned char *p = *text;
    unsigned int cp = *p++;
    unsigned int bytes = cp >= 0xc2 && cp <= 0xdf ? 1 :
                         cp >= 0xe0 && cp <= 0xef ? 2 : cp >= 0xf0 && cp <= 0xf4 ? 3 : 0;
    if (bytes) {
        cp &= 0x7f >> (bytes + 1);
        while (bytes && (*p & 0xc0) == 0x80) {
            cp = (cp << 6) | (*p++ & 63);
            --bytes;
        }
        if (bytes) cp = '?';
    }
    *text = p;
    return cp;
}

void ui_font_text(int x, int y, int width, int large, unsigned int color, const char *value)
{
    int right = x + width;
    int baseline = y + (large ? 20 : 13);
    const unsigned char *p = (const unsigned char *)value;
    while (*p) {
        const Glyph *g = &cache[large][glyph_slot(next_char(&p))];
        if (x + g->advance > right) break;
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
}
