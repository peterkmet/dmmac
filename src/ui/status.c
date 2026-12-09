/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "status.h"
#include "graphics.h"
#include "ids.h"
#include "tables.h"
#include "champion.h"
#include "game.h"
#include "inventory.h"
#include "map.h"
#include "party.h"
#include "draw.h"
#include "menus.h"
#include "panel.h"
#include "ui.h"
#include "video.h"
#include <stdio.h>
#include <string.h>

/* Bars and party icons of the status boxes. */
#define BAR_VALUE_COUNT   2 /* current and maximum */
#define SHIELD_KINDS      3 /* fire, spell, party */
#define BAR_COUNT         3 /* health, stamina, mana */
#define BAR_ZONE_STEP     4
#define CHAMPION_ICON_MAX 64 /* the icon buffer holds up to 64 x 64 pixels */

/* Redraw flags of the parts that the inventory draws into the viewport. */
#define INVENTORY_VIEWPORT_PARTS                                                                                       \
    (CHAMPION_ATTR_STATISTICS | CHAMPION_ATTR_WOUNDS | CHAMPION_ATTR_LOAD | CHAMPION_ATTR_PANEL |                      \
     CHAMPION_ATTR_ACTION_HAND)

static uint8_t get_champion_color(int16_t champion_index)
{
    return tables_get_champion_color(champion_index);
}

/* Draws the health, stamina, and mana bars of the status box: the empty top part dark gray, the
   rest in the champion color. */
static void show_bar_graphs(int16_t champion_index)
{
    const Champion *champion = &g_champions[champion_index];
    const int16_t bar_values[BAR_COUNT][BAR_VALUE_COUNT] = {
        {champion->current_health,  champion->maximum_health },
        {champion->current_stamina, champion->maximum_stamina},
        {champion->current_mana,    champion->maximum_mana   }
    };
    Bitmap screen = video_get_screen();
    for (int k = 0; k < BAR_COUNT; k++) {
        Box bar, empty;
        if (!ui_zone_box(ZONE_BAR_FIRST + BAR_ZONE_STEP * k + champion_index, &bar))
            continue;
        if (bar_values[k][0] < bar_values[k][1]) {
            empty = bar;
            if (bar_values[k][0]) {
                int16_t filled = (int32_t)bar_values[k][0] * empty.h / bar_values[k][1];
                empty.h -= filled > 1 ? filled : 1;
            }
            if (empty.h > 0) {
                draw_fill(&screen, &empty, COLOR_DARKEST_GRAY);
                bar.y = empty.h + empty.y;
                bar.h -= empty.h;
            }
        }
        if (bar_values[k][0] && bar.h > 0)
            draw_fill(&screen, &bar, get_champion_color(champion_index));
    }
}

/* Returns the icon of an empty slot: the body part (red when wounded), the neck or pouch outline, or the plain
   slot. */
static int16_t get_empty_slot_icon(int16_t slot, bool wounded)
{
    if (slot < UI_BODY_SLOT_COUNT)
        return ICON_EMPTY_BODY_SLOT_FIRST + slot * 2 + wounded;
    if (slot >= SLOT_NECK && slot <= SLOT_BACKPACK_FIRST)
        return ICON_EMPTY_NECK_POUCH_BASE + slot;
    return ICON_EMPTY_SLOT;
}

void status_draw_slot(int16_t champion_index, int16_t slot)
{
    const Champion *champion = &g_champions[champion_index];
    bool inv = champion_index == g_session.inventory_champion_index;
    if (!inv && (slot > SLOT_HAND_ACTION || champion_index == g_session.candidate_champion_index))
        return;
    int16_t slot_box = inv ? slot + UI_SLOT_BOX_INVENTORY_FIRST : slot + champion_index * 2;
    Bitmap screen = video_get_screen();
    Box border_box;
    uint16_t thing = slot < SLOT_COUNT ? champion->slots[slot] : g_open_chest_slots[slot - SLOT_CHEST_FIRST];
    bool wounded = slot < UI_BODY_SLOT_COUNT && (champion->wounds & 1 << slot);
    int16_t icon;
    if (thing == THING_NONE) {
        icon = get_empty_slot_icon(slot, wounded);
    } else {
        icon = object_get_icon_index(thing);
        if (inv && slot == SLOT_HAND_ACTION && icon == ICON_CHEST_CLOSED)
            icon = ICON_CHEST_OPEN;
    }
    int16_t border = -1;
    if (slot < UI_BODY_SLOT_COUNT)
        border = wounded ? GFX_SLOT_BOX_WOUNDED : GFX_SLOT_BOX_NORMAL;
    if (slot == SLOT_HAND_ACTION && champion_index == g_session.acting_champion_index)
        border = GFX_SLOT_BOX_ACTING_HAND;
    if (border != -1 && ui_get_slot_box_zone(slot_box, true, &border_box))
        ui_blit_graphic_box(inv ? ui_get_viewport() : &screen, border, &border_box, COLOR_DARKEST_GRAY);
    ui_draw_slot_icon(slot_box, icon);
}

void status_draw_damage(int16_t champion_index, int16_t damage)
{
    Bitmap screen = video_get_screen();
    char buf[NUMBER_TEXT_SIZE];
    bool inv = champion_index == g_session.inventory_champion_index;
    int16_t zone = champion_index + (inv ? ZONE_PORTRAIT_DAMAGE_FIRST : ZONE_STATUS_BOX_DAMAGE_FIRST);
    ui_blit_graphic(&screen, inv ? GFX_DAMAGE_PORTRAIT : GFX_DAMAGE_STATUS_BOX, zone, COLOR_FLESH);
    ui_print_zone(&screen, zone, COLOR_WHITE, COLOR_RED, ui_format_number(buf, sizeof buf, damage, false, VALUE_WIDTH));
    status_draw_champion(champion_index);
}

/* Draws the party icon of a champion (top right, at its cell, facing its direction relative to
   the party); light gray and recolored while the party is invisible. */
static void show_icon(int16_t champion_index)
{
    const Champion *champion = &g_champions[champion_index];
    int16_t icon_width = tables_get_champion_icon_width();
    int16_t icon_height = tables_get_champion_icon_height();
    uint8_t px[CHAMPION_ICON_MAX * CHAMPION_ICON_MAX];
    Bitmap icon = {icon_width, icon_height, px};
    Bitmap screen = video_get_screen();
    const Bitmap *icons = gfx_get_bitmap(GFX_CHAMPION_ICONS);
    bool invisible = g_party.invisibility_count != 0;
    if (icon_width * icon_height > (int)sizeof px)
        return;
    int16_t cell = NORMALIZE(champion->cell - g_party_direction);
    memset(px, invisible ? COLOR_DARK_GRAY : get_champion_color(champion_index), sizeof px);
    if (icons)
        draw_blit(&(BlitSource){icons, NORMALIZE(champion->direction - g_party_direction) * icon_width, 0,
                                COLOR_DARKEST_GRAY, 0},
                  &icon, &(Box){0, 0, icon_width, icon_height});
    if (invisible) {
        const uint8_t *changes = tables_get_palette_changes(TABLES_CHANGES_INVISIBILITY);
        for (int i = 0; i < icon_width * icon_height; i++)
            px[i] = changes[px[i] & COLOR_INDEX_MASK];
    }
    ui_fill_zone(&screen, ZONE_CHAMPION_ICON_FIRST + cell, COLOR_BLACK);
    ui_blit_zone(&screen, &icon, ZONE_CHAMPION_ICON_FIRST + cell, COLOR_NONE);
}

/* Draws the portrait in the status box while the inventory is open. */
static void show_portrait(int16_t champion_index)
{
    Bitmap screen = video_get_screen();
    Bitmap portrait = ui_get_champion_portrait(champion_index);
    int16_t zone = ZONE_STATUS_BOX_PORTRAIT_FIRST + champion_index;
    Box b;
    if (!ui_zone_box(zone, &b))
        return;
    b.w = tables_get_portrait_width();
    b.h = tables_get_portrait_height();
    draw_blit(&(BlitSource){&portrait, 0, 0, COLOR_NONE, 0}, &screen, &b);
    if (g_party.invisibility_count)
        ui_fill_zone_pattern(&screen, zone, COLOR_DARKEST_GRAY);
}

/* Draws the status box of a living champion: background, shields, and the parts that follow. */
static uint16_t show_status_box(int16_t champion_index, uint16_t attr, bool inv)
{
    const Champion *champion = &g_champions[champion_index];
    Bitmap screen = video_get_screen();
    Box box;
    if (ui_zone_box(ZONE_STATUS_BOX_FIRST + champion_index, &box)) {
        int16_t shields[SHIELD_KINDS], n = 0;
        draw_fill(&screen, &box, COLOR_DARKEST_GRAY);
        if (g_party.fire_shield_defense > 0)
            shields[n++] = GFX_SHIELD_FIRE;
        if (g_party.spell_shield_defense > 0)
            shields[n++] = GFX_SHIELD_SPELL;
        if (g_party.shield_defense > 0 || champion->shield_defense)
            shields[n++] = GFX_SHIELD_PARTY;
        while (n--)
            ui_blit_graphic_box(&screen, shields[n], &box, COLOR_FLESH);
    }
    if (inv) {
        show_portrait(champion_index);
        return attr | CHAMPION_ATTR_STATISTICS;
    }
    return attr | CHAMPION_ATTR_ACTION_HAND | CHAMPION_ATTR_WOUNDS | CHAMPION_ATTR_STATISTICS |
           CHAMPION_ATTR_NAME_TITLE;
}

/* Draws the name in the status box (gold for the leader), or name and title in the inventory. */
static uint16_t show_name(int16_t champion_index, uint16_t attr, bool inv)
{
    const Champion *c = &g_champions[champion_index];
    Bitmap screen = video_get_screen();
    uint8_t color = champion_index == g_leader_index ? COLOR_GOLD : COLOR_LIGHT_GRAY;
    if (!inv) {
        ui_fill_zone(&screen, ZONE_STATUS_BOX_NAME_FIRST + champion_index, COLOR_DARK_GRAY);
        ui_print_zone(&screen, ZONE_STATUS_BOX_NAME_TEXT_FIRST + champion_index, color, COLOR_DARK_GRAY, c->name);
        return attr;
    }
    char s[PANEL_LINE_SIZE];
    bool joined = c->title[0] && strchr(",;-", c->title[0]); /* "NAME, TITLE" without a space */
    snprintf(s, sizeof s, "%.8s%s%.20s", c->name, joined ? "" : " ", c->title);
    ui_print_zone(ui_get_viewport(), ZONE_NAME_TITLE, color, COLOR_DARKEST_GRAY, s);
    return attr | CHAMPION_ATTR_VIEWPORT;
}

/* Draws the status box of a dead champion: the dead box, the name, and the action icon. */
static void show_dead_status_box(int16_t champion_index)
{
    Bitmap screen = video_get_screen();
    Box box;
    if (ui_zone_box(ZONE_STATUS_BOX_FIRST + champion_index, &box))
        ui_blit_graphic_box(&screen, GFX_STATUS_BOX_DEAD, &box, COLOR_NONE);
    ui_print_zone(&screen, ZONE_STATUS_BOX_NAME_TEXT_FIRST + champion_index, COLOR_LIGHT_GRAY, COLOR_DARK_GRAY,
                  g_champions[champion_index].name);
    menus_draw_action_icon(champion_index);
}

/* Draws the parts of a living champion that the redraw flags name, then the viewport when the inventory
   changed. */
static void show_living_parts(int16_t champion_index, uint16_t attr, bool inv)
{
    if (attr & CHAMPION_ATTR_NAME_TITLE)
        attr = show_name(champion_index, attr, inv);
    if (attr & CHAMPION_ATTR_STATISTICS) {
        show_bar_graphs(champion_index);
        if (inv)
            panel_draw_statistics(champion_index);
    }
    if (attr & CHAMPION_ATTR_WOUNDS) {
        for (int s = inv ? UI_BODY_SLOT_COUNT - 1 : SLOT_HAND_ACTION; s >= 0; s--)
            status_draw_slot(champion_index, s);
    }
    if (attr & CHAMPION_ATTR_LOAD && inv)
        panel_draw_load(champion_index);
    if (attr & CHAMPION_ATTR_ICON)
        show_icon(champion_index);
    if (attr & CHAMPION_ATTR_PANEL && inv)
        panel_draw();
    if (attr & CHAMPION_ATTR_ACTION_HAND) {
        status_draw_slot(champion_index, SLOT_HAND_ACTION);
        menus_draw_action_icon(champion_index);
    }
    if (inv && (attr & INVENTORY_VIEWPORT_PARTS))
        attr |= CHAMPION_ATTR_VIEWPORT;
    if (attr & CHAMPION_ATTR_VIEWPORT)
        ui_draw_viewport();
}

void status_draw_champion(int16_t champion_index)
{
    Champion *champion = &g_champions[champion_index];
    uint16_t attr = champion->attributes;
    bool inv = champion_index == g_session.inventory_champion_index;
    if (!(attr & CHAMPION_ATTR_REDRAW_MASK))
        return;
    if (attr & CHAMPION_ATTR_STATUS_BOX) {
        if (champion->current_health)
            attr = show_status_box(champion_index, attr, inv);
        else
            show_dead_status_box(champion_index);
    }
    if (champion->current_health)
        show_living_parts(champion_index, attr, inv);
    champion->attributes &= CHAMPION_ATTR_KEEP_MASK;
}

void status_draw_all(uint16_t attributes)
{
    for (uint16_t i = 0; i < g_party_champion_count; i++) {
        champion_add_redraw_flags(i, attributes);
        status_draw_champion(i);
    }
}
