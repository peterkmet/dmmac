/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "text.h"
#include "video.h"
#include <string.h>

/* Font cell layout. */
#define FONT_ROWS                6   /* pixel rows of a character cell */
#define FONT_STRIDE              128 /* bytes per font row, one per character code */
#define FONT_SIZE                (FONT_ROWS * FONT_STRIDE)
#define GLYPH_WIDTH              5 /* drawn pixels per character; bit 4 is the left pixel */
#define GLYPH_TOP_ABOVE_BASELINE 4 /* the cell starts 4 rows above the baseline */

static uint8_t font_data[FONT_SIZE];
static const uint8_t *font;

bool text_init(void)
{
    uint16_t size;
    const uint8_t *p = gfx_get_item(TEXT_FONT_ITEM, &size);
    if (!p || size != FONT_SIZE)
        return false;
    memcpy(font_data, p, FONT_SIZE);
    font = font_data;
    return true;
}

void text_draw(Bitmap *bm, Point point, uint8_t fg, uint8_t bg, const char *s)
{
    if (!font)
        return;
    int16_t x = point.x;
    int16_t y = point.y;
    for (; *s; s++, x += FONT_CHAR_WIDTH) {
        unsigned c = (uint8_t)*s;
        for (int r = 0; r < FONT_ROWS; r++) {
            int py = y - GLYPH_TOP_ABOVE_BASELINE + r;
            if (py < 0 || py >= bm->h)
                continue;
            /* codes >= 128 read into the next font rows, as in the original */
            unsigned i = c + r * FONT_STRIDE;
            uint8_t bits = i < FONT_SIZE ? font[i] : 0;
            /* one font row of the character: set pixels get fg, the others bg; outside pixels are clipped */
            for (int k = 0; k < GLYPH_WIDTH; k++) {
                int px = x + k;
                if (px >= 0 && px < bm->w)
                    bm->px[py * bm->w + px] = bits >> (GLYPH_WIDTH - 1 - k) & 1 ? fg : bg;
            }
        }
    }
}

void text_draw_screen(int16_t x, int16_t y, uint8_t fg, uint8_t bg, const char *s)
{
    Bitmap screen = video_get_screen();
    text_draw(&screen, (Point){x, y}, fg, bg, s);
}

bool text_get_size(const char *s, int16_t *w, int16_t *h)
{
    int n = s ? (int)strlen(s) : 0;
    if (n * FONT_CHAR_WIDTH - FONT_CHAR_GAP < 1)
        return false;
    *w = (int16_t)(n * FONT_CHAR_WIDTH - FONT_CHAR_GAP);
    *h = FONT_LINE_HEIGHT - FONT_BASELINE_GAP;
    return true;
}

void text_draw_centered(const Box *box, uint8_t fg, uint8_t bg, const char *s)
{
    int16_t tw, th;
    if (!text_get_size(s, &tw, &th))
        return;
    int16_t x = (int16_t)(box->x + (box->w - tw) / 2);
    int16_t y = (int16_t)(box->y + (box->h - th) / 2);
    text_draw_screen(x, (int16_t)(y + th - 1), fg, bg, s);
}
