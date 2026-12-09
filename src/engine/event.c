/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "event.h"
#include "adventure.h"
#include "bytes.h"
#include "ids.h"
#include "tables.h"
#include "action.h"
#include "champion.h"
#include "game.h"
#include "group.h"
#include "inventory.h"
#include "magic.h"
#include "map.h"
#include "message.h"
#include "move.h"
#include "party.h"
#include "projectile.h"
#include "record.h"
#include "savegame.h"
#include "sensor.h"
#include "sound.h"
#include "timeline.h"

/* Damage, limits and tick counts of the door, counter, generator, light and rebirth events. */
#define DOOR_CLOSE_DAMAGE       5
#define COUNTER_MAXIMUM         511 /* the counter data has 9 bits */
#define GENERATOR_DELAY_LONG    127 /* a delay above this value counts in units of 64 ticks above 126 */
#define GENERATOR_DELAY_UNIT    64
#define LIGHT_STEP_TICKS        4
#define REBIRTH_EXPLOSION_TICKS 5

void (*g_endgame_sensor_hook)(uint16_t delay);

/* AND/OR gate data: bits 0-3 are the inputs (one per cell), bits 4-7 are the expected inputs. */
#define GATE_INPUTS(data)   ((data) & 15)
#define GATE_EXPECTED(data) ((data) >> 4 & 15)

typedef struct {
    bool material;
    uint16_t attributes;
} GroupMaterial;

/* A group that a door or a fake wall can hit: it is not non-material. */
static GroupMaterial material_group_at(int16_t x, int16_t y)
{
    uint16_t group = map_find_thing((Location){x, y}, THING_GROUP);
    if (group == THING_ENDOFLIST)
        return (GroupMaterial){false, 0};
    uint16_t attributes = map_get_creature_attributes(group);
    return (GroupMaterial){!(attributes & CREATURE_NON_MATERIAL), attributes};
}

static void add_again_next_tick(TimelineEvent *event)
{
    event->map_time++;
    timeline_add_event(event);
}

/* A closing door that meets the party or a material group goes back one step instead; the party or the group
   takes damage. Returns true when the door stopped. */
static bool is_closing_door_blocked(int16_t map, int16_t x, int16_t y, int16_t state)
{
    if (map_is_party_on((Location){x, y}) && state != DOOR_OPEN) {
        if (g_party_champion_count) {
            rec_door_set_state(map, x, y, DOOR_OPEN);
            /* Advanced cheat: a party that walks through walls takes no damage from a closing door. */
            if (!g_session.cheat_walls && champion_damage_all(DOOR_CLOSE_DAMAGE, WOUND_HEAD, ATTACK_SELF))
                sound_request_play(SOUND_PARTY_DAMAGED, (Location){x, y}, SOUND_MODE_AFTER_TICK, 0);
        }
        return true;
    }
    GroupMaterial group = material_group_at(x, y);
    if (!group.material)
        return false;
    int16_t height = rec_door_is_vertical(map_get_square_first_thing(x, y)) ? creature_height(group.attributes) : 1;
    if (height > state)
        return false;
    group_door_damages_creatures(x, y);
    rec_door_set_state(map, x, y, state != DOOR_OPEN ? state - 1 : DOOR_OPEN);
    sound_request_play(SOUND_DOOR_HITS_CREATURE, (Location){x, y}, SOUND_MODE_AFTER_TICK, 0);
    return true;
}

/* One door step per tick: set opens (state down to open), clear closes (state up to closed). A closing door
   that hits the party or a group goes back one step; the group takes damage. */
static void process_door_animation(TimelineEvent *event)
{
    int16_t x = event_square_x(event);
    int16_t y = event_square_y(event);
    int16_t effect = event_effect(event);
    int16_t map = g_current_map_index;
    int16_t state = rec_door_state(rec_square_byte(map, x, y));
    if (state == DOOR_DESTROYED)
        return;
    event->map_time++;
    if (effect == EFFECT_CLEAR && is_closing_door_blocked(map, x, y, state)) {
        add_again_next_tick(event);
        return;
    }
    if ((effect == EFFECT_SET && state == DOOR_OPEN) || (effect == EFFECT_CLEAR && state == DOOR_CLOSED))
        return;
    state += effect == EFFECT_SET ? -1 : 1;
    rec_door_set_state(map, x, y, state);
    sound_request_play(SOUND_DOOR, (Location){x, y}, SOUND_MODE_AFTER_TICK, 0);
    if (effect == EFFECT_SET ? state == DOOR_OPEN : state == DOOR_CLOSED)
        return;
    timeline_add_event(event);
}

static void process_door_destruction(TimelineEvent *event)
{
    rec_door_set_state(g_current_map_index, event_square_x(event), event_square_y(event), DOOR_DESTROYED);
}

/* A door event becomes a door animation event at the same time. Toggle closes an open door and opens any other. */
static void process_door(TimelineEvent *event)
{
    int16_t state = rec_door_state(rec_square_byte(g_current_map_index, event_square_x(event), event_square_y(event)));
    if (state == DOOR_DESTROYED)
        return;
    if (event_effect(event) == EFFECT_TOGGLE)
        event_set_effect(event, state == DOOR_OPEN ? EFFECT_CLEAR : EFFECT_SET);
    else if (event_effect(event) == EFFECT_SET ? state == DOOR_OPEN : state == DOOR_CLOSED)
        return;
    event->type = EVENT_DOOR_ANIMATION;
    timeline_add_event(event);
}

/* Opens or closes a fake wall. Closing waits while the party or a material group is on the square. */
static void process_fake_wall(TimelineEvent *event)
{
    int16_t x = event_square_x(event);
    int16_t y = event_square_y(event);
    int16_t effect = event_effect(event);
    int16_t map = g_current_map_index;
    uint8_t square = rec_square_byte(map, x, y);
    if (effect == EFFECT_TOGGLE)
        effect = square & FAKE_WALL_OPEN ? EFFECT_CLEAR : EFFECT_SET;
    if (effect != EFFECT_CLEAR) {
        rec_square_set_byte(map, x, y, square | FAKE_WALL_OPEN);
        return;
    }
    if (map_is_party_on((Location){x, y}) || material_group_at(x, y).material) {
        add_again_next_tick(event);
        return;
    }
    rec_square_set_byte(map, x, y, rec_square_byte(map, x, y) & ~FAKE_WALL_OPEN);
}

/* A moved projectile keeps its step energy and gets its new square, direction, cell, and map. */
static void update_projectile_event(uint16_t projectile, const MoveDestination *destination)
{
    TimelineEvent *e = &g_timeline.events[rec_projectile_event_index(projectile)];
    e->c = projectile_event_c(destination->x, destination->y, destination->direction, projectile_event_step_energy(e));
    e->b = THING_WITH_CELL(projectile, destination->cell);
    e->map_time = EVENT_MAP_TIME(destination->map, e->map_time & EVENT_TIME_MASK);
}

/* A moved explosion gets its new square, cell, and map in its explosion events. */
static void update_explosion_events(uint16_t explosion, const MoveDestination *destination)
{
    for (uint16_t i = 0; i < g_timeline.high_water; i++) {
        TimelineEvent *e = &g_timeline.events[i];
        if (e->type == EVENT_EXPLOSION && e->c == explosion) {
            e->b = event_square(destination->x, destination->y);
            e->c = THING_WITH_CELL(explosion, destination->cell);
            e->map_time = EVENT_MAP_TIME(destination->map, e->map_time & EVENT_TIME_MASK);
        }
    }
}

/* The party, the group, and each object on the square move again, for example into an opened pit. */
static void reenter_square_things(int16_t x, int16_t y)
{
    Location at = {x, y};
    if (map_is_party_on(at))
        move_get_move_result(&(Move){.thing = THING_NONE, .from = at, .to = at}, NULL);
    uint16_t group = map_find_thing(at, THING_GROUP);
    if (group != THING_ENDOFLIST)
        move_get_move_result(&(Move){.thing = group, .from = at, .to = at}, NULL);
    uint16_t thing = map_get_square_first_object(x, y);
    int16_t objects = 0;
    for (uint16_t t = thing; t != THING_ENDOFLIST; t = rec_thing_next(t))
        objects += THING_TYPE(t) > THING_GROUP;
    while (thing != THING_ENDOFLIST && objects) {
        objects--;
        uint16_t next = rec_thing_next(thing);
        uint16_t type = THING_TYPE(thing);
        MoveDestination destination;
        if (type > THING_GROUP)
            move_get_move_result(&(Move){.thing = thing, .from = at, .to = at}, &destination);
        if (type == THING_PROJECTILE)
            update_projectile_event(thing, &destination);
        else if (type == THING_EXPLOSION)
            update_explosion_events(thing, &destination);
        thing = next;
    }
}

/* Opens or closes a teleporter or a pit. Opening moves the things on the square. */
static void open_or_close(TimelineEvent *event)
{
    int16_t x = event_square_x(event);
    int16_t y = event_square_y(event);
    int16_t map = g_current_map_index;
    uint8_t square = rec_square_byte(map, x, y);
    if (event_effect(event) == EFFECT_TOGGLE)
        event_set_effect(event, square & TELEPORTER_OPEN ? EFFECT_CLEAR : EFFECT_SET);
    if (event_effect(event) == EFFECT_SET) {
        rec_square_set_byte(map, x, y, square | TELEPORTER_OPEN);
        reenter_square_things(x, y);
    } else {
        rec_square_set_byte(map, x, y, square & ~TELEPORTER_OPEN);
    }
}

static void process_teleporter(TimelineEvent *event)
{
    open_or_close(event);
}
static void process_pit(TimelineEvent *event)
{
    open_or_close(event);
}

/* Shows, hides, or toggles a text. Returns true when the text becomes visible. */
static bool change_text_visibility(uint16_t text, int16_t effect)
{
    bool was_visible = rec_text_is_visible(text);
    rec_text_set_visible(text, effect == EFFECT_TOGGLE ? !was_visible : effect == EFFECT_SET);
    return !was_visible && rec_text_is_visible(text);
}

/* A group generator plays its sound, disables itself, and comes back after its regeneration delay.
   It first creates the group. */
static void trigger_group_generator(uint16_t sensor, const TimelineEvent *event, int16_t x, int16_t y)
{
    group_generate_from_sensor(sensor, x, y);
    if (rec_sensor_is_audible(sensor))
        sound_request_play(SOUND_BUZZ, (Location){x, y}, SOUND_MODE_AFTER_TICK, 0);
    uint16_t delay = rec_sensor_generator_delay(sensor);
    if (!rec_sensor_is_once_only(sensor) && !delay)
        return;
    rec_sensor_set_type(sensor, SENSOR_DISABLED);
    if (rec_sensor_is_once_only(sensor))
        return;
    if (delay > GENERATOR_DELAY_LONG)
        delay = (delay - (GENERATOR_DELAY_LONG - 1)) * GENERATOR_DELAY_UNIT;
    TimelineEvent enable = {.map_time = EVENT_MAP_TIME(g_current_map_index, g_game_time + delay),
                            .type = EVENT_ENABLE_GROUP_GENERATOR,
                            .b = event->b};
    timeline_add_event(&enable);
}

/* Texts on the corridor change visibility, and group generators run. */
static void process_corridor(TimelineEvent *event)
{
    int16_t x = event_square_x(event);
    int16_t y = event_square_y(event);
    for (uint16_t t = map_get_square_first_thing(x, y); t != THING_ENDOFLIST; t = rec_thing_next(t)) {
        if (THING_TYPE(t) == THING_TEXT) {
            if (change_text_visibility(t, event_effect(event)) && map_is_party_on((Location){x, y}))
                message_print_dungeon_text(t);
        } else if (THING_TYPE(t) == THING_SENSOR && rec_sensor_type(t) == SENSOR_FLOOR_GROUP_GENERATOR) {
            trigger_group_generator(t, event, x, y);
        }
    }
}

/* The first disabled sensor of the square becomes a group generator again. */
static void enable_group_generator(TimelineEvent *event)
{
    for (uint16_t t = map_get_square_first_thing(event_square_x(event), event_square_y(event));
         t != THING_NONE && t != THING_ENDOFLIST; t = rec_thing_next(t)) {
        if (THING_TYPE(t) == THING_SENSOR && rec_sensor_type(t) == SENSOR_DISABLED) {
            rec_sensor_set_type(t, SENSOR_FLOOR_GROUP_GENERATOR);
            return;
        }
    }
}

/* A hold sensor sets or clears with the condition (inverted by the revert bit). Other sensors trigger when it is true. */
static void trigger_on_condition(uint16_t sensor, int16_t condition, int16_t x, int16_t y, int16_t cell)
{
    bool clear = rec_sensor_is_reverted(sensor) == condition;
    if (rec_sensor_effect(sensor) == EFFECT_HOLD)
        sensor_trigger_effect(sensor, clear ? EFFECT_CLEAR : EFFECT_SET, x, y, cell);
    else if (!clear)
        sensor_trigger_effect(sensor, rec_sensor_effect(sensor), x, y, cell);
}

/* A counter counts up (set) or down, and triggers at 0. */
static void count(uint16_t sensor, int16_t effect, int16_t x, int16_t y, int16_t cell)
{
    uint16_t data = rec_sensor_data(sensor);
    if (!data)
        return;
    if (effect == EFFECT_SET) {
        if (data < COUNTER_MAXIMUM)
            data++;
    } else {
        data--;
    }
    rec_sensor_set_data(sensor, data);
    if (rec_sensor_effect(sensor) == EFFECT_HOLD)
        sensor_trigger_effect(sensor, rec_sensor_is_reverted(sensor) == (data == 0) ? EFFECT_CLEAR : EFFECT_SET, x, y,
                              cell);
    else if (!data)
        sensor_trigger_effect(sensor, rec_sensor_effect(sensor), x, y, cell); /* the revert bit does not apply here */
}

/* An AND/OR gate sets, clears, or toggles the input of the cell, and triggers when the inputs match. */
static void set_gate_input(uint16_t sensor, int16_t effect, int16_t x, int16_t y, int16_t cell)
{
    uint16_t data = rec_sensor_data(sensor);
    uint16_t input = 1 << cell;
    if (effect == EFFECT_TOGGLE ? (data & input) != 0 : effect != EFFECT_SET)
        data &= ~input;
    else
        data |= input;
    rec_sensor_set_data(sensor, data);
    trigger_on_condition(sensor, GATE_EXPECTED(data) == GATE_INPUTS(data), x, y, cell);
}

void event_process_wall(TimelineEvent *event)
{
    int16_t x = event_square_x(event);
    int16_t y = event_square_y(event);
    int16_t cell = event_cell(event);
    int16_t effect = event_effect(event);
    for (uint16_t t = map_get_square_first_thing(x, y); t != THING_ENDOFLIST; t = rec_thing_next(t)) {
        if (THING_TYPE(t) == THING_TEXT && THING_CELL(t) == cell)
            change_text_visibility(t, effect);
        else if (THING_TYPE(t) == THING_SENSOR && rec_sensor_type(t) == SENSOR_WALL_COUNTER)
            count(t, effect, x, y, cell);
        else if (THING_TYPE(t) == THING_SENSOR && rec_sensor_type(t) == SENSOR_WALL_AND_OR_GATE)
            set_gate_input(t, effect, x, y, cell);
        else if (THING_TYPE(t) == THING_SENSOR && projectile_is_launcher_sensor(t) && THING_CELL(t) == cell) {
            projectile_trigger_launcher(t, event);
            if (rec_sensor_is_once_only(t))
                rec_sensor_set_type(t, SENSOR_DISABLED);
        } else if (THING_TYPE(t) == THING_SENSOR && rec_sensor_type(t) == SENSOR_WALL_ENDGAME) {
            g_session.won = true;
            if (g_adventure != ADVENTURE_CSB) /* DM: the saved game no longer counts; CSB keeps it */
                savegame_forget();
            if (g_endgame_sensor_hook)
                g_endgame_sensor_hook(rec_sensor_delay(t));
        }
    }
    sensor_process_rotation_effect();
}

/* The event holds the signed light power. Each step applies one step of the light table and adds the rest later. */
static void process_light(TimelineEvent *event)
{
    int16_t power = event->b;
    if (!power)
        return;
    bool negative = power < 0;
    if (negative)
        power = -power;
    int16_t rest = power - 1;
    int16_t delta = tables_get_light_amount(power) - tables_get_light_amount(rest);
    if (negative) {
        delta = -delta;
        rest = -rest;
    }
    g_party.magical_light_amount += delta;
    if (rest) {
        TimelineEvent next = {.map_time = EVENT_MAP_TIME(g_party_map_index, g_game_time + LIGHT_STEP_TICKS),
                              .type = EVENT_LIGHT,
                              .b = rest};
        timeline_add_event(&next);
    }
}

bool event_is_door_destroyed(Location at, int16_t attack, bool magic, uint16_t ticks)
{
    int16_t x = at.x, y = at.y;
    uint16_t door = map_get_square_first_thing(x, y);
    if (magic ? !rec_door_is_magic_breakable(door) : !rec_door_is_force_breakable(door))
        return false;
    uint8_t square = rec_square_byte(g_current_map_index, x, y);
    if (attack < door_info_defense(g_current_map_door_info[rec_door_type(door)]) ||
        rec_door_state(square) != DOOR_CLOSED)
        return false;
    if (!ticks) {
        rec_door_set_state(g_current_map_index, x, y, DOOR_DESTROYED);
    } else {
        TimelineEvent event = {.map_time = EVENT_MAP_TIME(g_current_map_index, g_game_time + ticks),
                               .type = EVENT_DOOR_DESTRUCTION,
                               .b = event_square(x, y)};
        timeline_add_event(&event);
    }
    return true;
}

/* The action hand works again: the action defense ends. After a shot the next ammunition of the quiver goes to the
   ready hand (quiver line 1 first, then slots 7-9). */
static void enable_champion_action(int16_t champion_index)
{
    Champion *c = &g_champions[champion_index];
    c->enable_action_event_index = -1;
    c->attributes &= ~CHAMPION_ATTR_ACTION_DISABLED;
    if (c->action_index != ACTION_NONE)
        c->action_defense -= tables_get_action_info(c->action_index)->defense;
    if (c->current_health) {
        if (c->action_index == ACTION_SHOOT && c->slots[SLOT_HAND_READY] == THING_NONE) {
            static const uint16_t quiver_order[] = {SLOT_QUIVER_LINE1_1, SLOT_QUIVER_LINE2_1, SLOT_QUIVER_LINE1_2,
                                                    SLOT_QUIVER_LINE2_2};
            for (int i = 0; i < ARRAY_COUNT(quiver_order); i++) {
                if (action_is_ammo_for_weapon(champion_index, SLOT_HAND_ACTION, quiver_order[i])) {
                    inventory_add_object_in_slot(
                        champion_index, inventory_take_slot_object(champion_index, quiver_order[i]), SLOT_HAND_READY);
                    break;
                }
            }
        }
        c->attributes |= CHAMPION_ATTR_ACTION_HAND;
    }
    c->action_index = ACTION_NONE;
}

/* The damage number on the champion portrait disappears. */
static void hide_damage_received(int16_t champion_index)
{
    Champion *c = &g_champions[champion_index];
    c->hide_damage_received_event_index = -1;
    if (!c->current_health)
        return;
    if (champion_index == g_session.inventory_champion_index)
        c->attributes |= CHAMPION_ATTR_STATUS_BOX;
    else
        c->attributes |= CHAMPION_ATTR_NAME_TITLE;
}

/* Vi altar rebirth in three steps (event cell byte: the step): 2 the rebirth explosion, 1 the bones of the champion
   disappear, 0 the champion lives again. The bones hold the champion index in their charges. */
static void process_vi_altar_rebirth(TimelineEvent *event)
{
    int16_t x = event_square_x(event);
    int16_t y = event_square_y(event);
    int16_t cell = event_cell(event);
    int16_t step = event_effect(event);
    uint16_t champion_index = event->priority;
    if (step == 0) {
        champion_resurrect(champion_index);
        return;
    }
    if (step == 2) {
        explosion_create(EXPLOSION_THING(EXPLOSION_REBIRTH_STEP_1), 0, (Location){x, y}, (Location){x, y}, cell);
        event->map_time += REBIRTH_EXPLOSION_TICKS;
    } else {
        uint16_t thing = map_get_square_first_thing(x, y);
        while (thing != THING_ENDOFLIST &&
               !(THING_CELL(thing) == cell && THING_TYPE(thing) == THING_JUNK &&
                 object_get_icon_index(thing) == ICON_BONES && rec_junk_charges(thing) == champion_index))
            thing = rec_thing_next(thing);
        if (thing == THING_ENDOFLIST)
            return;
        map_unlink_thing_from_list(thing, 0, x, y);
        rec_thing_set_free(thing);
        event->map_time++;
    }
    event_set_effect(event, step - 1);
    timeline_add_event(event);
}

/* A poison step, or the end of a spell effect on the party or a champion. */
static void process_effect_event(const TimelineEvent *event)
{
    switch (event->type) {
    case EVENT_INVISIBILITY_END:
        g_party.invisibility_count--;
        break;
    case EVENT_CHAMPION_SHIELD_END:
        g_champions[event->priority].shield_defense -= event->b;
        break;
    case EVENT_THIEVES_EYE_END:
        g_party.thieves_eye_count--;
        break;
    case EVENT_PARTY_SHIELD_END:
        g_party.shield_defense -= event->b;
        break;
    case EVENT_POISON:
        g_champions[event->priority].poison_event_count--;
        champion_poison(event->priority, event->b);
        break;
    case EVENT_SPELL_SHIELD_END:
        g_party.spell_shield_defense -= event->b;
        break;
    case EVENT_FIRE_SHIELD_END:
        g_party.fire_shield_defense -= event->b;
        break;
    case EVENT_FOOTPRINTS_END:
        g_party.footprints_count--;
        break;
    case EVENT_MAGIC_MAP_DAIN_END:
    case EVENT_MAGIC_MAP_ROS_END:
    case EVENT_MAGIC_MAP_KU_END:
        g_champions[event->priority].magic_map[event->type - EVENT_MAGIC_MAP_DAIN_END]--;
        break;
    case EVENT_MAGIC_MAP_NETA_END:
        g_champions[event->priority].magic_map[MAGIC_MAP_NETA] = 0;
        break;
    }
}

void event_process_expired(void)
{
    while (timeline_is_first_event_expired()) {
        TimelineEvent event;
        timeline_extract_first_event(&event);
        map_set_current_map(EVENT_MAP(&event));
        switch (event.type) {
        case EVENT_DOOR_ANIMATION:
            process_door_animation(&event);
            break;
        case EVENT_DOOR_DESTRUCTION:
            process_door_destruction(&event);
            break;
        case EVENT_CORRIDOR:
            process_corridor(&event);
            break;
        case EVENT_WALL:
            event_process_wall(&event);
            break;
        case EVENT_FAKE_WALL:
            process_fake_wall(&event);
            break;
        case EVENT_TELEPORTER:
            process_teleporter(&event);
            break;
        case EVENT_PIT:
            process_pit(&event);
            break;
        case EVENT_DOOR:
            process_door(&event);
            break;
        case EVENT_ENABLE_CHAMPION_ACTION:
            enable_champion_action(event.priority);
            if (event_quiver_slot(&event) != -1) /* after a throw: the slot that gets the next weapon of the quiver */
                action_refill_from_quiver(event.priority, event_quiver_slot(&event));
            break;
        case EVENT_HIDE_DAMAGE_RECEIVED:
            hide_damage_received(event.priority);
            break;
        case EVENT_VI_ALTAR_REBIRTH:
            process_vi_altar_rebirth(&event);
            break;
        case EVENT_PLAY_SOUND:
            sound_request_play(event.c, (Location){event_square_x(&event), event_square_y(&event)},
                               SOUND_MODE_AFTER_TICK, 0);
            break;
        case EVENT_REMOVE_FLUXCAGE:
            if (!g_session.won) {
                map_unlink_thing_from_list(event.c, 0, event_square_x(&event), event_square_y(&event));
                rec_thing_set_free(event.c);
            }
            break;
        case EVENT_EXPLOSION:
            explosion_process_step_event(&event);
            break;
        case EVENT_MOVE_PROJECTILE_IGNORE_IMPACTS:
        case EVENT_MOVE_PROJECTILE:
            projectile_process_move_event(&event);
            break;
        case EVENT_WATCHDOG:
            timeline_add_watchdog_event();
            break;
        case EVENT_MOVE_GROUP_SILENT:
        case EVENT_MOVE_GROUP_AUDIBLE:
            group_process_move_event(&event);
            break;
        case EVENT_ENABLE_GROUP_GENERATOR:
            enable_group_generator(&event);
            break;
        case EVENT_LIGHT:
            map_set_current_map(g_party_map_index);
            process_light(&event);
            break;
        default:
            if (event.type >= EVENT_GROUP_REACTION_DANGER_ON_SQUARE && event.type <= EVENT_UPDATE_BEHAVIOR_CREATURE_3)
                group_process_event(&event);
            else
                process_effect_event(&event);
            break;
        }
        map_set_current_map(g_party_map_index);
    }
}
