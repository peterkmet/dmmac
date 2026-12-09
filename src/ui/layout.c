/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "layout.h"
#include "bytes.h"
#include "graphics.h"
#include "ids.h"

/* First word of the layout data. */
#define LAYOUT_SIGNATURE 0xfc0d
#define S16(p, i)        ((int16_t)be16((p) + 2 * (i))) /* signed word i */

/* Zone record types: 0-8 a point with an alignment, 9 a size, 10-18 a point inside the rectangle of
   another point, with the alignment type - 10. Type 1 with a size parent is a translation. */
#define ALIGN_CENTER            0
#define ALIGN_TOP_LEFT          1
#define ALIGN_TOP_RIGHT         2
#define ALIGN_BOTTOM_RIGHT      3
#define ALIGN_BOTTOM_LEFT       4
#define ALIGN_TOP_CENTER        5
#define ALIGN_CENTER_RIGHT      6
#define ALIGN_BOTTOM_CENTER     7
#define ALIGN_CENTER_LEFT       8
#define RECORD_TRANSLATION      1
#define RECORD_SIZE             9
#define RECORD_INNER_POINT      10
#define RECORD_INNER_POINT_LAST 18
#define CLIP_NONE               20000
/* The layout graphic: signature and range count words, ranges of 2 words, then zone records of 4 words. */
#define LAYOUT_HEADER_BYTES     4
#define RANGE_BYTES             4
#define ZONE_RECORD_BYTES       8

/* Where the alignment point lies on one axis of a rectangle. */
#define EDGE_START  0
#define EDGE_CENTER 1
#define EDGE_END    2

/* The edge of the alignment point on each axis. */
typedef struct {
    int8_t x, y;
} AlignmentEdges;

/* A distance in pixels on each axis. */
typedef struct {
    int16_t x, y;
} Offset;

/* The drawn part of an item on one axis: the skipped source pixels, the start and the size on the screen. */
typedef struct {
    int16_t source, start, size;
} Span;

/* The edges of the alignment point of each alignment type. */
static const AlignmentEdges alignment_edges[] = {
    [ALIGN_CENTER] = {.x = EDGE_CENTER, .y = EDGE_CENTER},
    [ALIGN_TOP_LEFT] = {.x = EDGE_START,  .y = EDGE_START },
    [ALIGN_TOP_RIGHT] = {.x = EDGE_END,    .y = EDGE_START },
    [ALIGN_BOTTOM_RIGHT] = {.x = EDGE_END,    .y = EDGE_END   },
    [ALIGN_BOTTOM_LEFT] = {.x = EDGE_START,  .y = EDGE_END   },
    [ALIGN_TOP_CENTER] = {.x = EDGE_CENTER, .y = EDGE_START },
    [ALIGN_CENTER_RIGHT] = {.x = EDGE_END,    .y = EDGE_CENTER},
    [ALIGN_BOTTOM_CENTER] = {.x = EDGE_CENTER, .y = EDGE_END   },
    [ALIGN_CENTER_LEFT] = {.x = EDGE_START,  .y = EDGE_CENTER},
};

static const uint8_t *layout_data; /* graphic 696: signature, range count, ranges, zone records */
static uint16_t layout_size;

/* Words of a zone record. */
static int16_t get_zone_type(const uint8_t *r)
{
    return S16(r, 0);
}
static int16_t get_zone_parent(const uint8_t *r)
{
    return S16(r, 1);
}
static int16_t get_zone_x(const uint8_t *r)
{
    return S16(r, 2);
} /* or the width of a size record */
static int16_t get_zone_y(const uint8_t *r)
{
    return S16(r, 3);
} /* or the height of a size record */

bool layout_init(void)
{
    layout_data = gfx_get_item(GFX_LAYOUT, &layout_size);
    if (!layout_data || layout_size < LAYOUT_HEADER_BYTES || be16(layout_data) != LAYOUT_SIGNATURE ||
        LAYOUT_HEADER_BYTES + RANGE_BYTES * S16(layout_data, 1) > layout_size) {
        layout_data = NULL;
        return false;
    }
    return true;
}

/* The 4-word record (type, parent, x, y) of zone n, or NULL. */
static const uint8_t *find(int16_t n)
{
    if (!layout_data || n == 0)
        return NULL;
    int16_t ranges = S16(layout_data, 1);
    const uint8_t *rec = layout_data + LAYOUT_HEADER_BYTES + RANGE_BYTES * ranges;
    for (int16_t i = 0; i < ranges; i++) {
        int16_t first = S16(layout_data, 2 + 2 * i);
        int16_t last = S16(layout_data, 3 + 2 * i);
        if (first <= n && n <= last)
            return rec + ZONE_RECORD_BYTES * (n - first) + ZONE_RECORD_BYTES <= layout_data + layout_size
                       ? rec + ZONE_RECORD_BYTES * (n - first)
                       : NULL;
        rec += ZONE_RECORD_BYTES * (last - first + 1);
    }
    return NULL;
}

/* The distance of an edge from the start of a size pixels long axis. */
static int16_t get_edge_offset(int8_t edge, int16_t size)
{
    if (edge == EDGE_CENTER)
        return (size + 1) >> 1;
    return edge == EDGE_END ? size - 1 : 0;
}

/* The alignment point of a width x height rectangle, from its top left corner. */
static Offset get_alignment_offset(int16_t alignment, int16_t width, int16_t height)
{
    if (alignment < ALIGN_CENTER || alignment > ALIGN_CENTER_LEFT)
        return (Offset){0, 0};
    AlignmentEdges edges = alignment_edges[alignment];
    return (Offset){get_edge_offset(edges.x, width), get_edge_offset(edges.y, height)};
}

/* Top left corner of a width x height rectangle whose alignment point is at (*x, *y). */
static void align(int16_t alignment, int16_t width, int16_t height, int16_t *x, int16_t *y)
{
    Offset offset = get_alignment_offset(alignment, width, height);
    *x -= offset.x;
    *y -= offset.y;
}

/* The alignment point of a width x height rectangle with its top left corner at (*x, *y). */
static void anchor(int16_t alignment, int16_t width, int16_t height, int16_t *x, int16_t *y)
{
    Offset offset = get_alignment_offset(alignment, width, height);
    *x += offset.x;
    *y += offset.y;
}

/* Intersects the clip box with the rectangle (x, y, w, h), as the zone placement does. */
static void clip_to(Box *c, int16_t x, int16_t y, int16_t w, int16_t h)
{
    if (c->x < x)
        c->x = x;
    if (x + w <= c->w + c->x - 1)
        c->w = x + w - c->x;
    if (c->y < y)
        c->y = y;
    if (y + h <= c->h + c->y - 1)
        c->h = y + h - c->y;
}

/* Moves the point (*x, *y) and the clip box by (dx, dy). */
static void translate(int16_t *x, int16_t *y, Box *clip, int16_t dx, int16_t dy)
{
    *x += dx;
    *y += dy;
    clip->x += dx;
    clip->y += dy;
}

/* One step of the parent walk from a record that is not an inner point: applies the translation or the rectangle
   of the parent; a point parent leaves its translation pending for the next size parent. Returns the parent or
   NULL. */
static const uint8_t *enter_parent(const uint8_t *record, int16_t *x, int16_t *y, Box *clip, bool *pending)
{
    int16_t type = get_zone_type(record);
    const uint8_t *parent = find(get_zone_parent(record));
    if (!parent)
        return NULL;
    int16_t point_x = get_zone_x(parent);
    int16_t point_y = get_zone_y(parent);
    if (get_zone_type(parent) == RECORD_TRANSLATION) {
        translate(x, y, clip, point_x, point_y);
    } else if (get_zone_type(parent) == RECORD_SIZE) { /* the rectangle of the point record */
        if (type < RECORD_SIZE) {
            point_x = get_zone_x(record);
            point_y = get_zone_y(record);
            align(type, get_zone_x(parent), get_zone_y(parent), &point_x, &point_y);
        }
        if (*pending) {
            *pending = false;
            translate(x, y, clip, point_x, point_y);
        }
        clip_to(clip, point_x, point_y, get_zone_x(parent), get_zone_y(parent));
    } else if (get_zone_type(parent) < RECORD_SIZE) {
        *pending = true;
    }
    return parent;
}

/* The parent walk of the zone placement: moves the point (*x, *y) and the clip box by the translations and the
   rectangles of the parents of the zone record. Returns false when nothing is visible. */
static bool place_in_parents(const uint8_t *record, int16_t *x, int16_t *y, Box *clip)
{
    bool pending = false;
    while (record && get_zone_parent(record)) {
        int16_t type = get_zone_type(record);
        if (type < RECORD_INNER_POINT || type > RECORD_INNER_POINT_LAST) {
            record = enter_parent(record, x, y, clip, &pending);
            continue;
        }
        /* a point inside the rectangle of another point */
        const uint8_t *parent = find(get_zone_parent(record));
        if (!parent)
            break;
        const uint8_t *grandparent = find(get_zone_parent(parent));
        if (!grandparent)
            break;
        int16_t point_x = get_zone_x(parent);
        int16_t point_y = get_zone_y(parent);
        int16_t rect_width = get_zone_x(grandparent);
        int16_t rect_height = get_zone_y(grandparent);
        if (get_zone_type(parent) >= RECORD_SIZE)
            return false;
        align(get_zone_type(parent), rect_width, rect_height, &point_x, &point_y);
        clip->x += point_x;
        clip->y += point_y;
        clip_to(clip, point_x, point_y, rect_width, rect_height);
        anchor(type - RECORD_INNER_POINT, rect_width, rect_height, &point_x, &point_y);
        *x += point_x + get_zone_x(record);
        *y += point_y + get_zone_y(record);
        record = grandparent;
    }
    return true;
}

/* One axis of an item at start, size pixels long, clipped to the clip range from clip_start. */
static Span clip_span(int16_t start, int16_t size, int16_t clip_start, int16_t clip_size)
{
    int16_t skip = clip_start - start;
    if (skip < 1)
        return (Span){0, start, size < skip + clip_size ? size : skip + clip_size};
    return (Span){skip, clip_start, size - skip < clip_size ? size - skip : clip_size};
}

bool layout_get_zone(int16_t zone, const ZoneItem *sizes, ZoneClip *placed)
{
    if (zone == -1)
        return false;
    int shifted = zone & ZONE_SHIFTED;
    const uint8_t *record = find(zone & (ZONE_SHIFTED - 1));
    if (!record)
        return false;
    Box clip = {0, 0, CLIP_NONE, CLIP_NONE};
    int16_t type = get_zone_type(record);
    int16_t x = 0;
    int16_t y = 0;
    if (type < RECORD_SIZE) {
        x = get_zone_x(record);
        y = get_zone_y(record);
    } else {
        if (type == RECORD_SIZE)
            return false;
        type -= RECORD_INNER_POINT;
    }
    if (type < ALIGN_CENTER || type > ALIGN_CENTER_LEFT)
        return false;
    int16_t width = sizes->w;
    int16_t height = sizes->h;
    if (shifted) {
        x += width;
        y += height;
        width = 0;
        height = 0;
    }
    if (!place_in_parents(record, &x, &y, &clip))
        return false;
    int16_t item_width = width ? width : sizes->bitmap_w;
    int16_t item_height = height ? height : sizes->bitmap_h;
    align(type, item_width, item_height, &x, &y);
    Span across = clip_span(x, item_width, clip.x, clip.w);
    Span down = clip_span(y, item_height, clip.y, clip.h);
    *placed = (ZoneClip){
        {across.start, down.start, across.size, down.size},
        across.source, down.source
    };
    return across.size > 0 && down.size > 0;
}

bool layout_get_zone_box(int16_t zone, int16_t wp, int16_t hp, Box *box)
{
    const uint8_t *r = find(zone);
    if (!r || !get_zone_parent(r))
        return false;
    const uint8_t *p = find(get_zone_parent(r));
    if (!p || get_zone_type(p) != RECORD_SIZE)
        return false;
    int16_t w = wp == ZONE_SCALE_FULL ? get_zone_x(p) : (int32_t)get_zone_x(p) * wp / ZONE_SCALE_FULL;
    int16_t h = hp == ZONE_SCALE_FULL ? get_zone_y(p) : (int32_t)get_zone_y(p) * hp / ZONE_SCALE_FULL;
    if (w <= 0 || h <= 0)
        return false;
    ZoneClip placed;
    if (!layout_get_zone(zone, &(ZoneItem){0, 0, w, h}, &placed))
        return false;
    *box = placed.box;
    return true;
}
