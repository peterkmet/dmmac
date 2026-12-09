/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "anim.h"
#include "bytes.h"
#include "file.h"
#include "graphics.h"
#include "os.h"
#include "sound.h"
#include "audio.h"
#include "command.h"
#include "frame.h"
#include "music.h"
#include "ui.h"
#include "video.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG(a, b) ((a) << 8 | (b))

/* Animation chunks, samples and the music of the CSB ending. */
#define CHUNK_HEADER            6 /* tag, payload length, parameter */
#define CHUNK_LENGTH            2
#define CHUNK_PARAMETER         4
#define MAX_SAMPLES             32
#define MAX_LOOP_DEPTH          16
#define ANIMATION_SAMPLE_PERIOD 650 /* Paula period of every animation sample */
#define SAMPLE_VOLUME_SHIFT     2   /* volume = (byte + 1) >> 2 */
#define PALETTE_COUNT_BYTES     2   /* PL: entry count word before the entries */
#define PALETTE_ENTRY_BYTES     4   /* color index, red, green, blue: 4 bits each */
#define SAMPLE_VOLUME_BYTES     2   /* SO: left and right volume bytes after the chunk header */
#define MAX_MUSIC               32
#define MUSIC_PERIOD            328 /* the sample period of every music segment of the CSB disk B player */
#define MUSIC_VOLUME            30
#define MUSIC_PASSES            6 /* the sequence plays 6 times, then the music ends */
#define MUSIC_FADE_FRAMES       3 /* the volume goes down by 1 every 3 ticks */

/* Bytes of a PL color entry. */
#define ENTRY_INDEX 0
#define ENTRY_RED   1
#define ENTRY_GREEN 2
#define ENTRY_BLUE  3

/* Animation bytes: a 4-bit color component, the end of the music sequence, the sign of an item count. */
#define COLOR_NIBBLE       0x0f
#define MUSIC_SEQUENCE_END 0xff
#define MUSIC_NEGATIVE_BIT 0x80 /* high byte of a negative item count */

/* Chunk tags that the player runs. The other tags (AN, DO, P8, music, sample files) do nothing for ENDA.DAT and TITL.DAT. */
#define TAG_BREAK       (TAG('B', 'R'))
#define TAG_PALETTE     (TAG('P', 'L'))
#define TAG_FULL_FRAME  (TAG('E', 'N'))
#define TAG_DELTA_FRAME (TAG('D', 'L'))
#define TAG_SAMPLE      (TAG('S', 'D'))
#define TAG_PLAY_SAMPLE (TAG('S', 'O'))
#define TAG_LOOP        (TAG('F', 'O'))
#define TAG_LOOP_NEXT   (TAG('N', 'E'))
#define TAG_LOOP_BACK   (TAG('B', 'N'))
#define TAG_SAMPLE_FILE (TAG('S', 'F'))
#define TAG_MUSIC_FILE  (TAG('M', 'F'))
#define TAG_MUSIC       (TAG('M', 'I'))

typedef struct {
    size_t start;  /* first chunk of the loop body */
    int16_t count; /* passes left after this one */
} Loop;

static uint8_t *chunk_file;
static size_t chunk_file_size, chunk_offset; /* chunk_offset: offset of the next chunk */
static const uint8_t *samples[MAX_SAMPLES];
static uint16_t sample_sizes[MAX_SAMPLES];
static int sample_count, loop_depth;
static bool palette_changed;
static bool input_stops;  /* BR allows a stop by a key or a click */
static bool stop_at_once; /* a stop does not wait for the rest of the shown frame */
static Loop loops[MAX_LOOP_DEPTH];
static uint16_t colors[PALETTE_COLORS];
static char directory[PATH_SIZE]; /* the folder of the animation file: SF and MF names are relative to it */
static uint8_t *loaded[MAX_SAMPLES + MAX_MUSIC]; /* the files of SF and MF */
static size_t music_sizes[MAX_MUSIC];
static const uint8_t *music[MAX_MUSIC];
static int loaded_count, music_count;
static bool music_started;

/* Offset of the chunk after the chunk at offset at. */
static size_t next_chunk(size_t at)
{
    return at < chunk_file_size ? at + CHUNK_HEADER + be16(chunk_file + at + CHUNK_LENGTH) : chunk_file_size;
}

void anim_close(void)
{
    audio_stop_all(); /* the samples and the music stop with the animation */
    music_stop();
    free(chunk_file);
    chunk_file = NULL;
    chunk_file_size = 0;
    chunk_offset = 0;
    while (loaded_count)
        free(loaded[--loaded_count]);
    music_count = 0;
    music_started = false;
}

typedef struct {
    const char *wanted;
    char match[PATH_SIZE]; /* the first name in the folder that equals wanted without case, or empty */
} NameSearch;

/* Keeps the first folder entry whose name equals the wanted name without case. */
static void keep_first_match(const char *name, void *data)
{
    NameSearch *search = data;
    if (!search->match[0] && !file_compare_names(name, search->wanted))
        snprintf(search->match, sizeof search->match, "%s", name);
}

/* Reads the file name relative to the animation folder. AmigaDOS ignores the case of the names. */
static uint8_t *read_file_any_case(const char *name, size_t *len)
{
    char path[PATH_SIZE], part[PATH_SIZE];
    snprintf(path, sizeof path, "%s", directory);
    for (const char *p = name; *p;) {
        size_t n = strcspn(p, "/");
        snprintf(part, sizeof part, "%.*s", (int)n, p);
        NameSearch search = {part, ""};
        os_list_folder(path, keep_first_match, &search);
        size_t used = strlen(path);
        if (snprintf(path + used, sizeof path - used, "/%s", search.match[0] ? search.match : part) >=
            (int)(sizeof path - used))
            return NULL;
        p += n + (p[n] == '/');
    }
    return file_read(path, len);
}

/* SF and MF: the file named by the payload, kept until anim_close. NULL when it cannot be read. */
static uint8_t *load_named_file(const uint8_t *payload, uint16_t length, size_t *size)
{
    char name[PATH_SIZE];
    snprintf(name, sizeof name, "%.*s", (int)length, (const char *)payload);
    *size = 0;
    if (loaded_count >= ARRAY_COUNT(loaded))
        return NULL;
    uint8_t *data = read_file_any_case(name, size);
    if (data)
        loaded[loaded_count++] = data;
    return data;
}

/* MI: the music file is a count n, two copies of a table of n item sizes, then the items. Item 0 is a
   sequence of item numbers that ends with 0xff; the other items are samples (length word, data). */
static void play_music(uint16_t number)
{
    if (number < 1 || number > music_count || !music[number - 1])
        return;
    const uint8_t *song = music[number - 1];
    size_t size = music_sizes[number - 1];
    if (size < 2 || song[0] & MUSIC_NEGATIVE_BIT)
        return;
    uint16_t n = be16(song);
    size_t items = 2 + 4 * (size_t)n, offsets[UINT8_MAX + 1];
    if (!n || n > UINT8_MAX || items > size || be16(song + 2) != be16(song + 2 + 2 * n))
        return;
    for (uint16_t i = 0, at = 0; i < n; i++) {
        offsets[i] = items + at;
        at += be16(song + 2 + 2 * (n + i));
    }
    MusicSegment segments[AUDIO_MUSIC_SEGMENTS];
    int sequence_length = 0;
    int count = 0;
    /* NOLINTNEXTLINE(clang-analyzer-core.UndefinedBinaryOperatorResult): n >= 1, so the loop above sets offsets[0] */
    while (offsets[0] + sequence_length < size && song[offsets[0] + sequence_length] != MUSIC_SEQUENCE_END)
        sequence_length++;
    for (int i = 0; sequence_length && i < MUSIC_PASSES * sequence_length && count < AUDIO_MUSIC_SEGMENTS; i++) {
        uint8_t item = song[offsets[0] + i % sequence_length];
        if (item >= n || offsets[item] + SOUND_SAMPLE_HEADER > size ||
            be16(song + offsets[item]) > size - offsets[item] - SOUND_SAMPLE_HEADER)
            continue;
        segments[count++] =
            (MusicSegment){(const int8_t *)song + offsets[item] + SOUND_SAMPLE_HEADER, be16(song + offsets[item])};
    }
    audio_music_play(segments, count, MUSIC_PERIOD, MUSIC_VOLUME);
    music_started = true;
}

bool anim_open(const char *path)
{
    anim_close();
    const char *slash = strrchr(path, '/');
    snprintf(directory, sizeof directory, "%.*s", slash ? (int)(slash - path) : 1, slash ? path : ".");
    chunk_file = file_read(path, &chunk_file_size);
    if (!chunk_file)
        return false;
    size_t at = 0;
    while (at + CHUNK_HEADER <= chunk_file_size)
        at = next_chunk(at);
    if (at != chunk_file_size) {
        anim_close();
        return false;
    }
    sample_count = 0;
    loop_depth = 0;
    palette_changed = false;
    input_stops = false;
    memset(colors, 0, sizeof colors);
    return true;
}

/* PL: color entries for the next frame. */
static void set_colors(const uint8_t *payload, uint16_t length)
{
    uint16_t count = length >= PALETTE_COUNT_BYTES ? be16(payload) : 0;
    for (uint16_t i = 0; i < count && PALETTE_COUNT_BYTES + (i + 1) * PALETTE_ENTRY_BYTES <= length; i++) {
        const uint8_t *e = payload + PALETTE_COUNT_BYTES + i * PALETTE_ENTRY_BYTES;
        if (e[ENTRY_INDEX] < PALETTE_COLORS)
            colors[e[ENTRY_INDEX]] = video_amiga_color(e[ENTRY_RED] & COLOR_NIBBLE, e[ENTRY_GREEN] & COLOR_NIBBLE,
                                                       e[ENTRY_BLUE] & COLOR_NIBBLE);
    }
    palette_changed = true;
}

/* SO: plays SD sample number (1-based). The two bytes after the chunk header are the volumes, also
   when the chunk has no payload (as the original). */
static void play_sample(size_t at, uint16_t number)
{
    if (number < 1 || number > sample_count || !samples[number - 1] ||
        at + CHUNK_HEADER + SAMPLE_VOLUME_BYTES > chunk_file_size)
        return;
    const uint8_t *s = samples[number - 1];
    uint16_t length = be16(s);
    if (length > sample_sizes[number - 1] - SOUND_SAMPLE_HEADER)
        return;
    uint8_t volumes[SAMPLE_VOLUME_BYTES] = {(uint8_t)((chunk_file[at + CHUNK_HEADER] + 1) >> SAMPLE_VOLUME_SHIFT),
                                            (uint8_t)((chunk_file[at + CHUNK_HEADER + 1] + 1) >> SAMPLE_VOLUME_SHIFT)};
    audio_play_data((const int8_t *)s + SOUND_SAMPLE_HEADER, length, ANIMATION_SAMPLE_PERIOD, volumes);
}

/* FO, NE, and BN: the start of a loop of parameter passes, the end of a pass, and the jump back to the loop body. */
static void loop_chunk(uint16_t tag, uint16_t parameter)
{
    switch (tag) {
    case TAG_LOOP: /* the chunk after FO runs once, the loop body starts after it */
        if (loop_depth < MAX_LOOP_DEPTH)
            loops[loop_depth++] = (Loop){next_chunk(chunk_offset), parameter - 1};
        break;
    case TAG_LOOP_NEXT: /* the last pass skips the two chunks after NE: the end-of-pass chunk and BN */
        if (loop_depth && loops[loop_depth - 1].count-- == 0) {
            loop_depth--;
            chunk_offset = next_chunk(next_chunk(chunk_offset));
        }
        break;
    case TAG_LOOP_BACK:
        if (loop_depth)
            chunk_offset = loops[loop_depth - 1].start;
        break;
    }
}

/* A sample in a file of its own, numbered with the SD samples; a missing file keeps its number. */
static void add_sample_file(const uint8_t *name, uint16_t length)
{
    size_t size;
    const uint8_t *data = load_named_file(name, length, &size);
    if (sample_count < MAX_SAMPLES) {
        samples[sample_count] = data;
        sample_sizes[sample_count++] = size < UINT16_MAX ? size : UINT16_MAX;
    }
}

int16_t anim_next_frame(void)
{
    while (chunk_offset < chunk_file_size) {
        const uint8_t *chunk = chunk_file + chunk_offset;
        const uint8_t *payload = chunk + CHUNK_HEADER;
        uint16_t length = be16(chunk + CHUNK_LENGTH);
        uint16_t parameter = be16(chunk + CHUNK_PARAMETER);
        size_t chunk_start = chunk_offset;
        chunk_offset = next_chunk(chunk_start);
        switch (be16(chunk)) {
        case TAG_PALETTE:
            set_colors(payload, length);
            break;
        case TAG_BREAK:
            input_stops = parameter != 0;
            break;
        case TAG_SAMPLE:
            if (sample_count < MAX_SAMPLES && length >= SOUND_SAMPLE_HEADER) {
                samples[sample_count] = payload;
                sample_sizes[sample_count++] = length;
            }
            break;
        case TAG_PLAY_SAMPLE:
            play_sample(chunk_start, parameter);
            break;
        case TAG_SAMPLE_FILE:
            add_sample_file(payload, length);
            break;
        case TAG_MUSIC_FILE:
            if (music_count < MAX_MUSIC) {
                music[music_count] = load_named_file(payload, length, &music_sizes[music_count]);
                music_count++;
            }
            break;
        case TAG_MUSIC:
            play_music(parameter);
            break;
        case TAG_LOOP:
        case TAG_LOOP_NEXT:
        case TAG_LOOP_BACK:
            loop_chunk(be16(chunk), parameter);
            break;
        case TAG_FULL_FRAME:
        case TAG_DELTA_FRAME: { /* a delta frame skips the unchanged pixels */
            Bitmap screen = video_get_screen();
            gfx_expand_over(payload, length, &screen);
            if (palette_changed)
                ui_set_screen_palette(colors);
            palette_changed = false;
            return parameter;
        }
        }
    }
    return ANIM_END;
}

bool anim_play(const char *path)
{
    if (!anim_open(path))
        return false;
    memset(g_screen.px, 0, sizeof g_screen.px);
    ui_set_screen_palette(colors);
    bool running = true;
    command_discard_all_input();
    g_input_received = false;
    /* a stop keeps the shown frame for its delay, as the original */
    for (int16_t delay; running && (delay = anim_next_frame()) != ANIM_END;) {
        while (delay-- > 0) {
            running = frame_wait();
            if (!running || (stop_at_once && input_stops && g_input_received))
                break;
        }
        if (input_stops && g_input_received)
            running = false;
    }
    /* the music fades out at the end and after a stop */
    for (int volume = MUSIC_VOLUME - 1; music_started && volume > 0 && !g_quit_requested; volume--) {
        audio_music_set_volume((uint8_t)volume);
        frame_wait_count(MUSIC_FADE_FRAMES);
    }
    anim_close();
    return true;
}

void anim_set_stop_at_once(bool at_once)
{
    stop_at_once = at_once;
}
