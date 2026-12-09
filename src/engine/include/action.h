/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DM_ENGINE_ACTION_H
#define DM_ENGINE_ACTION_H
/* Prefixes: action_ */

/* Champion actions of the action area (KAOS range 8, MENU.C): docs/rules/champions.md#actions. */

#include "tables.h"
#include <stdbool.h>
#include <stdint.h>

/* Action indices (graphic 699 holds the names). Actions without an entry here only train the skill and add the
   action defense. */
#define ACTION_N            0
#define ACTION_BLOCK        1
#define ACTION_CHOP         2
#define ACTION_BLOW_HORN    4
#define ACTION_FLIP         5
#define ACTION_PUNCH        6
#define ACTION_KICK         7
#define ACTION_WAR_CRY      8
#define ACTION_STAB_DAGGER  9
#define ACTION_CLIMB_DOWN   10
#define ACTION_FREEZE_LIFE  11
#define ACTION_HIT          12
#define ACTION_SWING        13
#define ACTION_STAB_SKILL_5 14
#define ACTION_THRUST       15
#define ACTION_JAB          16
#define ACTION_PARRY        17
#define ACTION_HACK         18
#define ACTION_BERZERK      19
#define ACTION_FIREBALL     20
#define ACTION_DISPELL      21
#define ACTION_CONFUSE      22
#define ACTION_LIGHTNING    23
#define ACTION_DISRUPT      24
#define ACTION_MELEE        25
#define ACTION_INVOKE       27
#define ACTION_SLASH        28
#define ACTION_CLEAVE       29
#define ACTION_BASH         30
#define ACTION_STUN         31
#define ACTION_SHOOT        32
#define ACTION_SPELLSHIELD  33
#define ACTION_FIRESHIELD   34
#define ACTION_FLUXCAGE     35
#define ACTION_HEAL         36
#define ACTION_CALM         37
#define ACTION_LIGHT        38
#define ACTION_WINDOW       39
#define ACTION_SPIT         40
#define ACTION_BRANDISH     41
#define ACTION_THROW        42
#define ACTION_FUSE         43

/* Values of g_session.action_damage other than a damage. */
#define ACTION_DAMAGE_CANT_REACH    (-1)
#define ACTION_DAMAGE_NO_AMMUNITION (-2)

/* Results of action_take_result. */
typedef enum {
    ACTION_RESULT_NONE,
    ACTION_RESULT_DAMAGE, /* the damage is above 0 */
    ACTION_RESULT_CANT_REACH,
    ACTION_RESULT_NO_AMMUNITION,
} ActionResult;

/* The actions of the acting champion's action hand: up to ACTION_LIST_COUNT, ACTION_NONE for an empty line. */
typedef struct {
    uint8_t actions[ACTION_LIST_COUNT];
    uint8_t minimum_skill_levels[ACTION_LIST_COUNT];
    uint16_t count;
} ActionList;
extern ActionList g_action_list;

/* A living champion that may act becomes the acting champion: the actions of the object in its action hand (or of
   the empty hand) form the action list, and its action hand is drawn again. Returns false when it cannot act. */
bool action_set_acting_champion(int16_t champion_index);
/* The result of the last action to show, which is then cleared; a damage goes to out_damage. */
ActionResult action_take_result(int16_t *out_damage);
/* No acting champion, no action list, no action damage, and no redraw request at the start of a game. */
void action_reset(void);

/* Closes the action menu: the action hand and the action area are drawn again. */
void action_clear_acting_champion(void);

/* Runs one action of a champion against the square in front of the champion. After the action the action hand is
   disabled for the action ticks, the champion loses stamina, and the action skill gains experience. A failed
   melee action halves the ticks and the experience. Returns false when the action fails. The function is long: one
   short case for each action of the action table. */
bool action_is_action_performed(int16_t champion_index, int16_t action); /* exported for the tests */
/* Commands 113-115: runs action list entry 0-2 of the acting champion; the action defense applies while the action
   runs, and the action menu closes. Returns true when the action was performed. */
bool action_did_click_trigger_action(int16_t action_list_index);

/* The leader throws the object in the leader hand (a click in the upper dungeon view). */
bool action_is_hand_object_thrown(bool side);

/* Ammunition in the quiver for the launcher in the weapon slot: true when the weapon slot holds a bow and the
   ammunition slot an arrow, or a sling and a sling stone. */
bool action_is_ammo_for_weapon(int16_t champion_index, uint16_t weapon_slot, uint16_t ammunition_slot);
/* After a throw: the next weapon of the quiver goes to the empty slot (quiver line 1 first, then line 2). */
void action_refill_from_quiver(int16_t champion_index, int16_t slot);

#endif
