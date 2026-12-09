/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "scale.h"
#include "video.h"
#include <math.h>
#include <stdbool.h>

/* The pixels of an output row of Scale3x. */
#define COLUMN_LEFT   0
#define COLUMN_MIDDLE 1
#define COLUMN_RIGHT  2

/* The 3x3 neighborhood of a source pixel, AdvMAME names: A B C above, D E F on the row (E the pixel), G H I below. */
typedef struct {
    uint8_t A, B, C, D, E, F, G, H, I;
} Neighborhood;

/* The source pixel at (x, y); positions outside the image repeat the edge pixel. */
static uint8_t pixel(const uint8_t *src, int w, int h, int x, int y)
{
    x = x < 0 ? 0 : x >= w ? w - 1 : x;
    y = y < 0 ? 0 : y >= h ? h - 1 : y;
    return src[y * w + x];
}

void scale2x(const uint8_t *src, int w, int h, uint8_t *dst)
{
    /* Neighbors use the AdvMAME names: A B C above, D E F on the row (E the pixel), G H I below. */
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t B = pixel(src, w, h, x, y - 1);
            uint8_t D = pixel(src, w, h, x - 1, y);
            uint8_t E = pixel(src, w, h, x, y);
            uint8_t F = pixel(src, w, h, x + 1, y);
            uint8_t H = pixel(src, w, h, x, y + 1);
            uint8_t *o = dst + 2 * y * 2 * w + 2 * x;
            bool on = B != H && D != F;
            o[0] = on && D == B ? D : E;
            o[1] = on && B == F ? F : E;
            o[2 * w] = on && D == H ? D : E;
            o[2 * w + 1] = on && H == F ? F : E;
        }
}

/* The neighborhood of the source pixel at (x, y). */
static inline Neighborhood neighborhood(const uint8_t *src, int w, int h, int x, int y)
{
    return (Neighborhood){
        pixel(src, w, h, x - 1, y - 1), pixel(src, w, h, x, y - 1), pixel(src, w, h, x + 1, y - 1),
        pixel(src, w, h, x - 1, y),     pixel(src, w, h, x, y),     pixel(src, w, h, x + 1, y),
        pixel(src, w, h, x - 1, y + 1), pixel(src, w, h, x, y + 1), pixel(src, w, h, x + 1, y + 1),
    };
}

/* Writes the 3x3 output block of one source pixel; pitch is the length of an output row. */
static inline void write_block(const Neighborhood *n, uint8_t *out_top, int pitch)
{
    uint8_t *out_middle = out_top + pitch;
    uint8_t *out_bottom = out_middle + pitch;
    out_top[COLUMN_LEFT] = n->E;
    out_top[COLUMN_MIDDLE] = n->E;
    out_top[COLUMN_RIGHT] = n->E;
    out_middle[COLUMN_LEFT] = n->E;
    out_middle[COLUMN_MIDDLE] = n->E;
    out_middle[COLUMN_RIGHT] = n->E;
    out_bottom[COLUMN_LEFT] = n->E;
    out_bottom[COLUMN_MIDDLE] = n->E;
    out_bottom[COLUMN_RIGHT] = n->E;
    if (n->B == n->H || n->D == n->F)
        return;
    out_top[COLUMN_LEFT] = n->D == n->B ? n->D : n->E;
    out_top[COLUMN_MIDDLE] = (n->D == n->B && n->E != n->C) || (n->B == n->F && n->E != n->A) ? n->B : n->E;
    out_top[COLUMN_RIGHT] = n->B == n->F ? n->F : n->E;
    out_middle[COLUMN_LEFT] = (n->D == n->B && n->E != n->G) || (n->D == n->H && n->E != n->A) ? n->D : n->E;
    out_middle[COLUMN_RIGHT] = (n->B == n->F && n->E != n->I) || (n->H == n->F && n->E != n->C) ? n->F : n->E;
    out_bottom[COLUMN_LEFT] = n->D == n->H ? n->D : n->E;
    out_bottom[COLUMN_MIDDLE] = (n->D == n->H && n->E != n->I) || (n->H == n->F && n->E != n->G) ? n->H : n->E;
    out_bottom[COLUMN_RIGHT] = n->H == n->F ? n->F : n->E;
}

void scale3x(const uint8_t *src, int w, int h, uint8_t *dst)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            Neighborhood n = neighborhood(src, w, h, x, y);
            write_block(&n, dst + 3 * y * 3 * w + 3 * x, 3 * w);
        }
}

OutputLayout output_layout(int out_w, int out_h)
{
    float sx = (float)out_w / SCREEN_W;
    float sy = (float)out_h / SCREEN_H;
    float s = sx < sy ? sx : sy;
    if (s <= 0)
        s = 1; /* minimized window: avoid a zero scale */
    return (OutputLayout){s, (out_w - SCREEN_W * s) / 2, (out_h - SCREEN_H * s) / 2};
}

static int clamp(int v, int max)
{
    return v < 0 ? 0 : v > max ? max : v;
}

void output_map_mouse(const OutputLayout *layout, int out_x, int out_y, int *gx, int *gy)
{
    *gx = clamp((int)floorf((out_x - layout->x) / layout->scale), SCREEN_W - 1);
    *gy = clamp((int)floorf((out_y - layout->y) / layout->scale), SCREEN_H - 1);
}
