#ifndef HIKARI_UI_FONT_H
#define HIKARI_UI_FONT_H

int ui_font_init(void);
void ui_font_target(int offset);
void ui_font_text(int x, int y, int width, int large, unsigned int color, const char *value);
const char *ui_font_wrap(int x, int y, int width, int lines, unsigned int color, const char *value);

#endif
