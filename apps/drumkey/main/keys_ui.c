/* Drum&Key's keys screen, adapted from Keyboard's ui.c, 800x480:

     row 0       transport: PLAY/STOP, REC, BPM - 120 +, MET, DRUM (to the
                 drums screen), MENU
     row 1       sound: VOICE (piano, organ, ...), its STYLE, UNDO, SUS (sustain)
     row 2       OC-, a map of all 7 octaves (tap to jump), OC+, SCALE
     row 3       the loop: length, the bar and beat the speaker is on, notes
     strip       loop progress, as heard
     the rest    25 keys, C to C two octaves up, each with its note name

   Keys are played from the touch task (on_fingers), which sends each note
   to the audio task at once; this task only draws. A key lights in the
   voice's color under a finger, and in blue while the loop plays it, at
   the moment the speaker does. With a scale picked (SCALE), its keys are
   marked and the others are dim and, unless set to play too, silent. */

#include "dk_ui.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "dk_audio.h"
#include "cyd_display.h"
#include "music_out.h"
#include "synth.h"
#include "tone_editor.h"

/* Screen lines are cut to the display's width on purpose. */
#pragma GCC diagnostic ignored "-Wformat-truncation"

_Static_assert(CYD_LCD_WIDTH == 800 && CYD_TEXT_ROWS == 12,
               "Keyboard is laid out for the 800x480 Waveshare S3 board");

#define FW CYD_FONT_WIDTH
#define FH CYD_FONT_HEIGHT
#define COLUMNS CYD_TEXT_COLUMNS

#define KEYS 25 /* two octaves, C to C */
#define WHITE_KEYS 15
#define LOOP_ROW 3
#define PROGRESS_TOP (4 * FH)
#define PROGRESS_HEIGHT 6
#define KEYS_TOP (PROGRESS_TOP + PROGRESS_HEIGHT + 4)
#define KEYS_HEIGHT (CYD_LCD_HEIGHT - KEYS_TOP)
#define BLACK_WIDTH 34
#define BLACK_HEIGHT (KEYS_HEIGHT * 3 / 5)

/* The keys show two octaves of seven, C1 to C8, as on an 88-key piano
   (which starts three notes lower, at A0). */
#define LOWEST_NOTE 24  /* C1 */
#define HIGHEST_NOTE 108 /* C8 */
#define LOWEST_BASE LOWEST_NOTE
#define HIGHEST_BASE (HIGHEST_NOTE - 24) /* C6, so the top key is C8 */
#define DEFAULT_BASE 48 /* C3 to C5 */

/* The octave map in row 2: every white key of C1-C8 eight pixels wide. */
#define MAP_WHITES 50 /* 7 octaves of 7, and the top C */
#define MAP_KEY_WIDTH 8
#define MAP_X 100
#define MAP_Y (2 * FH + 3)
#define MAP_HEIGHT (FH - 12)
#define MAP_BLACK_WIDTH 5
#define MAP_BLACK_HEIGHT (MAP_HEIGHT * 3 / 5)
#define MAP_IN_VIEW 1 /* map key states */
#define MAP_LIVE 2
#define MAP_LOOP 4
#define MAP_NOT_DRAWN 0xFF

#define REFRESH_MS 10
#define LONG_PRESS_MS 450
#define TEMPO_SAVE_MS 2000
#define MAX_FINGER_IDS 16
#define NO_KEY -1
#define IGNORED -2 /* a finger that came down off the keys */

#define COLOR_WHITE_KEY CYD_COLOR_WHITE
#define COLOR_BLACK_KEY 0x18E3
#define COLOR_WHITE_KEY_OUT 0x6B4D /* a white key outside the scale */
#define COLOR_PLAYING 0x0560
#define COLOR_PROGRESS_BACK 0x2104

/* Row 0. */
static const span_t PLAY_SPAN = DK_PLAY_SPAN;
static const span_t REC_SPAN = DK_REC_SPAN;
static const span_t BPM_DOWN_SPAN = DK_BPM_DOWN_SPAN;
static const span_t BPM_SPAN = DK_BPM_SPAN;
static const span_t BPM_UP_SPAN = DK_BPM_UP_SPAN;
static const span_t MET_SPAN = DK_SCREEN_SPAN;
static const span_t SWITCH_SPAN = DK_SWITCH_SPAN;
static const span_t MENU_SPAN = DK_MENU_SPAN;
/* Row 1. */
static const span_t VOICE_SPAN = {0, 6};
static const span_t STYLE_SPAN = {7, 10};
static const span_t UNDO_SPAN = {18, 4};
static const span_t SUS_SPAN = {23, 3};
/* Row 2, with the octave map between the octave buttons. */
static const span_t OCTAVE_DOWN_SPAN = {0, 3};
static const span_t OCTAVE_UP_SPAN = {17, 3};
static const span_t SCALE_SPAN = {21, 5};

#define TOAST_MS 2500

typedef struct {
    int x;
    int width;
    bool black;
} piano_key_t;

static piano_key_t keys[KEYS];
static uint16_t voice_colors[VOICE_KINDS];
static uint16_t loop_white;
static uint16_t loop_black;

/* Read by the touch task. */
static volatile int base_note = DEFAULT_BASE;
static volatile int instrument; /* synth_instrument(voice_kind, its style) */
static int voice_kind = VOICE_PIANO;
static int styles[VOICE_KINDS]; /* the style picked for each voice */
static volatile bool keys_live;
static atomic_uint live_keys; /* bit per key under a finger */

static bool sustain;
static uint8_t loop_sounding[128]; /* loop notes the speaker is playing */
static bool speaker_lost_notice;
static uint16_t saved_bpm;
static uint16_t changed_bpm;
static TickType_t bpm_changed_at;

/* What is drawn now, so a refresh redraws only changes. */
typedef struct {
    char text[COLUMNS + 1];
    uint16_t fg[COLUMNS];
    uint16_t bg[COLUMNS];
} row_t;

static row_t drawn_rows[LOOP_ROW + 1];
/* A line about the style just picked, shown for a moment on the loop row. */
static char toast[COLUMNS + 1];
static TickType_t toast_until;
static uint8_t drawn_keys[KEYS];
static uint8_t drawn_map[HIGHEST_NOTE + 1]; /* map key states, MAP_NOT_DRAWN to redraw */
static int drawn_progress;
static uint16_t drawn_progress_color;

#define KEY_LIVE 1
#define KEY_LOOP 2
#define KEY_NOT_DRAWN 0xFF

/* ---- Scale ---------------------------------------------------------------- */

typedef struct {
    const char *name;
    const char *label; /* for the SCALE button, after the root */
    uint16_t notes;    /* bit n: the note n semitones above the root */
} scale_t;

#define N(semitones) (1u << (semitones))
#define ALL_NOTES 0 /* no scale: every key plays, unmarked */
static const scale_t scales[] = {
    [ALL_NOTES] = {"ALL NOTES", "", 0xFFF},
    {"MAJOR", "MAJ", N(0) | N(2) | N(4) | N(5) | N(7) | N(9) | N(11)},
    {"MINOR", "MIN", N(0) | N(2) | N(3) | N(5) | N(7) | N(8) | N(10)},
    {"DORIAN", "DOR", N(0) | N(2) | N(3) | N(5) | N(7) | N(9) | N(10)},
    {"BLUES", "BLU", N(0) | N(3) | N(5) | N(6) | N(7) | N(10)},
};
#undef N
#define SCALES ((int)(sizeof(scales) / sizeof(scales[0])))

static const char *const note_names[12] = {"C", "C#", "D", "D#", "E", "F",
                                           "F#", "G", "G#", "A", "A#", "B"};

/* Read by the touch task too, but changed only while the keys aren't live. */
static volatile int scale = ALL_NOTES;
static volatile int scale_root; /* 0 to 11, from C */
static volatile bool others_play; /* keys outside the scale sound too */

static bool in_scale(int note)
{
    return (scales[scale].notes >> ((note + 12 - scale_root) % 12)) & 1;
}

/* ---- Keys ----------------------------------------------------------------- */

static void layout_keys(void)
{
    static const int white_of[12] = {0, 0, 1, 1, 2, 3, 3, 4, 4, 5, 5, 6};
    for (int key = 0; key < KEYS; ++key) {
        int octave = key / 12;
        int in_octave = key % 12;
        bool black = in_octave == 1 || in_octave == 3 || in_octave == 6 || in_octave == 8 ||
                     in_octave == 10;
        int white = octave * 7 + white_of[in_octave];
        if (black) {
            /* Centered on the line after its white key. */
            int line = (white + 1) * CYD_LCD_WIDTH / WHITE_KEYS;
            keys[key] = (piano_key_t){line - BLACK_WIDTH / 2, BLACK_WIDTH, true};
        } else {
            int x = white * CYD_LCD_WIDTH / WHITE_KEYS;
            int next = (white + 1) * CYD_LCD_WIDTH / WHITE_KEYS;
            keys[key] = (piano_key_t){x, next - x, false};
        }
    }
}

/* The key under a point, or NO_KEY. Black keys sit on top of the whites. */
static int key_at(int x, int y)
{
    if (y < KEYS_TOP) {
        return NO_KEY;
    }
    if (y < KEYS_TOP + BLACK_HEIGHT) {
        for (int key = 0; key < KEYS; ++key) {
            if (keys[key].black && x >= keys[key].x && x < keys[key].x + keys[key].width) {
                return key;
            }
        }
    }
    for (int key = 0; key < KEYS; ++key) {
        if (!keys[key].black && x >= keys[key].x && x < keys[key].x + keys[key].width) {
            return key;
        }
    }
    return NO_KEY;
}

/* ---- Fingers: runs in the touch task ------------------------------------- */

typedef struct {
    bool down;
    int8_t key; /* NO_KEY between keys or on a silent one, IGNORED if it came down elsewhere */
    uint8_t note;
    uint8_t instrument;
} finger_t;

static finger_t fingers[MAX_FINGER_IDS];
static uint8_t holders[128]; /* fingers holding each note */

static void finger_press(finger_t *finger, int key)
{
    finger->key = (int8_t)key;
    if (key < 0) {
        return;
    }
    finger->note = (uint8_t)(base_note + key);
    finger->instrument = (uint8_t)instrument;
    if (holders[finger->note]++ == 0) {
        keys_note_on(finger->note, finger->instrument);
    }
}

static void finger_lift(finger_t *finger)
{
    if (finger->key >= 0 && holders[finger->note] > 0 && --holders[finger->note] == 0) {
        keys_note_off(finger->note, finger->instrument);
    }
    finger->key = NO_KEY;
}

/* Called with every report from the panel: a new finger on a key plays
   it, a finger sliding onto another key moves the note there, and a
   lifted finger ends its note. A key outside the scale is silent, but a
   finger that came down on it can still slide to one that plays. */
static void on_fingers(const cyd_touch_fingers_t *report, void *context)
{
    (void)context;
    if (!keys_live) {
        memset(fingers, 0, sizeof(fingers));
        memset(holders, 0, sizeof(holders));
        atomic_store(&live_keys, 0);
        return;
    }
    bool seen[MAX_FINGER_IDS] = {false};
    for (int i = 0; i < report->count; ++i) {
        int id = report->ids[i] % MAX_FINGER_IDS;
        finger_t *finger = &fingers[id];
        int touched = key_at(report->points[i].x, report->points[i].y);
        bool silent = touched != NO_KEY && !others_play && !in_scale(base_note + touched);
        int key = silent ? NO_KEY : touched;
        seen[id] = true;
        if (!finger->down) {
            finger->down = true;
            if (touched == NO_KEY) {
                finger->key = IGNORED;
            } else {
                finger_press(finger, key);
            }
        } else if (finger->key != IGNORED && key != finger->key) {
            finger_lift(finger);
            finger_press(finger, key);
        }
    }
    unsigned mask = 0;
    for (int id = 0; id < MAX_FINGER_IDS; ++id) {
        finger_t *finger = &fingers[id];
        if (finger->down && !seen[id]) {
            finger_lift(finger);
            finger->down = false;
        }
        if (finger->down && finger->key >= 0) {
            int key = finger->note - base_note;
            if (key >= 0 && key < KEYS) {
                mask |= 1u << key;
            }
        }
    }
    atomic_store(&live_keys, mask);
}

/* Taps on the keys are notes, handled by on_fingers; the rest go to the
   UI task's queue. */
static bool on_tap(const cyd_touch_point_t *point, void *context)
{
    (void)context;
    return keys_live && point->y >= KEYS_TOP;
}

/* ---- Drawing -------------------------------------------------------------- */

static bool in_span(span_t span, int column)
{
    return column >= span.column && column < span.column + span.width;
}

static void clear_row(row_t *row)
{
    memset(row->text, ' ', COLUMNS);
    row->text[COLUMNS] = '\0';
    for (int column = 0; column < COLUMNS; ++column) {
        row->fg[column] = CYD_COLOR_WHITE;
        row->bg[column] = CYD_COLOR_BLACK;
    }
}

/* Writes text centered in a span. */
static void put_span(row_t *row, span_t span, const char *label, uint16_t foreground,
                     uint16_t background)
{
    int length = (int)strlen(label);
    if (length > span.width) {
        length = span.width;
    }
    int start = span.column + (span.width - length) / 2;
    for (int column = span.column; column < span.column + span.width; ++column) {
        row->fg[column] = foreground;
        row->bg[column] = background;
    }
    memcpy(row->text + start, label, (size_t)length);
}

static void draw_row(int index, const row_t *row)
{
    row_t *drawn = &drawn_rows[index];
    if (memcmp(drawn, row, sizeof(*row)) == 0) {
        return;
    }
    ESP_ERROR_CHECK(cyd_draw_cells(index, row->text, row->fg, row->bg));
    if (index == 0) {
        dk_header_gaps();
    }
    *drawn = *row;
}

static void refresh_transport(const looper_state_t *state)
{
    row_t row;
    clear_row(&row);
    put_span(&row, PLAY_SPAN, state->playing ? "STOP" : "PLAY", CYD_COLOR_WHITE,
             state->playing ? COLOR_PLAYING : CYD_COLOR_BUTTON);
    uint16_t rec = !state->recording ? CYD_COLOR_BUTTON
                   : state->counting_in ? cyd_rgb(200, 120, 0)
                                        : CYD_COLOR_RED;
    put_span(&row, REC_SPAN, "REC", CYD_COLOR_WHITE, rec);
    put_span(&row, BPM_DOWN_SPAN, "-", CYD_COLOR_WHITE, CYD_COLOR_BUTTON);
    char number[8];
    snprintf(number, sizeof(number), "%u", dk_tempo());
    put_span(&row, BPM_SPAN, number, CYD_COLOR_YELLOW, CYD_COLOR_BLACK);
    put_span(&row, BPM_UP_SPAN, "+", CYD_COLOR_WHITE, CYD_COLOR_BUTTON);
    bool met = keys_settings.metronome;
    put_span(&row, MET_SPAN, "MET", met ? CYD_COLOR_BLACK : CYD_COLOR_WHITE,
             met ? CYD_COLOR_CYAN : CYD_COLOR_BUTTON);
    put_span(&row, SWITCH_SPAN, "DRUM", CYD_COLOR_WHITE, DK_DRUMS_COLOR);
    put_span(&row, MENU_SPAN, "MENU", CYD_COLOR_WHITE,
             speaker_lost_notice ? CYD_COLOR_RED : CYD_COLOR_BUTTON);
    draw_row(0, &row);
}

static void refresh_sound(const looper_state_t *state)
{
    row_t row;
    clear_row(&row);
    put_span(&row, VOICE_SPAN, synth_voice_name(voice_kind), CYD_COLOR_BLACK, voice_colors[voice_kind]);
    /* A ~ marks a style with a tone (filter, EQ or level). */
    char style[16];
    snprintf(style, sizeof(style), "%s%s", synth_style_name(instrument),
             tone_is_flat(synth_tone(instrument)) ? "" : "~");
    put_span(&row, STYLE_SPAN, style, CYD_COLOR_WHITE,
             synth_style_count(voice_kind) > 1 ? CYD_COLOR_BUTTON : CYD_COLOR_BUTTON_DISABLED);
    put_span(&row, UNDO_SPAN, "UNDO", state->notes > 0 ? CYD_COLOR_WHITE : CYD_COLOR_GRAY,
             state->notes > 0 ? CYD_COLOR_BUTTON : CYD_COLOR_BUTTON_DISABLED);
    put_span(&row, SUS_SPAN, "SUS", sustain ? CYD_COLOR_BLACK : CYD_COLOR_WHITE,
             sustain ? CYD_COLOR_YELLOW : CYD_COLOR_BUTTON);
    draw_row(1, &row);

    clear_row(&row);
    bool can_down = base_note > LOWEST_BASE;
    bool can_up = base_note < HIGHEST_BASE;
    put_span(&row, OCTAVE_DOWN_SPAN, "OC-", can_down ? CYD_COLOR_WHITE : CYD_COLOR_GRAY,
             can_down ? CYD_COLOR_BUTTON : CYD_COLOR_BUTTON_DISABLED);
    put_span(&row, OCTAVE_UP_SPAN, "OC+", can_up ? CYD_COLOR_WHITE : CYD_COLOR_GRAY,
             can_up ? CYD_COLOR_BUTTON : CYD_COLOR_BUTTON_DISABLED);
    if (scale == ALL_NOTES) {
        put_span(&row, SCALE_SPAN, "SCALE", CYD_COLOR_WHITE, CYD_COLOR_BUTTON);
    } else {
        char label[8]; /* "C MIN", "F#DOR" */
        snprintf(label, sizeof(label), "%-2s%s", note_names[scale_root], scales[scale].label);
        put_span(&row, SCALE_SPAN, label, CYD_COLOR_BLACK, CYD_COLOR_CYAN);
    }
    if (memcmp(&drawn_rows[2], &row, sizeof(row)) != 0) {
        memset(drawn_map, MAP_NOT_DRAWN, sizeof(drawn_map)); /* the row wipes the map */
    }
    draw_row(2, &row);
}

/* Where the speaker is in the loop, in ticks: from the render position
   minus the speaker's delay. Negative in a count-in. *started is false
   until the first of the loop reaches the speaker. */
static int32_t heard_position(const looper_state_t *state, bool *started)
{
    double ticks_per_frame = dk_tempo() * (double)LOOP_TICKS_PER_BEAT / (60.0 * MUSIC_OUT_RATE);
    int32_t latency = (int32_t)(music_out_latency_frames() * ticks_per_frame);
    int32_t heard_elapsed = (int32_t)state->elapsed - latency;
    *started = heard_elapsed >= 0;
    if (!*started) {
        return state->start;
    }
    int32_t position = state->start + heard_elapsed;
    if (position < 0) {
        return position;
    }
    int32_t length = state->bars * LOOP_TICKS_PER_BAR;
    return position % length;
}

static void refresh_loop(const looper_state_t *state)
{
    row_t row;
    clear_row(&row);
    char line[COLUMNS + 1];
    int32_t length = state->bars * LOOP_TICKS_PER_BAR;
    int progress = 0;
    uint16_t color = state->recording ? CYD_COLOR_RED : COLOR_PLAYING;
    char notes[16];
    if (state->notes == 0) {
        snprintf(notes, sizeof(notes), "EMPTY");
    } else {
        snprintf(notes, sizeof(notes), "%u NOTE%s", state->notes, state->notes == 1 ? "" : "S");
    }
    if (!state->playing) {
        snprintf(line, sizeof(line), " LOOP %u BAR%s  %s", state->bars, state->bars == 1 ? "" : "S",
                 notes);
    } else {
        bool started;
        int32_t heard = heard_position(state, &started);
        if (heard < 0) {
            int beat = (int)((heard + LOOP_TICKS_PER_BAR) / LOOP_TICKS_PER_BEAT) + 1;
            snprintf(line, sizeof(line), " COUNT-IN %d", beat);
            color = cyd_rgb(200, 120, 0);
            progress = (int)((int64_t)(heard + LOOP_TICKS_PER_BAR) * CYD_LCD_WIDTH / LOOP_TICKS_PER_BAR);
        } else {
            int bar = heard / LOOP_TICKS_PER_BAR + 1;
            int beat = heard % LOOP_TICKS_PER_BAR / LOOP_TICKS_PER_BEAT + 1;
            snprintf(line, sizeof(line), " %sBAR %d.%d OF %u  %s", state->recording ? "REC " : "",
                     bar, beat, state->bars, notes);
            progress = (int)((int64_t)heard * CYD_LCD_WIDTH / length);
        }
    }
    bool toasting = (int32_t)(toast_until - xTaskGetTickCount()) > 0;
    if (toasting) {
        snprintf(line, sizeof(line), "%s", toast);
    }
    memcpy(row.text, line, strlen(line));
    for (int column = 0; column < COLUMNS; ++column) {
        row.fg[column] = toasting ? CYD_COLOR_CYAN : state->recording ? CYD_COLOR_RED : CYD_COLOR_YELLOW;
    }
    draw_row(LOOP_ROW, &row);

    if (progress != drawn_progress || color != drawn_progress_color) {
        ESP_ERROR_CHECK(cyd_fill_rect(0, PROGRESS_TOP, CYD_LCD_WIDTH, PROGRESS_HEIGHT,
                                      COLOR_PROGRESS_BACK));
        if (progress > 0) {
            ESP_ERROR_CHECK(cyd_fill_rect(0, PROGRESS_TOP, progress, PROGRESS_HEIGHT, color));
        }
        /* Bar lines. */
        for (int bar = 1; bar < state->bars; ++bar) {
            ESP_ERROR_CHECK(cyd_fill_rect(bar * CYD_LCD_WIDTH / state->bars - 1, PROGRESS_TOP, 2,
                                          PROGRESS_HEIGHT, CYD_COLOR_BLACK));
        }
        drawn_progress = progress;
        drawn_progress_color = color;
    }
}

static uint16_t key_color(int key, uint8_t state)
{
    if (state == KEY_NOT_DRAWN) {
        state = 0; /* a neighbor not drawn yet: it is, right after */
    }
    if (state & KEY_LIVE) {
        return voice_colors[voice_kind];
    }
    if (state & KEY_LOOP) {
        return keys[key].black ? loop_black : loop_white;
    }
    if (keys[key].black) {
        return COLOR_BLACK_KEY;
    }
    return in_scale(base_note + key) ? COLOR_WHITE_KEY : COLOR_WHITE_KEY_OUT;
}

/* The key's note name: with its octave on a white key ("C4"), without on
   a black one ("C#"), which is too narrow for three letters. */
static void key_label(int key, char *label, size_t size)
{
    int note = base_note + key;
    if (keys[key].black) {
        snprintf(label, size, "%s", note_names[note % 12]);
    } else {
        snprintf(label, size, "%s%d", note_names[note % 12], note / 12 - 1);
    }
}

static uint16_t label_color(int key, uint8_t state)
{
    if (state != KEY_NOT_DRAWN && (state & (KEY_LIVE | KEY_LOOP))) {
        return CYD_COLOR_BLACK;
    }
    if (base_note + key == 60) {
        return CYD_COLOR_RED; /* middle C, to find your place */
    }
    if (!in_scale(base_note + key)) {
        return keys[key].black ? cyd_rgb(75, 75, 75) : cyd_rgb(45, 45, 45);
    }
    return keys[key].black ? cyd_rgb(170, 170, 170) : cyd_rgb(90, 90, 90);
}

/* Marks a key in the scale, above its name: a wide orange bar on the
   root, a short green one on the rest. */
static void draw_scale_mark(int key, int bottom)
{
    int note = base_note + key;
    if (scale == ALL_NOTES || !in_scale(note)) {
        return;
    }
    bool root = note % 12 == scale_root;
    int width = root ? 26 : 12;
    ESP_ERROR_CHECK(cyd_fill_rect(keys[key].x + (keys[key].width - width) / 2,
                                  bottom - CYD_SMALL_FONT_HEIGHT - 22, width, 8,
                                  root ? cyd_rgb(255, 110, 0) : cyd_rgb(0, 160, 90)));
}

static void draw_label(int key, int bottom)
{
    char label[4];
    key_label(key, label, sizeof(label));
    int width = (int)strlen(label) * CYD_SMALL_FONT_WIDTH;
    uint8_t state = drawn_keys[key];
    ESP_ERROR_CHECK(cyd_draw_small_text(keys[key].x + (keys[key].width - width) / 2,
                                        bottom - CYD_SMALL_FONT_HEIGHT - 8, label,
                                        label_color(key, state), key_color(key, state)));
    draw_scale_mark(key, bottom);
}

static void draw_black(int key)
{
    ESP_ERROR_CHECK(cyd_fill_rect(keys[key].x, KEYS_TOP, keys[key].width, BLACK_HEIGHT,
                                  key_color(key, drawn_keys[key])));
    draw_label(key, KEYS_TOP + BLACK_HEIGHT);
}

/* A white key, then the black keys beside it, which overlap it. */
static void draw_white(int key)
{
    const piano_key_t *k = &keys[key];
    ESP_ERROR_CHECK(cyd_fill_rect(k->x + 1, KEYS_TOP, k->width - 2, KEYS_HEIGHT,
                                  key_color(key, drawn_keys[key])));
    draw_label(key, CYD_LCD_HEIGHT);
    for (int neighbor = key - 1; neighbor <= key + 1; neighbor += 2) {
        if (neighbor >= 0 && neighbor < KEYS && keys[neighbor].black) {
            draw_black(neighbor);
        }
    }
}

static void refresh_keys(void)
{
    unsigned live = atomic_load(&live_keys);
    for (int key = 0; key < KEYS; ++key) {
        uint8_t state = 0;
        if (live & (1u << key)) {
            state |= KEY_LIVE;
        }
        if (loop_sounding[base_note + key] > 0) {
            state |= KEY_LOOP;
        }
        if (state == drawn_keys[key]) {
            continue;
        }
        drawn_keys[key] = state;
        if (keys[key].black) {
            draw_black(key);
        } else {
            draw_white(key);
        }
    }
}

/* ---- The octave map -------------------------------------------------------- */

static bool note_is_black(int note)
{
    int in_octave = note % 12;
    return in_octave == 1 || in_octave == 3 || in_octave == 6 || in_octave == 8 || in_octave == 10;
}

/* The white key a note is on, or the one a black note sits after. */
static int map_white(int note)
{
    static const int white_of[12] = {0, 0, 1, 1, 2, 3, 3, 4, 4, 5, 5, 6};
    int from_c1 = note - LOWEST_NOTE;
    return from_c1 / 12 * 7 + white_of[from_c1 % 12];
}

static uint8_t map_state(int note, unsigned live)
{
    uint8_t state = 0;
    int key = note - base_note;
    if (key >= 0 && key < KEYS) {
        state |= MAP_IN_VIEW;
        if (live & (1u << key)) {
            state |= MAP_LIVE;
        }
    }
    if (loop_sounding[note] > 0) {
        state |= MAP_LOOP;
    }
    return state;
}

static uint16_t map_color(int note, uint8_t state)
{
    bool black = note_is_black(note);
    if (state & MAP_LIVE) {
        return voice_colors[voice_kind];
    }
    if (state & MAP_LOOP) {
        return black ? loop_black : loop_white;
    }
    if (state & MAP_IN_VIEW) {
        return black ? CYD_COLOR_BLACK : CYD_COLOR_WHITE;
    }
    return black ? cyd_rgb(40, 40, 40) : cyd_rgb(110, 110, 110);
}

/* All of C1-C8 in miniature: the two octaves on the keys bright, with a
   yellow bar under them, the rest dim; loop notes in blue wherever they
   are, so a part played an octave away still shows. */
static void refresh_map(void)
{
    unsigned live = atomic_load(&live_keys);
    bool changed = false;
    for (int note = LOWEST_NOTE; note <= HIGHEST_NOTE; ++note) {
        if (map_state(note, live) != drawn_map[note]) {
            changed = true;
            break;
        }
    }
    if (!changed) {
        return;
    }
    ESP_ERROR_CHECK(cyd_fill_rect(MAP_X - 2, MAP_Y - 2, MAP_WHITES * MAP_KEY_WIDTH + 3,
                                  MAP_HEIGHT + 7, CYD_COLOR_BLACK));
    for (int note = LOWEST_NOTE; note <= HIGHEST_NOTE; ++note) {
        drawn_map[note] = map_state(note, live);
        if (!note_is_black(note)) {
            ESP_ERROR_CHECK(cyd_fill_rect(MAP_X + map_white(note) * MAP_KEY_WIDTH, MAP_Y,
                                          MAP_KEY_WIDTH - 1, MAP_HEIGHT,
                                          map_color(note, drawn_map[note])));
        }
    }
    for (int note = LOWEST_NOTE; note <= HIGHEST_NOTE; ++note) {
        if (note_is_black(note)) {
            int line = MAP_X + (map_white(note) + 1) * MAP_KEY_WIDTH;
            ESP_ERROR_CHECK(cyd_fill_rect(line - MAP_BLACK_WIDTH / 2 - 1, MAP_Y, MAP_BLACK_WIDTH,
                                          MAP_BLACK_HEIGHT, map_color(note, drawn_map[note])));
        }
    }
    int from = MAP_X + map_white(base_note) * MAP_KEY_WIDTH;
    int to = MAP_X + (map_white(base_note + KEYS - 1) + 1) * MAP_KEY_WIDTH;
    ESP_ERROR_CHECK(cyd_fill_rect(from, MAP_Y + MAP_HEIGHT + 2, to - from - 1, 3, CYD_COLOR_YELLOW));
}

static void take_heard_notes(const looper_state_t *state)
{
    int note;
    bool on;
    while (keys_next_heard_note(&note, &on)) {
        if (on) {
            ++loop_sounding[note];
        } else if (loop_sounding[note] > 0) {
            --loop_sounding[note];
        }
    }
    if (!state->playing) {
        memset(loop_sounding, 0, sizeof(loop_sounding));
    }
}

static void full_redraw(void)
{
    memset(drawn_rows, 0, sizeof(drawn_rows));
    memset(drawn_keys, KEY_NOT_DRAWN, sizeof(drawn_keys));
    memset(drawn_map, MAP_NOT_DRAWN, sizeof(drawn_map));
    drawn_progress = -1;
    ESP_ERROR_CHECK(cyd_fill_rect(0, 0, CYD_LCD_WIDTH, CYD_LCD_HEIGHT, CYD_COLOR_BLACK));
}

/* ---- Tempo ---------------------------------------------------------------- */

static void set_bpm(int bpm)
{
    bpm = bpm < MUSIC_TEMPO_MIN ? MUSIC_TEMPO_MIN : bpm > MUSIC_TEMPO_MAX ? MUSIC_TEMPO_MAX : bpm;
    dk_set_tempo(bpm);
}

/* Saves the tempo for the other music apps once it has stayed the same
   for a moment, so a run of taps on + is one write. */
static void save_tempo_when_settled(void)
{
    TickType_t now = xTaskGetTickCount();
    if (dk_tempo() != changed_bpm) {
        changed_bpm = dk_tempo();
        bpm_changed_at = now;
    }
    if (changed_bpm != saved_bpm && now - bpm_changed_at >= pdMS_TO_TICKS(TEMPO_SAVE_MS)) {
        music_out_save_tempo(changed_bpm);
        saved_bpm = changed_bpm;
    }
}

/* ---- Menu ----------------------------------------------------------------- */

#define MENU_INFO 1
#define MENU_WIFI 2
#define MENU_OUTPUT 3
#define MENU_VOLUME 4
#define MENU_TEMPO 5
#define MENU_LENGTH 6
#define MENU_QUANTIZE 7
#define MENU_COUNT_IN 8
#define MENU_CLEAR 9
#define MENU_LATENCY 10
#define MENU_BACK 11
#define SPLIT_BUTTON_COLUMNS 9
#define VOLUME_STEP 10
#define TEMPO_STEP 10

/* One status line for both menus (dk_ui.c), so the output picked in
   one shows in the other. */
#define status_text dk_status_text
static bool menu_from_roll;

static void menu_status(const char *status)
{
    snprintf(status_text, sizeof(status_text), "%s", status);
    ESP_ERROR_CHECK(cyd_text_row(MENU_INFO, CYD_COLOR_YELLOW, CYD_COLOR_BLACK, status_text));
}

/* A row with a button at each end and a value between them. */
static void draw_split_row(int index, const char *left, const char *value, const char *right)
{
    row_t row;
    clear_row(&row);
    span_t left_span = {0, SPLIT_BUTTON_COLUMNS};
    span_t right_span = {COLUMNS - SPLIT_BUTTON_COLUMNS, SPLIT_BUTTON_COLUMNS};
    span_t middle = {SPLIT_BUTTON_COLUMNS, COLUMNS - 2 * SPLIT_BUTTON_COLUMNS};
    put_span(&row, left_span, left, CYD_COLOR_WHITE, CYD_COLOR_BUTTON);
    put_span(&row, middle, value, CYD_COLOR_YELLOW, CYD_COLOR_BLACK);
    put_span(&row, right_span, right, CYD_COLOR_WHITE, CYD_COLOR_BUTTON);
    ESP_ERROR_CHECK(cyd_draw_cells(index, row.text, row.fg, row.bg));
}

static void draw_button_row(int row, const char *label)
{
    ESP_ERROR_CHECK(cyd_text_row(row, CYD_COLOR_WHITE, CYD_COLOR_BUTTON, label));
}

static void draw_volume_row(void)
{
    char value[8];
    if (music_out_has_speaker()) {
        snprintf(value, sizeof(value), "%d%%", music_out_get_volume());
    } else {
        snprintf(value, sizeof(value), "SILENT");
    }
    draw_split_row(MENU_VOLUME, "VOL -", value, "VOL +");
}

static void draw_tempo_row(void)
{
    char value[12];
    snprintf(value, sizeof(value), "%u BPM", dk_tempo());
    draw_split_row(MENU_TEMPO, "BPM -10", value, "BPM +10");
}

static void draw_length_row(void)
{
    looper_state_t state;
    looper_get_state(&state);
    char line[COLUMNS + 1];
    snprintf(line, sizeof(line), " LOOP LENGTH  %u BAR%s", state.bars, state.bars == 1 ? "" : "S");
    draw_button_row(MENU_LENGTH, line);
}

static void draw_quantize_row(void)
{
    static const char *const names[QUANTIZE_MODES] = {"OFF", "1/8", "1/16"};
    char line[COLUMNS + 1];
    snprintf(line, sizeof(line), " QUANTIZE     %s", names[keys_settings.quantize]);
    draw_button_row(MENU_QUANTIZE, line);
}

static void draw_count_in_row(void)
{
    ESP_ERROR_CHECK(cyd_text_row(MENU_COUNT_IN, CYD_COLOR_GRAY, CYD_COLOR_BLACK,
                                 " COUNT-IN     OFF: the drums keep time"));
}

static void draw_clear_row(bool armed)
{
    if (menu_from_roll) {
        draw_button_row(MENU_CLEAR, armed ? " CLEAR ROLL? TAP AGAIN" : " CLEAR ROLL");
    } else {
        draw_button_row(MENU_CLEAR, armed ? " CLEAR LOOP? TAP AGAIN" : " CLEAR KEYS LOOP");
    }
}

static void draw_menu(void)
{
    ESP_ERROR_CHECK(cyd_text_row(0, CYD_COLOR_BLACK, CYD_COLOR_YELLOW, menu_from_roll ? " DRUM&KEY: ROLL SETTINGS" : " DRUM&KEY: KEYS SETTINGS"));
    ESP_ERROR_CHECK(cyd_text_row(MENU_INFO, CYD_COLOR_YELLOW, CYD_COLOR_BLACK, status_text));
    music_out_draw_wifi_row(MENU_WIFI);
    music_out_draw_output_row(MENU_OUTPUT);
    draw_volume_row();
    draw_tempo_row();
    draw_length_row();
    draw_quantize_row();
    draw_count_in_row();
    draw_clear_row(false);
    music_out_draw_latency_row(MENU_LATENCY);
    draw_button_row(MENU_BACK, menu_from_roll ? " BACK TO ROLL" : " BACK TO KEYS");
}

/* Waits for the audio task to take a command, so the menu shows its
   result: one block is 8 ms. */
static void wait_for_audio(void)
{
    vTaskDelay(pdMS_TO_TICKS(30));
}

static void run_menu(QueueHandle_t touch_queue)
{
    bool clear_armed = false;
    if (speaker_lost_notice) {
        speaker_lost_notice = false;
        snprintf(status_text, sizeof(status_text), " Speaker disconnected");
    }
    draw_menu();
    xQueueReset(touch_queue);
    while (true) {
        cyd_touch_point_t point;
        if (xQueueReceive(touch_queue, &point, pdMS_TO_TICKS(50)) != pdTRUE) {
            if (music_out_check_lost()) {
                menu_status(" Speaker disconnected");
                music_out_draw_output_row(MENU_OUTPUT);
                draw_volume_row();
            }
            save_tempo_when_settled();
            looper_state_t state;
            looper_get_state(&state);
            take_heard_notes(&state);
            continue;
        }
        int row = point.y / FH;
        int column = point.x / FW;
        bool left = column < SPLIT_BUTTON_COLUMNS;
        bool right = column >= COLUMNS - SPLIT_BUTTON_COLUMNS;
        if (clear_armed && row != MENU_CLEAR) {
            clear_armed = false;
            draw_clear_row(false);
        }
        char status[COLUMNS + 1];
        switch (row) {
        case 0:
        case MENU_BACK:
            return;
        case MENU_WIFI:
            if (music_out_tap_wifi(status, sizeof(status))) {
                snprintf(status_text, sizeof(status_text), "%s", status);
                draw_menu();
                xQueueReset(touch_queue);
            } else {
                menu_status(status);
            }
            break;
        case MENU_OUTPUT:
            music_out_pick_speaker(status, sizeof(status));
            snprintf(status_text, sizeof(status_text), "%s", status);
            draw_menu();
            xQueueReset(touch_queue);
            break;
        case MENU_VOLUME:
            if ((left || right) && music_out_has_speaker()) {
                music_out_set_volume(music_out_get_volume() + (left ? -VOLUME_STEP : VOLUME_STEP));
                draw_volume_row();
            }
            break;
        case MENU_TEMPO:
            if (left || right) {
                set_bpm(dk_tempo() + (left ? -TEMPO_STEP : TEMPO_STEP));
                draw_tempo_row();
            }
            break;
        case MENU_LENGTH:
            keys_cycle_bars();
            wait_for_audio();
            draw_length_row();
            menu_status(" Longer loops copy the bars");
            break;
        case MENU_QUANTIZE:
            keys_settings.quantize = (quantize_t)((keys_settings.quantize + 1) % QUANTIZE_MODES);
            draw_quantize_row();
            menu_status(" For notes recorded from now");
            break;
        case MENU_CLEAR:
            if (clear_armed) {
                keys_clear();
                clear_armed = false;
                draw_clear_row(false);
                menu_status(menu_from_roll ? " Roll cleared; drums kept" : " Keys loop cleared");
            } else {
                clear_armed = true;
                draw_clear_row(true);
            }
            break;
        case MENU_LATENCY:
            music_out_next_latency_setting();
            music_out_draw_latency_row(MENU_LATENCY);
            menu_status(" Used from the next connect");
            break;
        default:
            break;
        }
    }
}

/* ---- Keyboard screen ------------------------------------------------------ */

static void tap_transport(int column, const looper_state_t *state)
{
    if (in_span(PLAY_SPAN, column)) {
        dk_play(!dk_is_playing()); /* the drums too */
    } else if (in_span(REC_SPAN, column)) {
        /* From stop, both loops start and recording begins at bar 1. */
        if (!state->recording && !dk_is_playing()) {
            dk_play(true);
        }
        keys_record(!state->recording);
    } else if (in_span(BPM_DOWN_SPAN, column)) {
        set_bpm(dk_tempo() - 1);
    } else if (in_span(BPM_UP_SPAN, column)) {
        set_bpm(dk_tempo() + 1);
    } else if (in_span(MET_SPAN, column)) {
        keys_settings.metronome = !keys_settings.metronome;
    }
}

static void show_style(void)
{
    snprintf(toast, sizeof(toast), " %s: %s", synth_style_name(instrument),
             synth_style_about(instrument));
    toast_until = xTaskGetTickCount() + pdMS_TO_TICKS(TOAST_MS);
}

/* The style button tapped and maybe still held, with the style before. */
static struct {
    bool active;
    int voice;
    int style;
    TickType_t since;
} style_press;

/* The instrument whose tone editor a held style button asked for, or -1. */
static int tone_instrument = -1;

static void tap_sound(int column, const looper_state_t *state)
{
    if (in_span(VOICE_SPAN, column)) {
        do {
            voice_kind = (voice_kind + 1) % VOICE_KINDS;
        } while (synth_style_count(voice_kind) == 0); /* PATCH, with no engine */
        instrument = synth_instrument(voice_kind, styles[voice_kind]);
        show_style();
    } else if (in_span(STYLE_SPAN, column)) {
        style_press.active = true;
        style_press.voice = voice_kind;
        style_press.style = styles[voice_kind];
        style_press.since = xTaskGetTickCount();
        int count = synth_style_count(voice_kind);
        styles[voice_kind] = count > 0 ? (styles[voice_kind] + 1) % count : 0;
        instrument = synth_instrument(voice_kind, styles[voice_kind]);
        show_style();
    } else if (in_span(UNDO_SPAN, column)) {
        if (state->notes > 0) {
            keys_undo();
        }
    } else if (in_span(SUS_SPAN, column)) {
        sustain = !sustain;
        keys_sustain(sustain);
    }
}

static void set_base(int base)
{
    base = base < LOWEST_BASE ? LOWEST_BASE : base > HIGHEST_BASE ? HIGHEST_BASE : base;
    if (base == base_note) {
        return;
    }
    base_note = base;
    int octave = base / 12 - 1;
    snprintf(toast, sizeof(toast), " KEYS C%d TO C%d", octave, octave + 2);
    toast_until = xTaskGetTickCount() + pdMS_TO_TICKS(TOAST_MS);
}

/* Row 2: OCT - and OCT + move the keys an octave; a tap on the map puts
   the octave tapped at the left of the keys. */
static void tap_octave(int x)
{
    int column = x / FW;
    if (in_span(OCTAVE_DOWN_SPAN, column)) {
        set_base(base_note - 12);
    } else if (in_span(OCTAVE_UP_SPAN, column)) {
        set_base(base_note + 12);
    } else if (x >= MAP_X && x < MAP_X + MAP_WHITES * MAP_KEY_WIDTH) {
        int octave = (x - MAP_X) / MAP_KEY_WIDTH / 7;
        set_base(LOWEST_NOTE + 12 * octave);
    }
}

/* A style button held for LONG_PRESS_MS opens that style's tone editor,
   and undoes the tap's step to the next style. */
static void check_style_hold(void)
{
    if (!style_press.active) {
        return;
    }
    cyd_touch_point_t held[5];
    int count = cyd_touch_held(held, 5);
    bool still = false;
    for (int i = 0; i < count; ++i) {
        still |= held[i].y / FH == 1 && in_span(STYLE_SPAN, held[i].x / FW);
    }
    if (!still) {
        style_press.active = false;
        return;
    }
    if (xTaskGetTickCount() - style_press.since < pdMS_TO_TICKS(LONG_PRESS_MS)) {
        return;
    }
    style_press.active = false;
    voice_kind = style_press.voice;
    styles[voice_kind] = style_press.style;
    instrument = synth_instrument(voice_kind, styles[voice_kind]);
    toast_until = 0;
    tone_instrument = instrument;
}

/* ---- Tone editor ---------------------------------------------------------- */

/* A style's tone, in the music apps' shared editor (tone_editor.h). Below
   it, eight test keys from middle C up an octave play the style, so each
   change is heard; < > step through every style of every voice. */

#define TEST_KEYS 8
#define TEST_TOP (TONE_EDITOR_BOTTOM_ROW * FH)
#define TEST_WIDTH (CYD_LCD_WIDTH / TEST_KEYS)
static const uint8_t test_notes[TEST_KEYS] = {60, 62, 64, 65, 67, 69, 71, 72};
static volatile int test_instrument;
static int16_t test_finger_notes[MAX_FINGER_IDS]; /* the note under each finger, or -1 */

static int test_key_at(int x, int y)
{
    if (y < TEST_TOP) {
        return -1;
    }
    int key = x / TEST_WIDTH;
    return key < TEST_KEYS ? key : TEST_KEYS - 1;
}

/* The touch task's fingers callback while the editor is up: a finger on a
   test key plays it until it lifts or slides to another. */
static void on_test_fingers(const cyd_touch_fingers_t *report, void *context)
{
    (void)context;
    bool seen[MAX_FINGER_IDS] = {false};
    int playing = test_instrument;
    for (int i = 0; i < report->count; ++i) {
        int id = report->ids[i] % MAX_FINGER_IDS;
        int key = test_key_at(report->points[i].x, report->points[i].y);
        int note = key >= 0 ? test_notes[key] : -1;
        seen[id] = true;
        if (note != test_finger_notes[id]) {
            if (test_finger_notes[id] >= 0) {
                keys_note_off(test_finger_notes[id], playing);
            }
            if (note >= 0) {
                keys_note_on(note, playing);
            }
            test_finger_notes[id] = (int16_t)note;
        }
    }
    for (int id = 0; id < MAX_FINGER_IDS; ++id) {
        if (!seen[id] && test_finger_notes[id] >= 0) {
            keys_note_off(test_finger_notes[id], playing);
            test_finger_notes[id] = -1;
        }
    }
}

static tone_settings_t *style_tone(int item, void *context)
{
    (void)context;
    return synth_tone(item);
}

static const char *style_name(int item, void *context)
{
    (void)context;
    return synth_style_name(item);
}

static uint16_t style_color(int item, void *context)
{
    (void)context;
    return voice_colors[synth_instrument_voice(item)];
}

static void draw_test_keys(int item, void *context)
{
    (void)context;
    keys_all_notes_off(); /* notes held on the last style */
    memset(test_finger_notes, 0xFF, sizeof(test_finger_notes));
    test_instrument = item;
    ESP_ERROR_CHECK(cyd_fill_rect(0, TEST_TOP, CYD_LCD_WIDTH, CYD_LCD_HEIGHT - TEST_TOP,
                                  CYD_COLOR_BLACK));
    for (int key = 0; key < TEST_KEYS; ++key) {
        int x = key * TEST_WIDTH + 2;
        ESP_ERROR_CHECK(cyd_fill_rect(x, TEST_TOP + 2, TEST_WIDTH - 4,
                                      CYD_LCD_HEIGHT - TEST_TOP - 4, COLOR_WHITE_KEY));
        char name[8];
        static const char *const letters[] = {"C4", "D4", "E4", "F4", "G4", "A4", "B4", "C5"};
        snprintf(name, sizeof(name), "%s", letters[key]);
        int text_x = x + (TEST_WIDTH - 4 - 2 * CYD_SMALL_FONT_WIDTH) / 2;
        ESP_ERROR_CHECK(cyd_draw_small_text(text_x, CYD_LCD_HEIGHT - CYD_SMALL_FONT_HEIGHT - 10,
                                            name, CYD_COLOR_BLACK, COLOR_WHITE_KEY));
    }
}

static void tone_tick(int item, void *context)
{
    (void)context;
    test_instrument = item;
    if (music_out_check_lost()) {
        speaker_lost_notice = true;
    }
    looper_state_t state;
    looper_get_state(&state);
    take_heard_notes(&state);
}

/* The tone editor for tone_instrument, until BACK. */
static void run_tone(QueueHandle_t touch_queue)
{
    static const tone_editor_t editor = {
        .settings = style_tone,
        .name = style_name,
        .color = style_color,
        .draw_bottom = draw_test_keys,
        .tick = tone_tick,
    };
    tone_editor_t pages = editor;
    pages.count = synth_instrument_count();
    int item = tone_instrument;
    tone_instrument = -1;
    test_instrument = item;
    memset(test_finger_notes, 0xFF, sizeof(test_finger_notes));
    cyd_touch_set_fingers_callback(on_test_fingers, NULL);
    cyd_touch_set_fast(true);
    tone_editor_run(touch_queue, &pages, item);
    cyd_touch_set_fingers_callback(on_fingers, NULL);
    keys_all_notes_off();
}

/* ---- Scale picker --------------------------------------------------------- */

/* The root, the scale, and whether the keys outside it still play, with
   the scale's notes named at the bottom. Notes already in the loop play
   whatever the scale. */
#define PICK_ROOT_ROW 2 /* two rows of six */
#define PICK_ROOTS_PER_ROW 6
#define PICK_SCALE_ROW 5 /* two scales a row */
#define PICK_SCALE_ROWS ((SCALES + 1) / 2)
#define PICK_OTHERS_ROW 9
#define PICK_NOTES_ROW 11
static const span_t PICK_TITLE_SPAN = {0, 21};
static const span_t PICK_BACK_SPAN = {22, 4};

static span_t root_span(int column)
{
    return (span_t){1 + 4 * column, 3};
}

static span_t scale_span(int column)
{
    return (span_t){13 * column, 12};
}

static void draw_scale_picker(void)
{
    char line[COLUMNS + 1];
    row_t row;
    clear_row(&row);
    if (scale == ALL_NOTES) {
        snprintf(line, sizeof(line), "SCALE: %s", scales[scale].name);
    } else {
        snprintf(line, sizeof(line), "SCALE: %s %s", note_names[scale_root], scales[scale].name);
    }
    put_span(&row, PICK_TITLE_SPAN, line, CYD_COLOR_BLACK, CYD_COLOR_YELLOW);
    put_span(&row, PICK_BACK_SPAN, "BACK", CYD_COLOR_WHITE, CYD_COLOR_BUTTON);
    ESP_ERROR_CHECK(cyd_draw_cells(0, row.text, row.fg, row.bg));

    ESP_ERROR_CHECK(cyd_text_row(PICK_ROOT_ROW - 1, CYD_COLOR_GRAY, CYD_COLOR_BLACK, " ROOT"));
    for (int r = 0; r < 12 / PICK_ROOTS_PER_ROW; ++r) {
        clear_row(&row);
        for (int c = 0; c < PICK_ROOTS_PER_ROW; ++c) {
            int root = r * PICK_ROOTS_PER_ROW + c;
            bool chosen = root == scale_root && scale != ALL_NOTES;
            put_span(&row, root_span(c), note_names[root], chosen ? CYD_COLOR_BLACK : CYD_COLOR_WHITE,
                     chosen ? CYD_COLOR_CYAN : CYD_COLOR_BUTTON);
        }
        ESP_ERROR_CHECK(cyd_draw_cells(PICK_ROOT_ROW + r, row.text, row.fg, row.bg));
    }

    ESP_ERROR_CHECK(cyd_text_row(PICK_SCALE_ROW - 1, CYD_COLOR_GRAY, CYD_COLOR_BLACK, " SCALE"));
    for (int r = 0; r < PICK_SCALE_ROWS; ++r) {
        clear_row(&row);
        for (int c = 0; c < 2 && 2 * r + c < SCALES; ++c) {
            bool chosen = 2 * r + c == scale;
            put_span(&row, scale_span(c), scales[2 * r + c].name,
                     chosen ? CYD_COLOR_BLACK : CYD_COLOR_WHITE,
                     chosen ? CYD_COLOR_CYAN : CYD_COLOR_BUTTON);
        }
        ESP_ERROR_CHECK(cyd_draw_cells(PICK_SCALE_ROW + r, row.text, row.fg, row.bg));
    }

    snprintf(line, sizeof(line), " OTHER KEYS   %s", others_play ? "PLAY TOO" : "SILENT");
    ESP_ERROR_CHECK(cyd_text_row(PICK_OTHERS_ROW,
                                 scale == ALL_NOTES ? CYD_COLOR_GRAY : CYD_COLOR_WHITE,
                                 CYD_COLOR_BUTTON, line));

    /* Seven notes with five sharps (B major) just fit. */
    int length = snprintf(line, sizeof(line), " NOTES");
    for (int step = 0; step < 12 && scale != ALL_NOTES; ++step) {
        int note = (scale_root + step) % 12;
        if (in_scale(note) && length < (int)sizeof(line)) {
            length += snprintf(line + length, sizeof(line) - (size_t)length, " %s", note_names[note]);
        }
    }
    ESP_ERROR_CHECK(cyd_text_row(PICK_NOTES_ROW, CYD_COLOR_YELLOW, CYD_COLOR_BLACK,
                                 scale == ALL_NOTES ? " EVERY KEY PLAYS" : line));

    /* Lines between the rows of buttons, which touch. */
    for (int r = 1; r < 12 / PICK_ROOTS_PER_ROW; ++r) {
        ESP_ERROR_CHECK(cyd_fill_rect(0, (PICK_ROOT_ROW + r) * FH - 1, CYD_LCD_WIDTH, 3, CYD_COLOR_BLACK));
    }
    for (int r = 1; r < PICK_SCALE_ROWS; ++r) {
        ESP_ERROR_CHECK(cyd_fill_rect(0, (PICK_SCALE_ROW + r) * FH - 1, CYD_LCD_WIDTH, 3, CYD_COLOR_BLACK));
    }
}

/* Runs until BACK. The keys must not be live. */
static void run_scale_picker(QueueHandle_t touch_queue)
{
    ESP_ERROR_CHECK(cyd_fill_rect(0, 0, CYD_LCD_WIDTH, CYD_LCD_HEIGHT, CYD_COLOR_BLACK));
    draw_scale_picker();
    xQueueReset(touch_queue);
    while (true) {
        cyd_touch_point_t point;
        if (xQueueReceive(touch_queue, &point, pdMS_TO_TICKS(50)) != pdTRUE) {
            if (music_out_check_lost()) {
                speaker_lost_notice = true;
            }
            save_tempo_when_settled();
            looper_state_t state;
            looper_get_state(&state);
            take_heard_notes(&state);
            continue;
        }
        int row = point.y / FH;
        int column = point.x / FW;
        if (row == 0 && in_span(PICK_BACK_SPAN, column)) {
            return;
        }
        if (row >= PICK_ROOT_ROW && row < PICK_ROOT_ROW + 12 / PICK_ROOTS_PER_ROW) {
            for (int c = 0; c < PICK_ROOTS_PER_ROW; ++c) {
                if (in_span(root_span(c), column)) {
                    scale_root = (row - PICK_ROOT_ROW) * PICK_ROOTS_PER_ROW + c;
                    if (scale == ALL_NOTES) {
                        scale = ALL_NOTES + 1; /* a root means a scale: major, until picked */
                    }
                }
            }
        } else if (row >= PICK_SCALE_ROW && row < PICK_SCALE_ROW + PICK_SCALE_ROWS) {
            for (int c = 0; c < 2; ++c) {
                int picked = 2 * (row - PICK_SCALE_ROW) + c;
                if (picked < SCALES && in_span(scale_span(c), column)) {
                    scale = picked;
                }
            }
        } else if (row == PICK_OTHERS_ROW && scale != ALL_NOTES) {
            others_play = !others_play;
        } else {
            continue;
        }
        draw_scale_picker();
    }
}

/* The keys: fast multi-finger touch, played by on_fingers. */
static void enter_keys(QueueHandle_t touch_queue)
{
    full_redraw();
    xQueueReset(touch_queue);
    keys_live = true;
    cyd_touch_set_fast(true);
}

static void leave_keys(void)
{
    keys_live = false;
    cyd_touch_set_fast(false);
    keys_all_notes_off();
    sustain = false;
}

static void setup(void)
{
    voice_colors[VOICE_PIANO] = cyd_rgb(255, 150, 30);
    voice_colors[VOICE_ORGAN] = cyd_rgb(240, 70, 60);
    voice_colors[VOICE_STRINGS] = cyd_rgb(70, 210, 100);
    voice_colors[VOICE_SYNTH] = cyd_rgb(220, 90, 230);
    voice_colors[VOICE_PLUCK] = cyd_rgb(240, 210, 40);
    voice_colors[VOICE_BELL] = cyd_rgb(40, 210, 230);
    voice_colors[VOICE_CHIP] = cyd_rgb(110, 140, 255);
    voice_colors[VOICE_PATCH] = cyd_rgb(255, 90, 150);
    instrument = synth_instrument(voice_kind, styles[voice_kind]);
    loop_white = cyd_rgb(150, 200, 255);
    loop_black = cyd_rgb(50, 110, 200);
    layout_keys();
    saved_bpm = changed_bpm = dk_tempo();
}

/* Runs the keys screen until its DRUM button is tapped. */
void keys_screen(QueueHandle_t touch_queue)
{
    static bool started;
    if (!started) {
        started = true;
        setup();
    }
    cyd_touch_set_tap_callback(on_tap, NULL);
    cyd_touch_set_fingers_callback(on_fingers, NULL);
    enter_keys(touch_queue);
    int drawn_base = base_note;
    int drawn_instrument = instrument;
    while (true) {
        if (music_out_check_lost()) {
            speaker_lost_notice = true;
        }
        save_tempo_when_settled();
        looper_state_t state;
        looper_get_state(&state);
        cyd_touch_point_t point;
        TickType_t wait = pdMS_TO_TICKS(REFRESH_MS);
        while (xQueueReceive(touch_queue, &point, wait) == pdTRUE) {
            wait = 0;
            int row = point.y / FH;
            int column = point.x / FW;
            if (point.y >= KEYS_TOP) {
                continue; /* came before the keys went live */
            }
            if (row == 0 && in_span(MENU_SPAN, column)) {
                leave_keys();
                run_menu(touch_queue);
                enter_keys(touch_queue);
                break;
            }
            if (row == 0 && in_span(SWITCH_SPAN, column)) {
                leave_keys();
                cyd_touch_set_fingers_callback(NULL, NULL);
                cyd_touch_set_tap_callback(NULL, NULL);
                return;
            }
            if (row == LOOP_ROW) {
                /* The loop row opens the Piano Roll too. */
                leave_keys();
                cyd_touch_set_fingers_callback(NULL, NULL);
                cyd_touch_set_tap_callback(NULL, NULL);
                dk_next_screen = DK_ROLL;
                return;
            }
            if (row == 2 && in_span(SCALE_SPAN, column)) {
                leave_keys();
                run_scale_picker(touch_queue);
                enter_keys(touch_queue);
                break;
            }
            if (row == 0) {
                tap_transport(column, &state);
            } else if (row == 1) {
                tap_sound(column, &state);
            } else if (row == 2) {
                tap_octave(point.x);
            }
        }
        check_style_hold();
        if (tone_instrument >= 0) {
            leave_keys();
            run_tone(touch_queue);
            enter_keys(touch_queue);
            continue;
        }
        /* An octave or voice change recolors or renumbers every key. */
        if (base_note != drawn_base || instrument != drawn_instrument) {
            memset(drawn_keys, KEY_NOT_DRAWN, sizeof(drawn_keys));
            drawn_base = base_note;
            drawn_instrument = instrument;
        }
        looper_get_state(&state);
        take_heard_notes(&state);
        refresh_transport(&state);
        refresh_sound(&state);
        refresh_loop(&state);
        refresh_map();
        refresh_keys();
        if (wait == 0) {
            vTaskDelay(1); /* taps came in: still let the idle task run */
        }
    }
}

/* The style the keys play, for notes drawn in the Piano Roll. */
int keys_current_instrument(void)
{
    return instrument;
}

/* The keys' settings menu, which SYNTH's MENU opens too. */
void keys_menu(QueueHandle_t touch_queue)
{
    run_menu(touch_queue);
}

/* The same menu for the Piano Roll's MENU, named for the roll. */
void roll_menu(QueueHandle_t touch_queue)
{
    menu_from_roll = true;
    run_menu(touch_queue);
    menu_from_roll = false;
}

/* Makes chosen the keys' style (voice and style together), for the
   Piano Roll's INST. */
void keys_select_instrument(int chosen)
{
    int voice = synth_instrument_voice(chosen);
    for (int style = 0; style < synth_style_count(voice); ++style) {
        if (synth_instrument(voice, style) == chosen) {
            voice_kind = voice;
            styles[voice] = style;
            instrument = chosen;
            return;
        }
    }
}
