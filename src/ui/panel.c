/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "panel.h"
#include "adventure.h"
#include "graphics.h"
#include "ids.h"
#include "spells.h"
#include "tables.h"
#include "champion.h"
#include "dungeon.h"
#include "game.h"
#include "inventory.h"
#include "magic.h"
#include "map.h"
#include "message.h"
#include "party.h"
#include "record.h"
#include "advanced.h"
#include "command.h"
#include "draw.h"
#include "layout.h"
#include "menus.h"
#include "status.h"
#include "text.h"
#include "ui.h"
#include "video.h"
#include "view.h"
#include <stdio.h>
#include <string.h>

/* Inventory panel layout and text. */
#define FOOD_WATER_RANGE          3072       /* -1024 to 2048 */
#define VALUE_PAIR_SIZE           16         /* "current/maximum" */
#define PANEL_OBJECT_TEXT_Y       87         /* baseline of the first description line */
#define PANEL_LINE_WRAP           18         /* longer lines break at a space */
#define POTION_POWER_SYMBOL_FIRST '_'        /* + power / 40: the power rune before the name */
#define SCROLL_LINE_CHARS         18         /* characters that fit on the parchment */
#define CREATURE_NAME_TEXT        "CREANAME" /* CSB: scroll text replaced by the creature name ahead */
#define MAGIC_MAP_RUNE_FIRST      114        /* font character of the KU rune; ROS, DAIN, NETA follow */
#define MAGIC_MAP_RUNE_COUNT      4
#define METER_LABEL_CHARS         8 /* the bar starts after the longest label */
#define METER_BAR_WIDTH           36
#define METER_BAR_HEIGHT          5
#define METER_VALUE_GAP           4  /* pixels between the bar and the value */
#define METER_BAR_ABOVE_BASELINE  4  /* the bar top is level with the top of the letters */
#define NAME_TITLE_CHARS          27 /* the name entry clears the name and title line for this many characters */

/* Object attribute bits of the description; the names are strings TEXT_CONSUMABLE + bit. */
#define ATTRIBUTE_CONSUMABLE 1
#define ATTRIBUTE_POISONED   2
#define ATTRIBUTE_BROKEN     4
#define ATTRIBUTE_CURSED     8
#define ATTRIBUTE_COUNT      4

/* A stat meter of the object panel: the bar fills value / maximum; the value shows when show_value is set. */
typedef struct {
    const char *label;
    uint16_t value, maximum;
    uint8_t color;
    bool show_value;
} StatMeter;

int16_t g_panel_content;
static int16_t
    scroll_redraw; /* CSB: the panel scroll shows a creature name or the magic map, so it draws again each tick */
static bool scroll_redraw_eye; /* the scroll is the leader hand object while the eye is pressed */

/* Prints "current/maximum" in the inventory. */
static void show_value_pair(int16_t zone, int16_t value, int16_t maximum)
{
    char a[NUMBER_TEXT_SIZE], b[NUMBER_TEXT_SIZE], s[VALUE_PAIR_SIZE];
    snprintf(s, sizeof s, "%s/%s", ui_format_number(a, sizeof a, value, true, VALUE_WIDTH),
             ui_format_number(b, sizeof b, maximum, true, VALUE_WIDTH));
    ui_print_zone(ui_get_viewport(), zone, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, s);
}

void panel_draw_statistics(int16_t champion_index)
{
    const Champion *champion = &g_champions[champion_index];
    Bitmap *viewport = ui_get_viewport();
    Box icon_box;
    show_value_pair(ZONE_HEALTH_VALUE, champion->current_health, champion->maximum_health);
    show_value_pair(ZONE_HEALTH_VALUE + 1, champion->current_stamina / STAMINA_DISPLAY_UNIT,
                    champion->maximum_stamina / STAMINA_DISPLAY_UNIT); /* stamina shows in tenths */
    show_value_pair(ZONE_HEALTH_VALUE + 2, champion->current_mana, champion->maximum_mana);
    int16_t mouth = champion->food < 0 || champion->water < 0 || champion->poison_event_count ? GFX_SLOT_BOX_WOUNDED
                                                                                              : GFX_SLOT_BOX_NORMAL;
    int16_t eye = GFX_SLOT_BOX_NORMAL;
    if (ui_get_icon_zone_box(ZONE_MOUTH, true, &icon_box))
        ui_blit_graphic_box(viewport, mouth, &icon_box, COLOR_DARKEST_GRAY);
    for (int s = STAT_STRENGTH; s <= STAT_ANTIFIRE; s++)
        if (champion->statistics[s][STAT_CURRENT] < champion->statistics[s][STAT_MAXIMUM]) {
            eye = GFX_SLOT_BOX_WOUNDED;
            break;
        }
    if (ui_get_icon_zone_box(ZONE_EYE, true, &icon_box))
        ui_blit_graphic_box(viewport, eye, &icon_box, COLOR_DARKEST_GRAY);
}

void panel_draw_load(int16_t champion_index)
{
    const Champion *c = &g_champions[champion_index];
    uint16_t max = champion_get_maximum_load(champion_index);
    LoadLevel level = champion_get_load_level(champion_index);
    uint8_t color = level == LOAD_OVERLOADED ? COLOR_RED : level == LOAD_HEAVY ? COLOR_YELLOW : COLOR_LIGHT_GRAY;
    char text[PANEL_LINE_SIZE], a[NUMBER_TEXT_SIZE], b[NUMBER_TEXT_SIZE],
        d[NUMBER_TEXT_SIZE]; /* the load is in tenths of a kilogram */
    ui_print_zone(ui_get_viewport(), ZONE_LOAD_LABEL, color, COLOR_DARKEST_GRAY, gfx_get_string(TEXT_LOAD));
    snprintf(text, sizeof text, "%s%s%s/%s%s",
             ui_format_number(a, sizeof a, c->load / WEIGHT_TENTHS, true, VALUE_WIDTH),
             gfx_get_string(TEXT_DECIMAL_POINT), ui_format_number(d, sizeof d, c->load % WEIGHT_TENTHS, false, 1),
             ui_format_number(b, sizeof b, (uint16_t)(max + WEIGHT_TENTHS / 2) / WEIGHT_TENTHS, true, VALUE_WIDTH),
             gfx_get_string(TEXT_KG)); /* 16-bit sum as in the original */
    ui_print_zone(ui_get_viewport(), ZONE_LOAD_VALUE, color, COLOR_DARKEST_GRAY, text);
}

/* Draws a food or water bar with a black shadow: length by value (-1024 to 2048), yellow below
   0, red below -512. */
static void show_food_water_bar(int16_t value, int16_t zone, uint8_t color)
{
    Box b;
    if (value < FOOD_WATER_STARVING)
        color = COLOR_RED;
    else if (value < 0)
        color = COLOR_YELLOW;
    if (!layout_get_zone_box(zone, (int32_t)(value - FOOD_WATER_MINIMUM) * ZONE_SCALE_FULL / FOOD_WATER_RANGE,
                             ZONE_SCALE_FULL, &b))
        return;
    Box shadow = b;
    shadow.x += tables_get_bar_shadow();
    shadow.y += tables_get_bar_shadow();
    draw_fill(ui_get_viewport(), &shadow, COLOR_BLACK);
    draw_fill(ui_get_viewport(), &b, color);
}

/* Draws the food and water panel of the inventory, with "POISONED" when poisoned. */
static void show_food_water(void)
{
    scroll_redraw = 0;
    const Champion *c = &g_champions[g_session.inventory_champion_index];
    Bitmap *viewport = ui_get_viewport();
    inventory_close_chest();
    ui_blit_graphic(viewport, GFX_PANEL_EMPTY, ZONE_PANEL, COLOR_RED);
    ui_blit_graphic(viewport, GFX_PANEL_FOOD_LABEL, ZONE_PANEL_FOOD_LABEL, COLOR_DARKEST_GRAY);
    ui_blit_graphic(viewport, GFX_PANEL_WATER_LABEL, ZONE_PANEL_WATER_LABEL, COLOR_DARKEST_GRAY);
    if (c->poison_event_count)
        ui_blit_graphic(viewport, GFX_PANEL_POISONED_LABEL, ZONE_PANEL_POISONED_LABEL, COLOR_DARKEST_GRAY);
    show_food_water_bar(c->food, ZONE_PANEL_FOOD_BAR, COLOR_LIGHT_BROWN);
    show_food_water_bar(c->water, ZONE_PANEL_WATER_BAR, COLOR_BLUE);
}

/* The position of zone (a 1 x 1 box). */
static void get_zone_point(int16_t zone, int16_t *x, int16_t *y)
{
    ZoneClip placed = {0};
    layout_get_zone(zone, &(ZoneItem){0, 0, 1, 1}, &placed);
    *x = placed.box.x;
    *y = placed.box.y;
}

const char *panel_get_rank_name(int16_t level)
{
    if (level <= 1)
        return NULL;
    if (level > SKILL_LEVEL_MAXIMUM)
        level = SKILL_LEVEL_MAXIMUM;
    return gfx_get_string(tables_get_skill_level_text(level));
}

void panel_draw_skills_statistics(void)
{
    scroll_redraw = 0;
    int16_t champion_index = g_session.inventory_champion_index, x, y, vx;
    const Champion *champion = &g_champions[champion_index];
    Bitmap *viewport = ui_get_viewport();
    char line[PANEL_LINE_SIZE], a[NUMBER_TEXT_SIZE], b[NUMBER_TEXT_SIZE];
    inventory_close_chest();
    ui_blit_graphic(viewport, GFX_PANEL_EMPTY, ZONE_PANEL, COLOR_RED);
    get_zone_point(ZONE_PANEL_SKILLS, &x, &y);
    for (uint16_t k = 0; k < SKILL_BASE_COUNT; k++) {
        int16_t level = champion_get_skill_level(champion_index, k, false, true);
        if (level == 1)
            continue;
        snprintf(line, sizeof line, "%s %s", panel_get_rank_name(level), gfx_get_string(tables_get_base_skill_text(k)));
        text_draw(viewport, (Point){x, y},
                  g_champions[champion_index].runtime.skill_level_up[k] ? COLOR_GREEN : COLOR_LIGHT_GRAY,
                  COLOR_DARKEST_GRAY, line);
        y += MESSAGE_ROW_HEIGHT;
    }
    get_zone_point(ZONE_PANEL_STATISTICS, &vx, &y);
    for (int k = STAT_STRENGTH; k <= STAT_ANTIFIRE; k++) {
        uint8_t cur = champion->statistics[k][STAT_CURRENT];
        uint8_t max = champion->statistics[k][STAT_MAXIMUM];
        text_draw(viewport, (Point){x, y}, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY,
                  gfx_get_string(tables_get_statistic_text(k)));
        text_draw(viewport, (Point){vx, y},
                  cur < max   ? COLOR_RED
                  : cur > max ? COLOR_GREEN
                              : COLOR_LIGHT_GRAY,
                  COLOR_DARKEST_GRAY, ui_format_number(a, sizeof a, cur, true, VALUE_WIDTH));
        snprintf(line, sizeof line, "/%s", ui_format_number(b, sizeof b, max, true, VALUE_WIDTH));
        text_draw(viewport, (Point){vx + FONT_CHAR_WIDTH * VALUE_WIDTH, y}, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, line);
        y += MESSAGE_ROW_HEIGHT;
    }
}

void panel_open(int16_t champion_index)
{
    Bitmap screen = video_get_screen();
    Bitmap *viewport = ui_get_viewport();
    const Bitmap *bg = gfx_get_bitmap(GFX_INVENTORY);
    if (g_session.inventory_champion_index < 0)
        ui_fill_zone_pattern(&screen, ZONE_MOVEMENT_ARROWS, COLOR_BLACK);
    inventory_set_open_champion(champion_index);
    if (bg)
        draw_blit(&(BlitSource){bg, 0, 0, COLOR_NONE, 0}, viewport, &(Box){0, 0, viewport->w, viewport->h});
    if (g_session.candidate_champion_index >= 0) { /* a candidate cannot save, sleep, or close */
        ui_fill_zone(viewport, ZONE_INVENTORY_SAVE, COLOR_DARKEST_GRAY);
        ui_fill_zone(viewport, ZONE_INVENTORY_SLEEP, COLOR_DARKEST_GRAY);
        ui_fill_zone(viewport, ZONE_INVENTORY_CLOSE, COLOR_DARKEST_GRAY);
    }
    ui_print_zone(viewport, ZONE_HEALTH_LABEL, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, gfx_get_string(TEXT_HEALTH));
    ui_print_zone(viewport, ZONE_HEALTH_LABEL + 1, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, gfx_get_string(TEXT_STAMINA));
    ui_print_zone(viewport, ZONE_HEALTH_LABEL + 2, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, gfx_get_string(TEXT_MANA));
    for (uint16_t s = 0; s < SLOT_COUNT; s++)
        status_draw_slot(champion_index, s);
    g_champions[champion_index].attributes |= CHAMPION_ATTR_INVENTORY_ALL;
    status_draw_champion(champion_index);
}

void panel_close(int16_t champion_index)
{
    inventory_set_open_champion(-1);
    inventory_close_chest();
    if (g_champions[champion_index].current_health && g_session.candidate_champion_index < 0) {
        g_champions[champion_index].attributes |= CHAMPION_ATTR_STATUS_BOX;
        status_draw_champion(champion_index);
    }
    if (!g_session.party_sleeping)
        menus_draw_movement_arrows();
}

/* Appends s to dst, cut to size. */
static void append(char *dst, size_t size, const char *s)
{
    size_t n = strlen(dst);
    snprintf(dst + n, size - n, "%s", s);
}

/* The attribute list "(POISONED, BROKEN AND CURSED)" of the bits in both masks, or "" for none. */
static void format_attributes_text(uint16_t potential, uint16_t actual, char *dst, size_t size)
{
    uint16_t bits = potential & actual;
    int16_t left = 0;
    for (int16_t i = 0; i < ATTRIBUTE_COUNT; i++)
        left += bits >> i & 1;
    dst[0] = 0;
    if (!left)
        return;
    append(dst, size, tables_get_text(TABLES_TEXT_ATTRIBUTES_PREFIX));
    for (int16_t i = 0; i < ATTRIBUTE_COUNT; i++) {
        if (!(bits >> i & 1))
            continue;
        append(dst, size, gfx_get_string(TEXT_CONSUMABLE + i));
        left--;
        if (left > 1)
            append(dst, size, tables_get_text(TABLES_TEXT_LIST_SEPARATOR));
        else if (left == 1)
            append(dst, size, gfx_get_string(TEXT_AND));
    }
    append(dst, size, tables_get_text(TABLES_TEXT_ATTRIBUTES_SUFFIX));
}

/* Writes the object name: bones with the champion name, a potion with its power rune for a priest above level 1. */
static void format_object_name(uint16_t thing, int16_t icon, char *name)
{
    if (icon == ICON_BONES)
        snprintf(name, PANEL_LINE_SIZE, "%.8s%s%s", g_champions[rec_junk_charges(thing)].name,
                 tables_get_text(TABLES_TEXT_BONES_SEPARATOR), gfx_get_object_name(icon));
    else if (THING_TYPE(thing) == THING_POTION && icon != ICON_WATER_FLASK && g_session.inventory_champion_index >= 0 &&
             champion_get_skill_level(g_session.inventory_champion_index, SKILL_PRIEST, false, false) > 1)
        snprintf(name, PANEL_LINE_SIZE, "%c %s",
                 POTION_POWER_SYMBOL_FIRST + rec_potion_power(thing) / POTION_POWER_PER_LEVEL,
                 gfx_get_object_name(icon));
    else
        snprintf(name, PANEL_LINE_SIZE, "%s", gfx_get_object_name(icon));
}

/* Returns the attribute bits of a weapon or an armour: poisoned (weapons only), broken, cursed. */
static uint16_t get_wear_attributes(uint16_t thing)
{
    bool weapon = THING_TYPE(thing) == THING_WEAPON;
    uint16_t bits = 0;
    if (weapon && rec_weapon_is_poisoned(thing))
        bits |= ATTRIBUTE_POISONED;
    if (weapon ? rec_weapon_is_broken(thing) : rec_armour_is_broken(thing))
        bits |= ATTRIBUTE_BROKEN;
    if (rec_object_is_cursed(thing))
        bits |= ATTRIBUTE_CURSED;
    return bits;
}

/* Writes the condition lines of an object (burnt out, compass direction, waterskin level, attributes);
   returns the line count. */
static int16_t format_object_condition(uint16_t thing, int16_t icon, char lines[][PANEL_LINE_SIZE])
{
    int16_t n = 0;
    uint16_t potential = 0;
    uint16_t actual = 0;
    switch (THING_TYPE(thing)) {
    case THING_WEAPON:
        potential = ATTRIBUTE_POISONED | ATTRIBUTE_BROKEN | ATTRIBUTE_CURSED;
        actual = get_wear_attributes(thing);
        if (icon >= ICON_TORCH_UNLIT && icon <= ICON_TORCH_LAST && !rec_weapon_charges(thing))
            snprintf(lines[n++], PANEL_LINE_SIZE, "%s", gfx_get_string(TEXT_BURNT_OUT));
        break;
    case THING_ARMOUR:
        potential = ATTRIBUTE_BROKEN | ATTRIBUTE_CURSED;
        actual = get_wear_attributes(thing);
        break;
    case THING_POTION:
        potential = ATTRIBUTE_CONSUMABLE;
        actual = tables_get_object_info(inventory_get_object_info_index(thing))->allowed_slots;
        break;
    case THING_JUNK:
        if (icon <= ICON_COMPASS_NORTH + DIRECTION_WEST)
            snprintf(lines[n++], PANEL_LINE_SIZE, "%s%s", gfx_get_string(TEXT_PARTY_FACING),
                     gfx_get_string(tables_get_direction_text(icon)));
        else if (icon == ICON_WATERSKIN_EMPTY || icon == ICON_WATERSKIN_FULL)
            snprintf(lines[n++], PANEL_LINE_SIZE, "%s", gfx_get_string(TEXT_WATERSKIN_EMPTY + rec_junk_charges(thing)));
        else {
            potential = ATTRIBUTE_CONSUMABLE;
            actual = tables_get_object_info(inventory_get_object_info_index(thing))->allowed_slots;
        }
        break;
    }
    format_attributes_text(potential, actual, lines[n], PANEL_LINE_SIZE);
    if (lines[n][0])
        n++;
    return n;
}

int16_t panel_format_object_text(uint16_t thing, char *name, char lines[][PANEL_LINE_SIZE])
{
    int16_t icon = object_get_icon_index(thing);
    uint16_t weight = inventory_get_object_weight(thing);
    format_object_name(thing, icon, name);
    int16_t n = format_object_condition(thing, icon, lines);
    char a[NUMBER_TEXT_SIZE], b[NUMBER_TEXT_SIZE];
    snprintf(lines[n++], PANEL_LINE_SIZE, "%s%s%s%s%s", gfx_get_string(TEXT_WEIGHS),
             ui_format_number(a, sizeof a, weight / WEIGHT_TENTHS, false, 0), gfx_get_string(TEXT_DECIMAL_POINT),
             ui_format_number(b, sizeof b, weight % WEIGHT_TENTHS, false, 0),
             gfx_get_string(TEXT_KG_PERIOD)); /* the weight is in tenths of a kilogram */
    return n;
}

/* Prints a description line at (x, *y) and moves *y down; a line longer than 18 characters
   breaks at the last space within the first 18. */
static void print_panel_line(int16_t x, int16_t *y, const char *text)
{
    char buf[PANEL_LINE_SIZE];
    snprintf(buf, sizeof buf, "%.*s", (int)sizeof buf - 1, text);
    for (char *s = buf; *s;) {
        char *rest = s + strlen(s);
        if (strlen(s) > PANEL_LINE_WRAP) {
            /* NOLINTBEGIN(clang-analyzer-security.ArrayBound): strlen(s) > PANEL_LINE_WRAP, so space stays inside the text */
            char *space = s + PANEL_LINE_WRAP - 1;
            while (space > s && *space != ' ')
                space--;
            *space = 0;
            /* NOLINTEND(clang-analyzer-security.ArrayBound) */
            rest = space + 1;
        }
        text_draw(ui_get_viewport(), (Point){x, *y}, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, s);
        *y += MESSAGE_ROW_HEIGHT;
        s = rest;
    }
}

/* The rune of a word on a scroll ("FUL", "IR." ...), or -1. *core_length gets the length without the punctuation. */
static int get_rune_of_word(const char *word, size_t length, size_t *core_length)
{
    while (length && (word[length - 1] == '.' || word[length - 1] == ','))
        length--;
    *core_length = length;
    for (int k = 0; k < UI_RUNE_COUNT; k++)
        if (strlen(g_rune_names[k]) == length && !strncmp(word, g_rune_names[k], length))
            return k;
    return -1;
}

/* Copies text to out with the rune symbol after each rune name, after gap. */
static void add_rune_symbols(const char *text, const char *gap, char *out, size_t size)
{
    size_t n = 0;
    out[0] = 0;
    for (const char *word = text; *word;) {
        size_t length = strcspn(word, " "), core;
        int rune = get_rune_of_word(word, length, &core);
        if (rune < 0)
            n += (size_t)snprintf(out + n, size - n, "%.*s", (int)length, word);
        else
            n += (size_t)snprintf(out + n, size - n, "%.*s%s%c%s", (int)core, word, gap, SPELL_SYMBOL_FIRST + rune,
                                  word + core);
        if (n >= size)
            return;
        word += length;
        while (*word == ' ' && n + 1 < size) {
            out[n++] = *word++;
            out[n] = 0;
        }
    }
}

/* Prints one scroll line centered on x in the scroll font: letters and '{' to '~' have their own codes.
   Without the advanced features it converts text in place; with them it converts a copy that has the rune
   symbol after each rune name (with no gap when the line is too long) and draws the symbols in red. */
static void show_scroll_line(int16_t x, int16_t y, char *text)
{
    char runes[SCROLL_TEXT_SIZE];
    int16_t width, height;
    if (g_advanced_features) {
        add_rune_symbols(text, " ", runes, sizeof runes);
        if (strlen(runes) > SCROLL_LINE_CHARS)
            add_rune_symbols(text, "", runes, sizeof runes);
        text = runes;
    }
    for (char *c = text; *c; c++) {
        if (*c >= 'A' && *c <= 'Z')
            *c = (char)(*c - 'A' + 1);
        else if (*c >= '{')
            *c = (char)(*c - SPELL_SYMBOL_FIRST);
    }
    if (!text_get_size(text, &width, &height))
        return;
    int16_t left = x - (width >> 1);
    text_draw(ui_get_viewport(), (Point){left, y}, COLOR_BLACK, COLOR_WHITE, text);
    for (int i = 0; g_advanced_features && text[i]; i++) {
        char glyph[CHAR_TEXT_SIZE] = {text[i], 0};
        if ((uint8_t)text[i] >= SPELL_SYMBOL_FIRST && (uint8_t)text[i] < SPELL_SYMBOL_FIRST + UI_RUNE_COUNT)
            text_draw(ui_get_viewport(), (Point){left + i * FONT_CHAR_WIDTH, y}, COLOR_RED, COLOR_WHITE, glyph);
    }
}

/* CSB: each CREANAME in the text becomes the name of the creatures ahead of the party, or NO CREATURE. */
static void insert_creature_name(char *text, size_t size)
{
    const char *name = NULL;
    size_t length = strlen(CREATURE_NAME_TEXT);
    for (char *match = strstr(text, CREATURE_NAME_TEXT); match; match = strstr(match, CREATURE_NAME_TEXT)) {
        if (!name) {
            int16_t x = g_party_map_x;
            int16_t y = g_party_map_y;
            map_step(g_party_direction, 1, 0, &x, &y);
            uint16_t group = map_find_thing((Location){x, y}, THING_GROUP);
            name = gfx_get_string(group == THING_ENDOFLIST ? TEXT_NO_CREATURE
                                                           : TEXT_CREATURE_NAME_FIRST + rec_group_creature_type(group));
            scroll_redraw = 1;
        }
        size_t rest = strlen(match + length);
        size_t n = strlen(name);
        if ((size_t)(match - text) + n + rest >= size)
            n = size - 1 - (size_t)(match - text) - rest;
        memmove(match + n, match + length, rest + 1);
        memcpy(match, name, n);
        match += n;
    }
}

/* CSB: the magic map panel when the first scroll line is MAGICMAP: the runes of the active map spells lit,
   and the map grid. Returns false for another scroll. */
static bool show_magic_map(const char *text)
{
    char line[SCROLL_TEXT_SIZE];
    snprintf(line, sizeof line, "%.*s", (int)strcspn(text, "\n"), text);
    if (!magic_map_is_text(line))
        return false;
    const uint8_t *spells = g_champions[g_session.inventory_champion_index].magic_map;
    static const int8_t rune_spell[MAGIC_MAP_RUNE_COUNT] = {MAGIC_MAP_KU, MAGIC_MAP_ROS, MAGIC_MAP_DAIN,
                                                            MAGIC_MAP_NETA};
    Bitmap *viewport = ui_get_viewport();
    int16_t x, y;
    scroll_redraw = 1;
    ui_blit_graphic(viewport, GFX_PANEL_MAGIC_MAP, ZONE_PANEL, COLOR_RED);
    for (int16_t i = 0; i < MAGIC_MAP_RUNE_COUNT; i++) {
        char rune[CHAR_TEXT_SIZE] = {(char)(MAGIC_MAP_RUNE_FIRST + i), 0};
        ui_print_zone(viewport, ZONE_MAGIC_MAP_RUNE_FIRST + i, spells[rune_spell[i]] ? COLOR_RED : COLOR_BLACK,
                      COLOR_WHITE, rune);
    }
    get_zone_point(ZONE_MAGIC_MAP, &x, &y);
    view_draw_magic_map(viewport, spells, x, y);
    return true;
}

/* Draws the open scroll with its text, vertically centered. */
static void show_scroll(uint16_t scroll)
{
    char text[SCROLL_TEXT_SIZE];
    int16_t x, y, count = 1;
    dungeon_decode_text(text, sizeof text, THING_MAKE(THING_TEXT, rec_scroll_text_index(scroll)),
                        TEXT_MODE_SCROLL | TEXT_MODE_ANY_VISIBILITY);
    if (g_adventure == ADVENTURE_CSB) {
        insert_creature_name(text, sizeof text);
        if (show_magic_map(text))
            return;
    }
    char *rest = strchr(text, '\n');
    if (rest) {
        *rest++ = 0;
        char *end = rest + strlen(rest);
        for (const char *c = rest; *c; c++)
            count += *c == '\n';
        /* the count reads the NUL of the first line when the rest is empty, as the original does */
        if (end[-1] != '\n')
            count++;
        else if (end[-2] == '\n')
            count--;
    } else {
        rest = text + strlen(text);
    }
    ui_blit_graphic(ui_get_viewport(), GFX_PANEL_SCROLL, ZONE_PANEL, COLOR_RED);
    get_zone_point(ZONE_PANEL_SCROLL_CENTER, &x, &y);
    y -= ((MESSAGE_ROW_HEIGHT * count - FONT_BASELINE_GAP - 1) >> 1) - FONT_LINE_HEIGHT;
    show_scroll_line(x, y, text);
    while (*rest) {
        char *nl = strchr(rest, '\n');
        y += MESSAGE_ROW_HEIGHT;
        if (nl)
            *nl = 0;
        show_scroll_line(x, y, rest);
        rest = nl ? nl + 1 : rest + strlen(rest);
    }
}

/* The largest strength of a weapon type, at least 1. */
static uint16_t get_largest_attack(void)
{
    uint16_t most = 1;
    for (int i = 0; i < WEAPON_TYPE_COUNT; i++)
        most = tables_get_weapon_info(i)->strength > most ? tables_get_weapon_info(i)->strength : most;
    return most;
}

/* The largest defense of an armour type, at least 1. */
static uint16_t get_largest_defense(void)
{
    uint16_t most = 1;
    for (int i = 0; i < ARMOUR_TYPE_COUNT; i++)
        most = tables_get_armour_info(i)->defense > most ? tables_get_armour_info(i)->defense : most;
    return most;
}

/* The largest weight of a weapon, armour or junk type, at least 1. */
static uint16_t get_largest_weight(void)
{
    uint16_t most = 1;
    for (int i = 0; i < WEAPON_TYPE_COUNT; i++)
        most = tables_get_weapon_info(i)->weight > most ? tables_get_weapon_info(i)->weight : most;
    for (int i = 0; i < ARMOUR_TYPE_COUNT; i++)
        most = tables_get_armour_info(i)->weight > most ? tables_get_armour_info(i)->weight : most;
    for (int i = 0; i < JUNK_TYPE_COUNT; i++)
        most = tables_get_junk_weight(i) > most ? tables_get_junk_weight(i) : most;
    return most;
}

/* One stat meter at baseline y: the label, a bar with a black shadow, and the value when show_value is set. */
static void show_stat_meter(int16_t x, int16_t y, const StatMeter *meter)
{
    uint16_t value = meter->value;
    uint16_t maximum = meter->maximum;
    Bitmap *viewport = ui_get_viewport();
    char text[NUMBER_TEXT_SIZE];
    int16_t bar_x = x + METER_LABEL_CHARS * FONT_CHAR_WIDTH;
    int16_t top = y - METER_BAR_ABOVE_BASELINE;
    int16_t filled = value >= maximum ? METER_BAR_WIDTH : value * METER_BAR_WIDTH / maximum;
    if (value && !filled)
        filled = 1; /* a small value still shows */
    text_draw(viewport, (Point){x, y}, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, meter->label);
    Box shadow = {bar_x + 1, top + 1, filled, METER_BAR_HEIGHT};
    Box bar = {bar_x, top, filled, METER_BAR_HEIGHT};
    if (filled) {
        draw_fill(viewport, &shadow, COLOR_BLACK);
        draw_fill(viewport, &bar, meter->color);
    }
    if (!meter->show_value)
        return;
    snprintf(text, sizeof text, "%3u", value);
    text_draw(viewport, (Point){bar_x + METER_BAR_WIDTH + METER_VALUE_GAP, y}, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY,
              text);
}

bool panel_get_object_meter(uint16_t thing, const char **label, uint16_t *value)
{
    if (THING_TYPE(thing) == THING_WEAPON) {
        *label = "ATTACK";
        *value = tables_get_weapon_info(rec_weapon_type(thing))->strength;
        return true;
    }
    if (THING_TYPE(thing) == THING_ARMOUR) {
        *label = "DEFENSE";
        *value = tables_get_armour_info(rec_armour_type(thing))->defense;
        return true;
    }
    return false;
}

/* Advanced feature: attack (weapons), defense (armour), and weight meters below the description. */
static void show_stat_meters(uint16_t thing, int16_t x, int16_t y)
{
    const char *label;
    uint16_t value;
    if (panel_get_object_meter(thing, &label, &value)) {
        bool attack = THING_TYPE(thing) == THING_WEAPON;
        show_stat_meter(x, y,
                        &(StatMeter){label, value, attack ? get_largest_attack() : get_largest_defense(),
                                     attack ? COLOR_GOLD : COLOR_BLUE, true});
        y += MESSAGE_ROW_HEIGHT;
    }
    show_stat_meter(
        x, y,
        &(StatMeter){"WEIGHT", inventory_get_object_weight(thing), get_largest_weight(), COLOR_LIGHT_BROWN, false});
}

/* Opens a chest in the panel and draws its slots. While the eye is pressed, the action hand keeps
   its icon. */
static void open_and_draw_chest(uint16_t chest, bool pressing_eye)
{
    if (g_open_chest == chest)
        return;
    inventory_close_chest();
    inventory_open_chest(chest);
    if (!pressing_eye)
        ui_draw_slot_icon(UI_SLOT_BOX_ACTION_HAND, ICON_CHEST_OPEN);
    ui_blit_graphic(ui_get_viewport(), GFX_PANEL_CHEST, ZONE_PANEL, COLOR_RED);
    for (int16_t i = 0; i < SLOT_CHEST_COUNT; i++) {
        uint16_t thing = g_open_chest_slots[i];
        ui_draw_slot_icon(UI_SLOT_BOX_CHEST_FIRST + i, thing == THING_NONE ? -1 : object_get_icon_index(thing));
    }
}

/* Draws an object in the panel: the open scroll, the open chest, or the name, icon, and description of any other
   object; then the arrow, or the eye while it is pressed. */
static void show_object(uint16_t thing, bool pressing_eye)
{
    Bitmap *viewport = ui_get_viewport();
    scroll_redraw = 0;
    scroll_redraw_eye = pressing_eye;
    inventory_close_chest();
    if (THING_TYPE(thing) == THING_SCROLL) {
        show_scroll(thing);
    } else if (THING_TYPE(thing) == THING_CONTAINER) {
        open_and_draw_chest(thing, pressing_eye);
    } else {
        char name[PANEL_LINE_SIZE], lines[PANEL_LINE_COUNT][PANEL_LINE_SIZE];
        int16_t count = panel_format_object_text(thing, name, lines), x, y;
        ui_blit_graphic(viewport, GFX_PANEL_EMPTY, ZONE_PANEL, COLOR_RED);
        ui_blit_graphic(viewport, GFX_PANEL_OBJECT_CIRCLE, ZONE_PANEL_OBJECT_CIRCLE, COLOR_DARKEST_GRAY);
        ui_print_zone(viewport, ZONE_PANEL_OBJECT_NAME, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, name);
        ui_draw_icon_to_viewport(object_get_icon_index(thing), ZONE_PANEL_OBJECT_ICON);
        get_zone_point(ZONE_PANEL_OBJECT_TEXT, &x, &y);
        y = PANEL_OBJECT_TEXT_Y;
        for (int16_t i = 0; i < count; i++)
            print_panel_line(x, &y, lines[i]);
        if (g_advanced_features)
            show_stat_meters(thing, x, y);
    }
    ui_blit_graphic(viewport, pressing_eye ? GFX_PANEL_EYE : GFX_PANEL_ARROW, ZONE_PANEL_ARROW_OR_EYE, COLOR_RED);
}

void panel_draw(void)
{
    scroll_redraw = 0;
    inventory_close_chest();
    if (g_session.candidate_champion_index >= 0) {
        g_panel_content = PANEL_CONTENT_RESURRECT;
        ui_blit_graphic(ui_get_viewport(), GFX_PANEL_RESURRECT_REINCARNATE, ZONE_PANEL, COLOR_DARK_GREEN);
        return;
    }
    uint16_t thing = g_champions[g_session.inventory_champion_index].slots[SLOT_HAND_ACTION];
    g_panel_content = thing == THING_NONE                    ? PANEL_CONTENT_FOOD_WATER
                      : THING_TYPE(thing) == THING_SCROLL    ? PANEL_CONTENT_SCROLL
                      : THING_TYPE(thing) == THING_CONTAINER ? PANEL_CONTENT_CHEST
                                                             : PANEL_CONTENT_FOOD_WATER;
    if (g_panel_content == PANEL_CONTENT_FOOD_WATER)
        show_food_water();
    else
        show_object(thing, false);
}

/* Prints the text of a name entry field over its underscores, and the cursor at character position cursor (-1:
   none). */
static void print_name_entry_field(int16_t zone, const char *text, int16_t cursor)
{
    Bitmap *viewport = ui_get_viewport();
    int16_t x, y;
    get_zone_point(zone, &x, &y);
    text_draw(viewport, (Point){x, y}, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY, text);
    if (cursor >= 0)
        text_draw(viewport, (Point){x + cursor * FONT_CHAR_WIDTH, y}, COLOR_GOLD, COLOR_DARKEST_GRAY,
                  tables_get_text(TABLES_TEXT_RENAME_CURSOR));
}

void panel_draw_name_entry(void)
{
    const Champion *c = &g_champions[g_session.inventory_champion_index];
    Bitmap *viewport = ui_get_viewport();
    RenameInput input = champion_get_rename_input();
    ZoneClip placed;
    g_panel_content = PANEL_CONTENT_NAME_ENTRY;
    if (layout_get_zone(ZONE_NAME_TITLE,
                        &(ZoneItem){0, 0, NAME_TITLE_CHARS * FONT_CHAR_WIDTH - FONT_CHAR_GAP, FONT_LINE_HEIGHT},
                        &placed))
        draw_fill(viewport, &placed.box, COLOR_DARKEST_GRAY);
    ui_blit_graphic(viewport, GFX_PANEL_NAME_ENTRY, ZONE_PANEL, COLOR_CYAN);
    ui_print_zone(viewport, ZONE_NAME_ENTRY_NAME, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY,
                  tables_get_text(TABLES_TEXT_NAME_UNDERSCORES));
    ui_print_zone(viewport, ZONE_NAME_ENTRY_TITLE, COLOR_LIGHT_GRAY, COLOR_DARKEST_GRAY,
                  tables_get_text(TABLES_TEXT_TITLE_UNDERSCORES));
    int16_t cursor = input.cursor_visible ? input.position : -1;
    print_name_entry_field(ZONE_NAME_ENTRY_NAME, c->name, input.in_title ? -1 : cursor);
    print_name_entry_field(ZONE_NAME_ENTRY_TITLE, c->title, input.in_title ? cursor : -1);
    ui_draw_viewport();
}

void panel_draw_eye(void)
{
    if (!g_leader_empty_handed)
        show_object(g_leader_hand_object, true);
    else
        panel_draw_skills_statistics();
}

void panel_redraw_scroll(void)
{
    if (!scroll_redraw)
        return;
    if (scroll_redraw_eye) {
        panel_draw_eye();
        ui_draw_viewport();
        return;
    }
    g_champions[g_session.inventory_champion_index].attributes |= CHAMPION_ATTR_PANEL;
    status_draw_champion(g_session.inventory_champion_index);
}

void panel_click_in_chest(int16_t x, int16_t y)
{
    if (g_panel_content != PANEL_CONTENT_CHEST || g_leader_index == -1)
        return;
    int16_t command = ui_command_from_mouse(TABLES_MOUSE_CHEST, x, y, UI_BUTTON_LEFT);
    if (!command)
        return;
    uint16_t slot_box = command - COMMAND_CLICK_SLOT_BOX_FIRST;
    inventory_click_on_slot_box(slot_box);
    status_draw_slot(g_session.inventory_champion_index, slot_box - UI_SLOT_BOX_INVENTORY_FIRST);
    ui_draw_viewport();
}
