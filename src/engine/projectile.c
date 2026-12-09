/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "projectile.h"
#include "ids.h"
#include "tables.h"
#include "arith.h"
#include "champion.h"
#include "discard.h"
#include "event.h"
#include "game.h"
#include "group.h"
#include "inventory.h"
#include "map.h"
#include "move.h"
#include "party.h"
#include "random.h"
#include "record.h"
#include "sensor.h"
#include "sound.h"
#include "timeline.h"

/* Bit mask of the random chance of a projectile to pass a door. */
#define PROJECTILE_DOOR_PASS_RANDOM_MASK 0x7f

/* Explosion data base and attack of a launched object. */
#define LAUNCHER_EXPLOSION_DATA_BASE    128
#define LAUNCHER_ATTACK                 100
/* Object info indices that a launcher or a wall generator creates. */
#define LAUNCHER_INFO_TORCH_FIRST       4
#define LAUNCHER_INFO_TORCH_LAST        7
#define LAUNCHER_INFO_DAGGER            32
#define LAUNCHER_INFO_ARROW             51
#define LAUNCHER_INFO_SLAYER            52
#define LAUNCHER_INFO_ROCK              54
#define LAUNCHER_INFO_POISON_DART       55
#define LAUNCHER_INFO_THROWING_STAR     56
#define LAUNCHER_INFO_BOULDER           128
#define WOUND_HEAD_AND_TORSO            (WOUND_HEAD | WOUND_TORSO)
#define MAX_CREATURE_HEALTH             1000
#define FLUXCAGE_LIFETIME               100
#define REBIRTH_STEP_1_DELAY            5
#define POISON_CLOUD_FADE               3
#define POISON_CLOUD_MIN_ATTACK         5
#define SMOKE_FADE                      40
#define SMOKE_MIN_ATTACK                56
#define WEAK_EXPLOSION_MAX_ATTACK       80
#define POISON_CLOUD_MAX_DAMAGE         4
#define POISON_REACTION_MIN_DAMAGE      2
#define PROJECTILE_STEP_TICKS_PARTY_MAP 1
#define PROJECTILE_STEP_TICKS_OTHER_MAP 3

/* Wound bits of all body parts. */
#define WOUND_ALL                0x3f
/* Impact attack of a slime, fireball, or lightning explosion: a base plus random parts; lightning adds 16 times it. */
#define SLIME_POISON_RANDOM_MASK 0x0f
#define SLIME_ATTACK_RANDOM_MASK 0x1f
#define FIRE_ATTACK_RANDOM_MASK  0x0f

/* Base values of the slime, fire and lightning attacks. */
#define SLIME_POISON_BASE       10
#define FIRE_ATTACK_BASE        10
#define LIGHTNING_ATTACK_FACTOR 16
/* The projectile attack lowers this reduction of the impact attack. */
#define IMPACT_ATTACK_REDUCTION 32

/* Sides of a square around Lord Chaos and a fluxcage; Lord Chaos caged on three sides reacts to the danger. */
#define SIDE_WEST          0
#define SIDE_EAST          1
#define SIDE_NORTH         2
#define SIDE_SOUTH         3
#define FUSE_SIDES         4
#define CAGED_SIDES_DANGER 3

/* Results of a projectile hit on a creature cell. */
typedef enum {
    HIT_RESULT_NONE,     /* no creature in the cell, or a non-material creature */
    HIT_RESULT_HIT,      /* the projectile hit */
    HIT_RESULT_ABSORBED, /* the black flame ate the fireball */
} HitResult;
/* A creature hit: whether the projectile is an explosion, and the group that caught the flying object. */
typedef struct {
    bool is_explosion;
    uint16_t possessing_group;
    DamageOutcome *outcome;
} Hit;
/* The explosion of a bomb flask and its attack; explosion 0 for no flask. */
typedef struct {
    uint16_t explosion;
    uint16_t attack;
} FlaskExplosion;

bool g_fuse_sequence_requested;

/* The step to the square on each side: west, east, north, south. */
static const Location side_step[FUSE_SIDES] = {
    {-1, 0 },
    {1,  0 },
    {0,  -1},
    {0,  1 }
};

void projectile_reset(void)
{
    g_fuse_sequence_requested = false;
}

bool projectile_take_fuse_request(void)
{
    bool requested = g_fuse_sequence_requested;
    g_fuse_sequence_requested = false;
    return requested;
}

/* Adds a copy of the event one tick later. */
static void add_event_next_tick(const TimelineEvent *event)
{
    TimelineEvent next = *event;
    next.map_time++;
    timeline_add_event(&next);
}

void projectile_create(const ProjectileLaunch *launch)
{
    uint16_t projectile = discard_get_unused_thing(THING_PROJECTILE);
    if (projectile == THING_NONE) {
        if (THING_TYPE(launch->thing) != THING_EXPLOSION)
            move_get_move_result(
                &(Move){.thing = THING_WITH_CELL(launch->thing, launch->cell), .to = launch->at, .enters = true}, NULL);
        return;
    }
    projectile = THING_WITH_CELL(projectile, launch->cell);
    rec_projectile_set_slot(projectile, launch->thing);
    rec_projectile_set_energy(projectile, launch->kinetic_energy);
    rec_projectile_set_attack(projectile, launch->attack);
    map_link_thing_to_list(projectile, 0, launch->at.x, launch->at.y);
    TimelineEvent event = {
        .map_time = EVENT_MAP_TIME(g_current_map_index, g_game_time + 1),
        .type = launch->from_launcher ? EVENT_MOVE_PROJECTILE : EVENT_MOVE_PROJECTILE_IGNORE_IMPACTS,
        .b = projectile,
        .c = projectile_event_c(launch->at.x, launch->at.y, launch->direction, launch->step_energy),
    };
    rec_projectile_set_event_index(projectile, timeline_add_event(&event));
}

/* The damage of a fireball, lightning, or harm non-material explosion: random(attack / 2 + 1) + attack / 2 + 2. */
static uint16_t burst_damage(uint16_t attack)
{
    uint16_t half = (attack >> 1) + 1;
    return random16() % half + 1 + half;
}

/* Fireball and lightning burn the party or the creatures on the target square at once. */
static void damage_square(uint16_t explosion_thing, uint16_t attack, int16_t x, int16_t y, DamageOutcome *outcome)
{
    uint16_t damage = burst_damage(attack);
    if (explosion_thing == EXPLOSION_THING(EXPLOSION_LIGHTNING_BOLT)) {
        damage >>= 1;
        if (!damage)
            return;
    }
    if (map_is_party_on((Location){x, y})) {
        champion_damage_all(damage, WOUND_ALL, ATTACK_FIRE);
        return;
    }
    uint16_t group = map_find_thing((Location){x, y}, THING_GROUP);
    if (group == THING_ENDOFLIST)
        return;
    const CreatureInfo *info = group_info(group);
    uint16_t resistance = creature_fire_resistance(info);
    if (resistance == FIRE_IMMUNE)
        return;
    if (info->attributes & CREATURE_NON_MATERIAL)
        damage >>= 2;
    int16_t resisted = damage - random16() % (resistance * 2 + 1);
    if (resisted)
        *outcome = group_damage_all_creatures(group, x, y, resisted);
}

/* Returns false when no explosion thing is free. */
static bool place_explosion(uint16_t explosion_thing, uint16_t attack, Location at, int16_t cell)
{
    uint16_t explosion = discard_get_unused_thing(THING_EXPLOSION);
    if (explosion == THING_NONE)
        return false;
    int16_t x = at.x;
    int16_t y = at.y;
    rec_explosion_set_centered(explosion, cell == CELL_CENTERED);
    if (cell != CELL_CENTERED)
        explosion = THING_WITH_CELL(explosion, cell);
    rec_explosion_set_type(explosion, explosion_thing - EXPLOSION_THING_BASE);
    rec_explosion_set_attack(explosion, attack);
    if (explosion_thing < EXPLOSION_THING(EXPLOSION_HARM_NON_MATERIAL))
        sound_request_play(attack > WEAK_EXPLOSION_MAX_ATTACK ? SOUND_STRONG_EXPLOSION : SOUND_WEAK_EXPLOSION,
                           (Location){x, y}, SOUND_MODE_AFTER_TICK, 0);
    else if (explosion_thing != EXPLOSION_THING(EXPLOSION_SMOKE))
        sound_request_play(SOUND_SPELL, (Location){x, y}, SOUND_MODE_AFTER_TICK, 0);
    map_link_thing_to_list(explosion, 0, x, y);
    uint16_t delay = explosion_thing == EXPLOSION_THING(EXPLOSION_REBIRTH_STEP_1) ? REBIRTH_STEP_1_DELAY : 1;
    TimelineEvent event = {
        .map_time = EVENT_MAP_TIME(g_current_map_index, g_game_time + delay),
        .type = EVENT_EXPLOSION,
        .b = event_square(x, y),
        .c = explosion,
    };
    timeline_add_event(&event);
    return true;
}

/* Fireball and lightning burn the target square; the damage outcome goes to the caller. */
static void burn_explosion_square(uint16_t explosion_thing, uint16_t attack, Location target, DamageOutcome *outcome)
{
    if (explosion_thing == EXPLOSION_THING(EXPLOSION_LIGHTNING_BOLT) ||
        explosion_thing == EXPLOSION_THING(EXPLOSION_FIREBALL))
        damage_square(explosion_thing, attack, target.x, target.y, outcome);
}

void explosion_create(uint16_t explosion_thing, int16_t attack, Location at, Location target, int16_t cell)
{
    DamageOutcome ignored = OUTCOME_NO_CREATURE_KILLED;
    if (place_explosion(explosion_thing, attack, at, cell))
        burn_explosion_square(explosion_thing, attack, target, &ignored);
}

Impact projectile_get_impact_attack(uint16_t projectile, uint16_t thing)
{
    uint16_t kinetic_energy = rec_projectile_energy(projectile);
    int16_t attack;
    Impact impact = {.attack = 0, .type = ATTACK_BLUNT, .poison = 0};
    if (THING_TYPE(thing) == THING_EXPLOSION) {
        if (thing == EXPLOSION_THING(EXPLOSION_SLIME)) {
            uint16_t poison = random16() & SLIME_POISON_RANDOM_MASK;
            impact.poison = poison + SLIME_POISON_BASE;
            attack = (random16() & SLIME_ATTACK_RANDOM_MASK) + poison;
        } else if (thing >= EXPLOSION_THING(EXPLOSION_HARM_NON_MATERIAL)) {
            impact.type = ATTACK_MAGIC;
            if (thing == EXPLOSION_THING(EXPLOSION_POISON_BOLT)) {
                impact.poison = kinetic_energy;
                impact.attack = (kinetic_energy >> 4) + 1;
            }
            return impact;
        } else {
            impact.type = ATTACK_FIRE;
            uint16_t first = random16();
            uint16_t second = random16();
            attack = (second & FIRE_ATTACK_RANDOM_MASK) + (first & FIRE_ATTACK_RANDOM_MASK) + FIRE_ATTACK_BASE;
            if (thing == EXPLOSION_THING(EXPLOSION_LIGHTNING_BOLT)) {
                impact.type = ATTACK_LIGHTNING;
                attack = kinetic_energy + attack * LIGHTNING_ATTACK_FACTOR;
            }
        }
    } else {
        uint16_t base;
        if (THING_TYPE(thing) == THING_WEAPON)
            base = tables_get_weapon_info(rec_weapon_type(thing))->kinetic_energy;
        else
            base = random_2bits();
        attack = inventory_get_object_weight(thing) + base;
    }
    uint16_t value = ((kinetic_energy + attack) >> 4) + 1;
    uint16_t spread = random16();
    uint16_t extra = random_2bits();
    value = extra + spread % ((value >> 1) + 1) + value;
    impact.attack = max16(value >> 1, value - (IMPACT_ATTACK_REDUCTION - (rec_projectile_attack(projectile) >> 3)));
    return impact;
}

int16_t projectile_get_flight_direction(uint16_t projectile)
{
    return projectile_event_direction(&g_timeline.events[rec_projectile_event_index(projectile)]);
}

/* A creature hit: damage scaled by the creature defense, plus poison. A black flame eats fireballs. A creature that
   keeps sharp weapons catches the dagger, arrow, star, or dart. Returns HIT_RESULT_NONE when no creature stands in
   the cell, HIT_RESULT_HIT when the projectile hit, HIT_RESULT_ABSORBED when the black flame ate the fireball. */
static HitResult hit_creature(uint16_t projectile, uint16_t thing, Location target, int16_t cell, Hit *hit)
{
    uint16_t group = map_find_thing(target, THING_GROUP);
    int16_t creature_index = group_get_creature_in_cell(group, cell);
    if (creature_index < 0)
        return HIT_RESULT_NONE;
    uint16_t creature_type = rec_group_creature_type(group);
    const CreatureInfo *info = group_info(group);
    if (thing == EXPLOSION_THING(EXPLOSION_FIREBALL) && creature_type == CREATURE_BLACK_FLAME) {
        uint16_t health = rec_group_health(group, creature_index);
        uint16_t gain = projectile_get_impact_attack(projectile, EXPLOSION_THING(EXPLOSION_FIREBALL)).attack;
        rec_group_set_health(group, creature_index, min16(MAX_CREATURE_HEALTH, health + gain));
        return HIT_RESULT_ABSORBED;
    }
    if ((info->attributes & CREATURE_NON_MATERIAL) && thing != EXPLOSION_THING(EXPLOSION_HARM_NON_MATERIAL))
        return HIT_RESULT_NONE;
    Impact impact = projectile_get_impact_attack(projectile, thing);
    uint16_t attack = (uint16_t)(impact.attack << 6) / info->defense; /* 16-bit product as in the original */
    if (!attack)
        return HIT_RESULT_HIT;
    uint16_t poison = group_get_poison_attack(creature_type, impact.poison);
    DamageOutcome outcome = group_damage_creature(group, creature_index, target, attack + poison);
    if (outcome != OUTCOME_ALL_CREATURES_KILLED)
        group_process_reaction_event(target, REACTION_HIT_BY_PROJECTILE);
    *hit->outcome = outcome;
    if (!hit->is_explosion && outcome == OUTCOME_NO_CREATURE_KILLED && THING_TYPE(thing) == THING_WEAPON &&
        (info->attributes & CREATURE_KEEPS_THROWN_SHARP_WEAPONS)) {
        uint16_t type = rec_weapon_type(thing);
        if (type == WEAPON_DAGGER || type == WEAPON_ARROW || type == WEAPON_SLAYER || type == WEAPON_POISON_DART ||
            type == WEAPON_THROWING_STAR)
            hit->possessing_group = group;
    }
    return HIT_RESULT_HIT;
}

/* A projectile passes a door grate: a non-material spell always, another spell never, an object that fits through a
   grate by a chance that grows with the attack, unless it is solid junk. */
static bool passes_grate(uint16_t projectile, uint16_t thing)
{
    if (THING_TYPE(thing) == THING_EXPLOSION)
        return thing >= EXPLOSION_THING(EXPLOSION_HARM_NON_MATERIAL);
    if ((random16() & PROJECTILE_DOOR_PASS_RANDOM_MASK) >= rec_projectile_attack(projectile) ||
        !(tables_get_object_info(inventory_get_object_info_index(thing))->allowed_slots & OBJECT_PASSES_DOOR_GRATE))
        return false;
    if (THING_TYPE(thing) != THING_JUNK)
        return true;
    int16_t icon = object_get_icon_index(thing);
    return icon < ICON_JUNK_SOLID_FIRST || icon > ICON_JUNK_SOLID_LAST;
}

/* A door hit: an open-door spell opens a door with a button. Other projectiles may pass a grate, else they bash
   the door. Returns false when the projectile does not hit. */
static bool hit_door(uint16_t projectile, uint16_t thing, int16_t x, int16_t y)
{
    int16_t state = rec_door_state(rec_square_byte(g_current_map_index, x, y));
    uint16_t door = map_get_square_first_thing(x, y);
    if (state != DOOR_DESTROYED && thing == EXPLOSION_THING(EXPLOSION_OPEN_DOOR)) {
        if (rec_door_has_button(door))
            sensor_add_event(EVENT_DOOR, (Location){x, y}, 0, EFFECT_TOGGLE, g_game_time + 1);
        return true;
    }
    if (state == DOOR_DESTROYED || state <= DOOR_ALMOST_OPEN)
        return false;
    if ((door_attributes(door) & DOOR_PROJECTILES_PASS) && passes_grate(projectile, thing))
        return false;
    uint16_t attack = projectile_get_impact_attack(projectile, thing).attack + 1;
    uint16_t bonus = random16() % attack;
    event_is_door_destroyed((Location){x, y}, attack + bonus, false, 0);
    return true;
}

/* A Ful bomb or Ven bomb flask explodes into a fireball or a poison cloud with the potion power. Else 0. */
static FlaskExplosion get_flask_explosion(uint16_t thing)
{
    FlaskExplosion none = {0, 0};
    if (THING_TYPE(thing) != THING_POTION)
        return none;
    uint16_t type = rec_potion_type(thing);
    if (type != POTION_FUL_BOMB && type != POTION_VEN_BOMB)
        return none;
    return (FlaskExplosion){EXPLOSION_THING(type == POTION_FUL_BOMB ? EXPLOSION_FIREBALL : EXPLOSION_POISON_CLOUD),
                            rec_potion_power(thing)};
}

/* A spell projectile explodes with its kinetic energy: a poison bolt with a quarter, a lightning bolt with half. */
static uint16_t flying_spell_attack(uint16_t thing, uint16_t projectile)
{
    uint16_t attack = rec_projectile_energy(projectile);
    if (thing == EXPLOSION_THING(EXPLOSION_POISON_BOLT))
        return attack >> 2;
    if (thing == EXPLOSION_THING(EXPLOSION_LIGHTNING_BOLT))
        return attack >> 1;
    return attack;
}

/* The explosion of a spell projectile or of a flask at the impact; a spent poison or lightning bolt makes none. */
static void create_impact_explosion(uint16_t thing, uint16_t projectile, FlaskExplosion flask, ImpactSite site,
                                    DamageOutcome *outcome)
{
    Location at = site.at;
    Location target = site.target;
    int16_t cell = site.cell;
    bool flask_explodes = flask.explosion != 0;
    uint16_t explosion = flask_explodes ? flask.explosion : thing;
    uint16_t explosion_attack = flask_explodes ? flask.attack : flying_spell_attack(thing, projectile);
    bool weakened_to_nothing =
        !flask_explodes && !explosion_attack &&
        (thing == EXPLOSION_THING(EXPLOSION_POISON_BOLT) || thing == EXPLOSION_THING(EXPLOSION_LIGHTNING_BOLT));
    if (weakened_to_nothing)
        return;
    /* After a party hit, cell holds the champion index, as in the original. */
    if (place_explosion(explosion, explosion_attack, at,
                        explosion == EXPLOSION_THING(EXPLOSION_POISON_CLOUD) ? CELL_CENTERED : cell))
        burn_explosion_square(explosion, explosion_attack, target, outcome);
}

void projectile_delete(uint16_t projectile, uint16_t possessing_group, int16_t x, int16_t y)
{
    uint16_t thing = rec_projectile_slot(projectile);
    if (THING_TYPE(thing) != THING_EXPLOSION) {
        if (possessing_group == THING_NONE) {
            move_get_move_result(&(Move){.thing = THING_WITH_CELL(thing, THING_CELL(projectile)),
                                         .to.x = x,
                                         .to.y = y,
                                         .enters = true,
                                         .keeps_cell = true},
                                 NULL);
        } else if (rec_group_possessions(possessing_group) == THING_ENDOFLIST) {
            rec_thing_set_next(thing, THING_ENDOFLIST);
            rec_group_set_possessions(possessing_group, thing);
        } else {
            map_link_thing_to_list(thing, rec_group_possessions(possessing_group), -1, 0);
        }
    }
    rec_thing_set_free(projectile);
}

void projectile_delete_event(uint16_t projectile)
{
    timeline_delete_event(rec_projectile_event_index(projectile));
}

/* Tests whether a projectile hits the site; when it does, the object drops or explodes and the projectile ends. */
static bool has_impact_occurred(ImpactSite site, uint16_t projectile, DamageOutcome *outcome)
{
    int16_t impact_type = site.type;
    Location at = site.at;
    Location target = site.target;
    int16_t cell = site.cell;
    uint16_t thing = rec_projectile_slot(projectile);
    int16_t thing_type = THING_TYPE(thing);
    *outcome = OUTCOME_NO_CREATURE_KILLED;
    FlaskExplosion flask = get_flask_explosion(thing);
    bool flask_explodes = flask.explosion != 0;
    Hit hit = {
        .is_explosion = thing_type == THING_EXPLOSION && thing != EXPLOSION_THING(EXPLOSION_SLIME) &&
                        thing != EXPLOSION_THING(EXPLOSION_POISON_BOLT),
        .possessing_group = THING_NONE,
        .outcome = outcome,
    };
    Impact champion_impact = {0};
    bool effect_happens = true;
    if (impact_type == IMPACT_PARTY) {
        cell = champion_get_index_in_cell(cell);
        if (cell < 0)
            return false;
        champion_impact = projectile_get_impact_attack(projectile, thing);
    } else if (impact_type == IMPACT_CREATURE) {
        HitResult result = hit_creature(projectile, thing, target, cell, &hit);
        if (result == HIT_RESULT_NONE)
            return false;
        effect_happens = result == HIT_RESULT_HIT;
    } else if (impact_type == SQUARE_DOOR) {
        if (!hit_door(projectile, thing, target.x, target.y))
            return false;
    }
    if (effect_happens) {
        if (champion_impact.attack &&
            champion_add_pending_damage(cell, champion_impact.attack, WOUND_HEAD_AND_TORSO, champion_impact.type) &&
            champion_impact.poison && random_bit())
            champion_poison(cell, champion_impact.poison);
        if (!hit.is_explosion && !flask_explodes && thing != EXPLOSION_THING(EXPLOSION_POISON_BOLT)) {
            sound_request_play(thing_type == THING_WEAPON ? SOUND_METALLIC_THUD : SOUND_WOODEN_THUD, at,
                               SOUND_MODE_AFTER_TICK, 0);
        } else {
            site.cell = cell;
            create_impact_explosion(thing, projectile, flask, site, outcome);
        }
    }
    if (flask_explodes) {
        rec_thing_set_free(thing);
        rec_projectile_set_slot(projectile, flask.explosion);
    }
    map_unlink_thing_from_list(projectile, 0, at.x, at.y);
    projectile_delete(projectile, hit.possessing_group, at.x, at.y);
    return true;
}

ImpactCount projectile_get_impact_count(int16_t impact_type, int16_t x, int16_t y, int16_t cell)
{
    ImpactCount result = {0, OUTCOME_NO_CREATURE_KILLED};
    ImpactSite site = {
        .type = impact_type, .at = {x, y},
             .target = {x, y},
             .cell = cell
    };
    do {
        uint16_t t = map_get_square_first_thing(x, y);
        while (t != THING_ENDOFLIST && !(THING_TYPE(t) == THING_PROJECTILE && THING_CELL(t) == cell &&
                                         has_impact_occurred(site, t, &result.outcome)))
            t = rec_thing_next(t);
        if (t == THING_ENDOFLIST)
            return result;
        projectile_delete_event(t);
        result.count++;
    } while (impact_type != IMPACT_CREATURE || result.outcome != OUTCOME_ALL_CREATURES_KILLED);
    return result;
}

/* An impact of the projectile when the caller needs no damage outcome. */
static bool impact_without_outcome(ImpactSite site, uint16_t projectile)
{
    DamageOutcome outcome;
    return has_impact_occurred(site, projectile, &outcome);
}

/* The projectile hits the party or a group on its square, or else loses the energy of one step; true when it ends. */
static bool ends_on_square(uint16_t projectile, Location at, uint16_t cell, uint16_t step_energy)
{
    if (map_is_party_on(at) && impact_without_outcome((ImpactSite){IMPACT_PARTY, at, at, cell}, projectile))
        return true;
    if (map_find_thing(at, THING_GROUP) != THING_ENDOFLIST &&
        impact_without_outcome((ImpactSite){IMPACT_CREATURE, at, at, cell}, projectile))
        return true;
    if (rec_projectile_energy(projectile) <= step_energy) {
        map_unlink_thing_from_list(projectile, 0, at.x, at.y);
        projectile_delete(projectile, THING_NONE, at.x, at.y);
        return true;
    }
    rec_projectile_set_energy(projectile, rec_projectile_energy(projectile) - step_energy);
    rec_projectile_set_attack(projectile, rec_projectile_attack(projectile) < step_energy
                                              ? 0
                                              : rec_projectile_attack(projectile) - step_energy);
    return false;
}

/* A wall, a closed fake wall, and stairs entered from stairs stop a projectile that enters the square. */
static bool is_solid_square(uint8_t square, Location from)
{
    int16_t type = rec_square_type(square);
    return type == SQUARE_WALL || (type == SQUARE_FAKE_WALL && !(square & (FAKE_WALL_OPEN | FAKE_WALL_IMAGINARY))) ||
           (type == SQUARE_STAIRS &&
            rec_square_type(rec_square_byte(g_current_map_index, from.x, from.y)) == SQUARE_STAIRS);
}

void projectile_process_move_event(TimelineEvent *event)
{
    TimelineEvent next = *event;
    uint16_t projectile = next.b;
    int16_t x = projectile_event_x(&next);
    int16_t y = projectile_event_y(&next);
    uint16_t step_energy = projectile_event_step_energy(&next);
    uint16_t cell = THING_CELL(projectile);
    Location at = {x, y};
    if (next.type == EVENT_MOVE_PROJECTILE_IGNORE_IMPACTS)
        next.type = EVENT_MOVE_PROJECTILE;
    else if (ends_on_square(projectile, at, cell, step_energy))
        return;
    uint16_t direction = projectile_event_direction(&next);
    bool leaves_square = cell == direction || cell == direction_right(direction);
    Location to = {x, y};
    if (leaves_square) {
        map_step(direction, 1, 0, &to.x, &to.y);
        uint8_t square = map_get_square(to.x, to.y);
        if (is_solid_square(square, at) &&
            impact_without_outcome((ImpactSite){rec_square_type(square), at, at, cell}, projectile))
            return;
    }
    uint16_t new_cell = (cell & 1) == (direction & 1) ? direction_left(cell) : direction_right(cell);
    uint16_t moved = THING_WITH_CELL(projectile, new_cell);
    if (!leaves_square) {
        if (rec_square_type(map_get_square(x, y)) == SQUARE_DOOR &&
            impact_without_outcome((ImpactSite){SQUARE_DOOR, at, at, new_cell}, projectile))
            return;
        map_unlink_thing_from_list(moved, 0, x, y);
        map_link_thing_to_list(moved, 0, x, y);
    } else {
        MoveDestination destination;
        move_get_move_result(&(Move){.thing = moved, .from.x = x, .from.y = y, .to = to}, &destination);
        next.c = projectile_event_c(destination.x, destination.y, destination.direction, step_energy);
        moved = THING_WITH_CELL(projectile, destination.cell);
        next.map_time = EVENT_MAP_TIME(destination.map, next.map_time & EVENT_TIME_MASK);
    }
    next.map_time +=
        g_current_map_index == g_party_map_index ? PROJECTILE_STEP_TICKS_PARTY_MAP : PROJECTILE_STEP_TICKS_OTHER_MAP;
    next.b = moved;
    rec_projectile_set_event_index(projectile, timeline_add_event(&next));
}

/* Harm non-material: a materializer is hurt only while it attacks (material); other non-material creatures always. */
static void harm_non_material(uint16_t group, int16_t x, int16_t y, int16_t damage)
{
    if (rec_group_creature_type(group) != CREATURE_MATERIALIZER || g_current_map_index != g_party_map_index) {
        group_damage_all_creatures(group, x, y, damage);
        return;
    }
    for (int16_t i = rec_group_last_creature(group); i >= 0; i--) {
        if (!(group_get_active(group)->aspect[i] & ASPECT_ATTACKING))
            continue;
        uint16_t spread = random16();
        uint16_t extra = random_2bits();
        int16_t eighth = damage >> 3;
        group_damage_creature(group, i, (Location){x, y}, extra + (damage - eighth) + spread % (eighth * 2 + 1));
    }
}

void explosion_process_step_event(TimelineEvent *event)
{
    uint16_t explosion = event->c;
    int16_t x = event_square_x(event);
    int16_t y = event_square_y(event);
    uint8_t square = rec_square_byte(g_current_map_index, x, y);
    uint16_t group = map_find_thing((Location){x, y}, THING_GROUP);
    uint16_t type = rec_explosion_type(explosion);
    uint16_t attack = rec_explosion_attack(explosion);
    int16_t damage = type == EXPLOSION_POISON_CLOUD
                         ? max16(1, min16(attack >> 5, POISON_CLOUD_MAX_DAMAGE) + random_bit())
                         : burst_damage(attack);
    bool breaks_door = false;
    switch (type) {
    case EXPLOSION_POISON_CLOUD:
        if (map_is_party_on((Location){x, y})) {
            champion_damage_all(damage, 0, ATTACK_RAW);
        } else if (group != THING_ENDOFLIST) {
            damage = group_get_poison_attack(rec_group_creature_type(group), damage);
            if (damage && group_damage_all_creatures(group, x, y, damage) != OUTCOME_ALL_CREATURES_KILLED &&
                damage > POISON_REACTION_MIN_DAMAGE)
                group_process_reaction_event((Location){x, y}, REACTION_DANGER_ON_SQUARE);
        }
        if (attack > POISON_CLOUD_MIN_ATTACK) {
            rec_explosion_set_attack(explosion, attack - POISON_CLOUD_FADE);
            add_event_next_tick(event);
            return;
        }
        break;
    case EXPLOSION_REBIRTH_STEP_1:
        rec_explosion_set_type(explosion, EXPLOSION_REBIRTH_STEP_2);
        sound_request_play(SOUND_STRONG_EXPLOSION, (Location){x, y}, SOUND_MODE_AFTER_TICK, 0);
        add_event_next_tick(event);
        return;
    case EXPLOSION_SMOKE:
        if (attack >= SMOKE_MIN_ATTACK) {
            rec_explosion_set_attack(explosion, attack - SMOKE_FADE);
            add_event_next_tick(event);
            return;
        }
        break;
    case EXPLOSION_LIGHTNING_BOLT:
        damage >>= 1;
        breaks_door = damage != 0;
        break;
    case EXPLOSION_FIREBALL:
        breaks_door = true;
        break;
    case EXPLOSION_HARM_NON_MATERIAL:
        if (group != THING_ENDOFLIST && (group_info(group)->attributes & CREATURE_NON_MATERIAL))
            harm_non_material(group, x, y, damage);
        break;
    }
    if (breaks_door && rec_square_type(square) == SQUARE_DOOR)
        event_is_door_destroyed((Location){x, y}, damage, true, 0);
    map_unlink_thing_from_list(explosion, 0, x, y);
    rec_thing_set_free(explosion);
}

/* A fluxcage explosion stands on the square (never on a wall or stairs). */
static bool is_fluxcage_on_square(int16_t x, int16_t y)
{
    int16_t type = rec_square_type(map_get_square(x, y));
    if (type == SQUARE_WALL || type == SQUARE_STAIRS)
        return false;
    for (uint16_t t = map_get_square_first_thing(x, y); t != THING_ENDOFLIST; t = rec_thing_next(t))
        if (THING_TYPE(t) == THING_EXPLOSION && rec_explosion_type(t) == EXPLOSION_FLUXCAGE)
            return true;
    return false;
}

/* The group thing of Lord Chaos on the square, or 0. */
static uint16_t lord_chaos_on_square(int16_t x, int16_t y)
{
    uint16_t group = map_find_thing((Location){x, y}, THING_GROUP);
    if (group == THING_ENDOFLIST || rec_group_creature_type(group) != CREATURE_LORD_CHAOS)
        return 0;
    return group;
}

/* The number of sides of the square with a fluxcage. */
static int16_t count_fluxcages_around(Location at)
{
    int16_t cages = 0;
    for (int16_t side = 0; side < FUSE_SIDES; side++)
        cages += is_fluxcage_on_square(at.x + side_step[side].x, at.y + side_step[side].y);
    return cages;
}

/* Lord Chaos beside the new fluxcage, looked for north, west, east, then south, reacts to the danger when he is
   caged on three sides. */
static void frighten_caged_lord_chaos(int16_t x, int16_t y)
{
    static const int16_t search[FUSE_SIDES] = {SIDE_NORTH, SIDE_WEST, SIDE_EAST, SIDE_SOUTH};
    for (int16_t i = 0; i < FUSE_SIDES; i++) {
        Location lord = {x + side_step[search[i]].x, y + side_step[search[i]].y};
        if (!lord_chaos_on_square(lord.x, lord.y))
            continue;
        if (count_fluxcages_around(lord) == CAGED_SIDES_DANGER)
            group_process_reaction_event(lord, REACTION_DANGER_ON_SQUARE);
        return;
    }
}

void projectile_fluxcage_action(int16_t x, int16_t y)
{
    int16_t type = rec_square_type(map_get_square(x, y));
    if (type == SQUARE_WALL || type == SQUARE_STAIRS)
        return;
    uint16_t fluxcage = discard_get_unused_thing(THING_EXPLOSION);
    if (fluxcage == THING_NONE)
        return;
    map_link_thing_to_list(fluxcage, 0, x, y);
    rec_explosion_set_type(fluxcage, EXPLOSION_FLUXCAGE);
    TimelineEvent event = {
        .map_time = EVENT_MAP_TIME(g_current_map_index, g_game_time + FLUXCAGE_LIFETIME),
        .type = EVENT_REMOVE_FLUXCAGE,
        .b = event_square(x, y),
        .c = fluxcage,
    };
    timeline_add_event(&event);
    frighten_caged_lord_chaos(x, y);
}

void projectile_fuse_action(int16_t x, int16_t y)
{
    /* unsigned: a negative x or y is outside the map too */
    if ((uint16_t)x >= (uint16_t)g_current_map_width || (uint16_t)y >= (uint16_t)g_current_map_height)
        return;
    explosion_create(EXPLOSION_THING(EXPLOSION_HARM_NON_MATERIAL), FUSE_ACTION_ATTACK, (Location){x, y},
                     (Location){x, y}, CELL_CENTERED);
    uint16_t lord_chaos = lord_chaos_on_square(x, y);
    if (!lord_chaos)
        return;
    int16_t cages[FUSE_SIDES];
    uint16_t count = 0;
    for (int16_t side = 0; side < FUSE_SIDES; side++) {
        cages[side] = is_fluxcage_on_square(x + side_step[side].x, y + side_step[side].y);
        count += cages[side];
    }
    int16_t escape_x, escape_y;
    do {
        if (count >= FUSE_SIDES) {
            g_fuse_sequence_requested = true;
            return;
        }
        count++;
        uint16_t side = random_2bits();
        escape_x = x;
        escape_y = y;
        for (int16_t tries = FUSE_SIDES; tries; tries--, side = direction_right(side)) {
            if (cages[side])
                continue;
            cages[side] = 1;
            escape_x = x + side_step[side].x;
            escape_y = y + side_step[side].y;
            break;
        }
    } while (!map_is_square_open(escape_x, escape_y));
    if (move_get_move_result(&(Move){.thing = lord_chaos, .from.x = x, .from.y = y, .to.x = escape_x, .to.y = escape_y},
                             NULL) == MOVE_RESULT_DONE)
        group_start_wandering(escape_x, escape_y);
}

/* Marks each cell of the party (thing THING_NONE) or of the creatures of a group with its cell index; the other
   cells keep -1. Returns false for a group without health. */
static bool mark_occupied_cells(uint16_t thing, int16_t occupied[CELL_COUNT])
{
    if (thing == THING_NONE) {
        for (int16_t cell = 0; cell < CELL_COUNT; cell++)
            if (champion_get_index_in_cell(cell) >= 0)
                occupied[cell] = cell;
        return true;
    }
    uint16_t health = 0;
    for (int16_t cell = 0; cell < CELL_COUNT; cell++) {
        health |= rec_group_health(thing, cell);
        if (group_get_creature_in_cell(thing, cell) >= 0)
            occupied[cell] = cell;
    }
    return health != 0;
}

/* The projectiles on the square hit the occupants of their cells until none hits; true when all creatures die. */
static bool kills_all_on_square(int16_t impact_type, Location at, Location source, const int16_t occupied[CELL_COUNT])
{
    DamageOutcome outcome = OUTCOME_NO_CREATURE_KILLED;
    bool hit;
    do {
        hit = false;
        for (uint16_t t = map_get_square_first_thing(at.x, at.y); t != THING_ENDOFLIST; t = rec_thing_next(t)) {
            int16_t target = occupied[THING_CELL(t)];
            if (THING_TYPE(t) != THING_PROJECTILE ||
                g_timeline.events[rec_projectile_event_index(t)].type == EVENT_MOVE_PROJECTILE_IGNORE_IMPACTS ||
                target < 0 || !has_impact_occurred((ImpactSite){impact_type, at, source, target}, t, &outcome))
                continue;
            projectile_delete_event(t);
            if (outcome == OUTCOME_ALL_CREATURES_KILLED)
                return true;
            hit = true;
            break;
        }
    } while (hit);
    return false;
}

bool projectile_is_killed_by_impact(int16_t src_x, int16_t src_y, int16_t dst_x, int16_t dst_y, uint16_t thing)
{
    int16_t occupied[CELL_COUNT] = {-1, -1, -1, -1};
    int16_t crossed[CELL_COUNT] = {-1, -1, -1, -1};
    int16_t impact_type = thing == THING_NONE ? IMPACT_PARTY : IMPACT_CREATURE;
    if (!mark_occupied_cells(thing, occupied))
        return false;
    bool test_destination = false;
    if (dst_x >= 0 && group_get_square_distance(src_x, src_y, dst_x, dst_y) == 1) {
        uint16_t primary = group_get_directions_to((Location){src_x, src_y}, (Location){dst_x, dst_y}).primary;
        uint16_t next = direction_right(primary);
        crossed[direction_left(primary)] = occupied[primary];
        crossed[direction_right(next)] = occupied[next];
        test_destination = occupied[primary] >= 0 || occupied[next] >= 0;
        if (occupied[primary] < 0)
            occupied[primary] = occupied[direction_left(primary)];
        if (occupied[next] < 0)
            occupied[next] = occupied[direction_right(next)];
    }
    Location source = {src_x, src_y};
    if (kills_all_on_square(impact_type, source, source, occupied))
        return true;
    return test_destination && kills_all_on_square(impact_type, (Location){dst_x, dst_y}, source, crossed);
}

/* The first object (or group) in the launch cell or the cell beside it. */
static uint16_t find_cell_object(int16_t x, int16_t y, int16_t cell)
{
    /* Bug fix: the original scans until 0xffff and reads past the end of the list. */
    for (uint16_t t = map_get_square_first_thing(x, y); t != THING_ENDOFLIST; t = rec_thing_next(t))
        if (THING_TYPE(t) >= THING_GROUP && (THING_CELL(t) == cell || THING_CELL(t) == direction_right(cell)))
            return t;
    return THING_ENDOFLIST;
}

void projectile_trigger_launcher(uint16_t sensor, const TimelineEvent *event)
{
    int16_t x = event_square_x(event);
    int16_t y = event_square_y(event);
    uint16_t direction = event_cell(event);
    uint16_t cell = direction_back(direction);
    uint16_t type = rec_sensor_type(sensor);
    uint16_t data = rec_sensor_data(sensor);
    bool single = type == SENSOR_WALL_LAUNCHER_OBJECT || type == SENSOR_WALL_LAUNCHER_EXPLOSION ||
                  type == SENSOR_WALL_LAUNCHER_SQUARE_OBJECT;
    uint16_t first, second = THING_NONE;
    if (type == SENSOR_WALL_LAUNCHER_EXPLOSION || type == SENSOR_WALL_LAUNCHER_TWO_EXPLOSIONS) {
        second = data - LAUNCHER_EXPLOSION_DATA_BASE;
        first = second;
    } else if (type == SENSOR_WALL_LAUNCHER_SQUARE_OBJECT || type == SENSOR_WALL_LAUNCHER_TWO_SQUARE_OBJECTS) {
        first = find_cell_object(x, y, direction);
        if (first == THING_ENDOFLIST)
            return;
        map_unlink_thing_from_list(first, 0, x, y);
        if (!single) {
            second = find_cell_object(x, y, direction);
            if (second == THING_ENDOFLIST)
                single = true;
            else
                map_unlink_thing_from_list(second, 0, x, y);
        }
    } else {
        first = projectile_get_launch_object(data);
        if (first == THING_NONE)
            return;
        if (!single) {
            second = projectile_get_launch_object(data);
            if (second == THING_NONE)
                single = true;
        }
    }
    if (single)
        cell = NORMALIZE(cell + random_bit());
    int16_t target_x = x;
    int16_t target_y = y;
    map_step(direction, 1, 0, &target_x, &target_y);
    uint8_t kinetic_energy = rec_sensor_kinetic_energy(sensor);
    uint8_t step_energy = rec_sensor_step_energy(sensor);
    ProjectileLaunch launch = {
        .thing = first,
        .at = {target_x, target_y},
        .cell = cell,
        .direction = direction,
        .kinetic_energy = kinetic_energy,
        .attack = LAUNCHER_ATTACK,
        .step_energy = step_energy,
        .from_launcher = true,
    };
    projectile_create(&launch);
    if (!single) {
        launch.thing = second;
        launch.cell = direction_right(cell);
        projectile_create(&launch);
    }
}

uint16_t projectile_get_launch_object(int16_t object_info_index)
{
    if (object_info_index >= LAUNCHER_INFO_TORCH_FIRST && object_info_index <= LAUNCHER_INFO_TORCH_LAST)
        object_info_index = LAUNCHER_INFO_TORCH_FIRST;
    uint16_t thing_type = THING_WEAPON, object_type;
    switch (object_info_index) {
    case LAUNCHER_INFO_TORCH_FIRST:
        object_type = WEAPON_TORCH;
        break;
    case LAUNCHER_INFO_DAGGER:
        object_type = WEAPON_DAGGER;
        break;
    case LAUNCHER_INFO_ARROW:
        object_type = WEAPON_ARROW;
        break;
    case LAUNCHER_INFO_SLAYER:
        object_type = WEAPON_SLAYER;
        break;
    case LAUNCHER_INFO_ROCK:
        object_type = WEAPON_ROCK;
        break;
    case LAUNCHER_INFO_POISON_DART:
        object_type = WEAPON_POISON_DART;
        break;
    case LAUNCHER_INFO_THROWING_STAR:
        object_type = WEAPON_THROWING_STAR;
        break;
    case LAUNCHER_INFO_BOULDER:
        object_type = JUNK_BOULDER;
        thing_type = THING_JUNK;
        break;
    default:
        return THING_NONE;
    }
    uint16_t thing = discard_get_unused_thing(thing_type);
    if (thing == THING_NONE)
        return THING_NONE;
    /* The original also fills the charges of a lit torch; a new record is never lit. */
    rec_object_set_type(thing, object_type);
    return thing;
}

void projectile_shoot_from_champion(int16_t champion_index, uint16_t thing, int16_t kinetic_energy, int16_t attack,
                                    uint16_t step_energy)
{
    const Champion *champion = &g_champions[champion_index];
    uint16_t direction = champion->direction;
    uint16_t cell = direction_front_cell(direction, champion->cell);
    projectile_create(&(ProjectileLaunch){
        .thing = thing,
        .at = {g_party_map_x, g_party_map_y},
        .cell = cell,
        .direction = direction,
        .kinetic_energy = kinetic_energy,
        .attack = attack,
        .step_energy = step_energy
    });
    g_projectile_disabled_movement_ticks = SHOT_DISABLED_MOVEMENT_TICKS;
    g_last_projectile_disabled_movement_direction = direction;
}
