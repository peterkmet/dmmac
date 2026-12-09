/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "savefile.h"
#include "adventure.h"
#include "bytes.h"
#include "random.h"
#include <stdlib.h>
#include <string.h>

/* Header byte offsets. */
#define SAVE_HEADER_PAYLOAD_KEY      0x014
#define SAVE_HEADER_CSB_PAYLOAD_KEY  0x03a
#define SAVE_HEADER_PAYLOAD          0x100
#define SAVE_HEADER_HEADER_BYTE      0x12a /* the original writes back the value of the last load; meaning not traced */
#define SAVE_HEADER_PLATFORM         0x12b
#define SAVE_HEADER_DIALOG_CHOICE    0x130
#define SAVE_HEADER_GAME_ID          0x132
#define SAVE_HEADER_KEYS             0x136
#define SAVE_HEADER_CHECKSUMS        0x156
#define SAVE_HEADER_FORMAT           0x176
#define SAVE_HEADER_DUNGEON_ID       0x178
#define SAVE_HEADER_EXTRA            0x17a
/* Header sizes and counts. */
#define SAVE_HEADER_GROUP_BYTES      8
#define SAVE_HEADER_GROUP_COUNT      32
#define SAVE_HEADER_KEY_COUNT        16
#define SAVE_HEADER_CSB_SHIFT        2  /* CSB moves the fields from 0x12a on by 2 bytes */
#define SAVE_HEADER_SAVED_GAME_BYTES 40 /* payload bytes that the CEDT merge copies from the saved game */

/* Save format, platform and header byte values and the dialog choice. */
#define SAVE_FORMAT               3
#define PLATFORM_AMIGA            5 /* save_game writes 5; a load refuses 1 */
#define PLATFORM_REFUSED          1
#define HEADER_BYTE_DEFAULT       1 /* the header byte when no load set it */
#define HEADER_BYTE_NEW_ADVENTURE 2 /* CEDT writes 2 into a new CSB adventure */
#define DIALOG_CHOICE_SAVE        1

/* The offset of a payload field in the header of g_adventure; the DM offset is the argument. */
static int get_header_field_offset(int dm_offset)
{
    return g_adventure == ADVENTURE_CSB ? dm_offset + SAVE_HEADER_CSB_SHIFT : dm_offset;
}
static int payload_key(void)
{
    return g_adventure == ADVENTURE_CSB ? SAVE_HEADER_CSB_PAYLOAD_KEY : SAVE_HEADER_PAYLOAD_KEY;
}

uint16_t savefile_xor_block(uint8_t *bytes, uint16_t key, uint16_t word_count)
{
    uint16_t sum = key;
    for (uint16_t i = word_count; i != 0; i--, bytes += 2) {
        uint16_t old = be16(bytes);
        uint16_t new = old ^ key;
        wr16(bytes, new);
        sum = sum + new + old;
        key = key + i;
    }
    return sum;
}

/* Block sizes as 16-bit values, as the original computes them from the globals block */
static uint16_t block_size(int i, const uint8_t *globals)
{
    switch (i) {
    case SAVE_BLOCK_GLOBALS:
        return SAVE_GLOBALS_BYTES;
    case SAVE_BLOCK_GROUPS:
        return be16(globals + SAVE_GLOBAL_MAX_ACTIVE_GROUP_COUNT) * SAVE_ACTIVE_GROUP_BYTES;
    case SAVE_BLOCK_CHAMPIONS:
        return SAVE_CHAMPIONS_BYTES;
    case SAVE_BLOCK_EVENTS:
        return be16(globals + SAVE_GLOBAL_EVENT_MAX_COUNT) * SAVE_EVENT_BYTES;
    default:
        return be16(globals + SAVE_GLOBAL_EVENT_MAX_COUNT) * 2;
    }
}

/* Sum of the plain payload words; the chain must give this value. */
static uint16_t payload_sum(const uint8_t *h)
{
    uint16_t sum = 0;
    for (int i = SAVE_HEADER_PAYLOAD; i < SAVE_HEADER_BYTES; i += 2)
        sum = sum + be16(h + i);
    return sum;
}

/* The first three words of a random word group mixed with the chain value before the group. */
static uint16_t mix_group(const uint8_t *group, uint16_t acc)
{
    return (uint16_t)((be16(group + 2) ^ (uint16_t)(be16(group) + acc)) - be16(group + 4)); /* 16-bit wraps */
}

/* Chain over the first group_count random word groups. */
static uint16_t compute_header_chain(const uint8_t *h, int group_count)
{
    uint16_t acc = 0;
    for (int g = 0; g < group_count; g++, h += SAVE_HEADER_GROUP_BYTES)
        acc = be16(h + 6) ^ mix_group(h, acc);
    return acc;
}

/* Picks the last word of the last group so that the chain over the 32 groups gives sum. */
static void seal_header_chain(uint8_t *h, uint16_t sum)
{
    uint8_t *last = h + (SAVE_HEADER_GROUP_COUNT - 1) * SAVE_HEADER_GROUP_BYTES;
    wr16(last + 6, sum ^ mix_group(last, compute_header_chain(h, SAVE_HEADER_GROUP_COUNT - 1)));
}

bool savefile_decode(const uint8_t *file, uint32_t size, SaveFile *save)
{
    memset(save, 0, sizeof *save);
    if (!file || size < SAVE_HEADER_BYTES)
        return false;
    save->data = malloc(size);
    if (!save->data)
        return false;
    save->owns_data = true;
    save->header = save->data;
    uint8_t *d = save->header;
    memcpy(d, file, size);
    savefile_xor_block(d + SAVE_HEADER_PAYLOAD, be16(d + payload_key()), SAVE_PAYLOAD_WORDS);
    if (compute_header_chain(d, SAVE_HEADER_GROUP_COUNT) != payload_sum(d) ||
        d[get_header_field_offset(SAVE_HEADER_PLATFORM)] == PLATFORM_REFUSED ||
        be16(d + get_header_field_offset(SAVE_HEADER_FORMAT)) != SAVE_FORMAT)
        goto fail;
    uint32_t pos = SAVE_HEADER_BYTES;
    for (int i = 0; i < SAVE_BLOCKS; i++) {
        uint16_t n = block_size(i, save->block[0]);
        if (size - pos < n)
            goto fail;
        save->block[i] = d + pos;
        save->block_size[i] = n;
        uint16_t sum = savefile_xor_block(d + pos, be16(d + get_header_field_offset(SAVE_HEADER_KEYS) + 2 * i), n >> 1);
        /* DM load_game ignores the champions result; CSB checks it */
        if ((i != SAVE_BLOCK_CHAMPIONS || g_adventure == ADVENTURE_CSB) &&
            sum != be16(d + get_header_field_offset(SAVE_HEADER_CHECKSUMS) + 2 * i))
            goto fail;
        pos += n;
    }
    if (size - pos < SAVE_PORTRAITS_BYTES)
        goto fail;
    save->portraits = d + pos;
    save->dungeon = d + pos + SAVE_PORTRAITS_BYTES;
    save->dungeon_size = size - pos - SAVE_PORTRAITS_BYTES;
    return true;
fail:
    savefile_free(save);
    return false;
}

uint8_t *savefile_encode(const SaveFile *save, uint32_t *out_size)
{
    if (!save->header || !save->portraits || (!save->dungeon && save->dungeon_size))
        return NULL;
    uint32_t total = SAVE_HEADER_BYTES + SAVE_PORTRAITS_BYTES + save->dungeon_size;
    for (int i = 0; i < SAVE_BLOCKS; i++) {
        if (!save->block[i] || save->block_size[i] != block_size(i, save->block[0]))
            return NULL;
        total += save->block_size[i];
    }
    uint8_t *out = malloc(total);
    if (!out)
        return NULL;
    memcpy(out, save->header, SAVE_HEADER_BYTES);
    uint32_t pos = SAVE_HEADER_BYTES;
    for (int i = 0; i < SAVE_BLOCKS; i++) {
        uint16_t n = save->block_size[i];
        memcpy(out + pos, save->block[i], n);
        uint16_t sum =
            savefile_xor_block(out + pos, be16(out + get_header_field_offset(SAVE_HEADER_KEYS) + 2 * i), n >> 1);
        wr16(out + get_header_field_offset(SAVE_HEADER_CHECKSUMS) + 2 * i, sum);
        pos += n;
    }
    seal_header_chain(out, payload_sum(out));
    savefile_xor_block(out + SAVE_HEADER_PAYLOAD, be16(out + payload_key()), SAVE_PAYLOAD_WORDS);
    memcpy(out + pos, save->portraits, SAVE_PORTRAITS_BYTES);
    if (save->dungeon_size)
        memcpy(out + pos + SAVE_PORTRAITS_BYTES, save->dungeon, save->dungeon_size);
    *out_size = total;
    return out;
}

void savefile_free(SaveFile *save)
{
    if (save->owns_data)
        free(save->data);
    memset(save, 0, sizeof *save);
}

/* New random block keys and chain words; the payload fields stay. */
static void randomize_header(uint8_t *h)
{
    for (int i = 0; i < SAVE_HEADER_KEY_COUNT; i++) {
        uint16_t key = random16();
        wr16(h + get_header_field_offset(SAVE_HEADER_KEYS) + 2 * i, key);
    }
    for (int i = 0; i < SAVE_HEADER_GROUP_COUNT * SAVE_HEADER_GROUP_BYTES / 2 - 1; i++) {
        uint16_t word = random16();
        wr16(h + 2 * i, word);
    }
}

void savefile_init_header(uint8_t *h, uint32_t game_id, uint16_t dungeon_id, const uint8_t *extra)
{
    memset(h, 0, SAVE_HEADER_BYTES);
    randomize_header(h);
    h[get_header_field_offset(SAVE_HEADER_HEADER_BYTE)] = HEADER_BYTE_DEFAULT;
    h[get_header_field_offset(SAVE_HEADER_PLATFORM)] = PLATFORM_AMIGA;
    wr16(h + get_header_field_offset(SAVE_HEADER_DIALOG_CHOICE), DIALOG_CHOICE_SAVE);
    wr32(h + get_header_field_offset(SAVE_HEADER_GAME_ID), game_id);
    wr16(h + get_header_field_offset(SAVE_HEADER_FORMAT), SAVE_FORMAT);
    wr16(h + get_header_field_offset(SAVE_HEADER_DUNGEON_ID), dungeon_id);
    if (extra)
        memcpy(h + get_header_field_offset(SAVE_HEADER_EXTRA), extra, savefile_get_extra_size());
}

void savefile_make_adventure_header(uint8_t *h, uint32_t game_id)
{
    memset(h + SAVE_HEADER_PAYLOAD, 0, SAVE_HEADER_SAVED_GAME_BYTES);
    wr32(h + get_header_field_offset(SAVE_HEADER_GAME_ID), game_id + 1);
    wr16(h + get_header_field_offset(SAVE_HEADER_FORMAT), SAVE_FORMAT);
    h[get_header_field_offset(SAVE_HEADER_HEADER_BYTE)] = HEADER_BYTE_NEW_ADVENTURE;
    randomize_header(h);
}

uint32_t savefile_get_game_id(const uint8_t *h)
{
    return be32(h + get_header_field_offset(SAVE_HEADER_GAME_ID));
}
uint16_t savefile_get_dungeon_id(const uint8_t *h)
{
    return be16(h + get_header_field_offset(SAVE_HEADER_DUNGEON_ID));
}
const uint8_t *savefile_get_header_extra(const uint8_t *h)
{
    return h + get_header_field_offset(SAVE_HEADER_EXTRA);
}
uint16_t savefile_get_extra_size(void)
{
    return SAVE_HEADER_BYTES - get_header_field_offset(SAVE_HEADER_EXTRA);
}
