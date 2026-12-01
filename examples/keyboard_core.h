/*
  keyboard_core.h - shared, platform-agnostic logic for the SDLop
  "tilt-to-joystick" on-screen keyboard demo.

  This header has ZERO dependency on SDL, Vulkan, or any OS API: it only
  takes plain floats (tilt_x/tilt_y, already derived from whatever sensor
  or input source the caller has) and a boolean "confirm" (fire) signal,
  and produces a list of colored rectangles ("quads") in a normalized
  0..1 x 0..1 layout space for the caller to rasterize however it likes.

  This is the one piece of code shared verbatim between the desktop
  Vulkan demo (examples/keyboard_demo.c) and the Android Vulkan demo
  (examples/android_vulkan_window/android_vulkan_window.c): the tilt
  navigation, key layout, text buffer and quad generation are identical
  on both platforms. Only how tilt_x/tilt_y are obtained (a real
  SDL_Sensor accelerometer on Android; a real accelerometer OR a
  synthetic uinput one driven by arrow keys on desktop) and how the quad
  list gets turned into a Vulkan draw call differ per platform.

  Not part of the SDLop library itself - example-only code.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef KEYBOARD_CORE_H
#define KEYBOARD_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdio.h>

#include "keyboard_font5x7.h"

#define KBC_MAX_KEYS   48
#define KBC_MAX_TEXT   128
#define KBC_MAX_QUADS  8192

/* Tilt tuning. tilt_x/tilt_y are expected roughly in -1..1 after the
 * caller normalizes its raw sensor reading (see keyboard_demo.c /
 * android_vulkan_window.c for the exact conversion from m/s^2). */
#define KBC_DEADZONE        0.35f
#define KBC_INITIAL_DELAY   0.45f /* seconds before the first repeat move */
#define KBC_REPEAT_DELAY    0.16f /* seconds between subsequent repeat moves */

typedef struct { float x, y, w, h, r, g, b, a; } KBCQuad;

typedef enum { KBC_DIR_NONE, KBC_DIR_UP, KBC_DIR_DOWN, KBC_DIR_LEFT, KBC_DIR_RIGHT } KBCDir;

typedef enum { KBC_KEY_CHAR, KBC_KEY_SPACE, KBC_KEY_BACKSPACE, KBC_KEY_ENTER } KBCKeyKind;

typedef struct {
    float cx, cy;     /* center, in 0..1 layout space */
    float w, h;        /* size, in 0..1 layout space */
    KBCKeyKind kind;
    char label[4];      /* up to 3 chars + NUL, e.g. "A", "SPC", "DEL", "ENT" */
    char ch;            /* character produced for KBC_KEY_CHAR */
} KBCKey;

typedef struct {
    KBCKey keys[KBC_MAX_KEYS];
    int num_keys;
    int selected;

    char text[KBC_MAX_TEXT];
    int text_len;

    /* raw (smoothed) tilt, for the on-screen joystick indicator */
    float tilt_x, tilt_y;

    /* discrete-move repeat state machine */
    KBCDir active_dir;
    float move_timer;

    bool prev_confirm;

    /* bumped once per ENTER ("submit"), so the caller can log the line */
    char last_submitted[KBC_MAX_TEXT];
    int submit_count;

    KBCQuad quads[KBC_MAX_QUADS];
    int num_quads;
} KBCState;

static inline void kbc_push_quad(KBCState *s, float x, float y, float w, float h,
                                  float r, float g, float b, float a)
{
    if (s->num_quads >= KBC_MAX_QUADS) {
        return;
    }
    KBCQuad *q = &s->quads[s->num_quads++];
    q->x = x; q->y = y; q->w = w; q->h = h;
    q->r = r; q->g = g; q->b = b; q->a = a;
}

static inline void kbc_add_key(KBCState *s, float cx, float cy, float w, float h,
                                KBCKeyKind kind, const char *label, char ch)
{
    if (s->num_keys >= KBC_MAX_KEYS) {
        return;
    }
    KBCKey *k = &s->keys[s->num_keys++];
    k->cx = cx; k->cy = cy; k->w = w; k->h = h;
    k->kind = kind;
    k->ch = ch;
    snprintf(k->label, sizeof(k->label), "%s", label);
}

static inline void kbc_init(KBCState *s)
{
    memset(s, 0, sizeof(*s));

    static const char *rows[] = {
        "1234567890",
        "QWERTYUIOP",
        "ASDFGHJKL",
        "ZXCVBNM",
    };
    static const float row_indent[] = { 0.0f, 0.0f, 0.05f, 0.10f };
    static const float row_width[]  = { 1.0f, 1.0f, 0.90f, 0.70f };

    const float top = 0.30f;      /* keyboard panel starts here (0..1 y) */
    const float bottom = 0.98f;
    const int num_rows = 5;       /* 4 letter/number rows + 1 bottom row */
    const float row_h = (bottom - top) / num_rows;

    for (int r = 0; r < 4; r++) {
        const char *row = rows[r];
        int n = (int)strlen(row);
        float key_w = row_width[r] / n;
        float cy = top + row_h * (r + 0.5f);
        for (int i = 0; i < n; i++) {
            float cx = row_indent[r] + key_w * (i + 0.5f);
            char label[2] = { row[i], 0 };
            kbc_add_key(s, cx, cy, key_w * 0.92f, row_h * 0.85f,
                        KBC_KEY_CHAR, label, row[i]);
        }
    }

    /* Bottom row: BACKSPACE, SPACE (wide), ENTER */
    {
        float cy = top + row_h * 4.5f;
        kbc_add_key(s, 0.15f, cy, 0.26f, row_h * 0.85f, KBC_KEY_BACKSPACE, "DEL", 0);
        kbc_add_key(s, 0.50f, cy, 0.40f, row_h * 0.85f, KBC_KEY_SPACE, "SPC", ' ');
        kbc_add_key(s, 0.85f, cy, 0.26f, row_h * 0.85f, KBC_KEY_ENTER, "ENT", 0);
    }

    s->selected = 0;
    s->active_dir = KBC_DIR_NONE;
}

static inline void kbc_append_char(KBCState *s, char c)
{
    if (s->text_len < KBC_MAX_TEXT - 1) {
        s->text[s->text_len++] = c;
        s->text[s->text_len] = 0;
    }
}

/* Nearest-neighbor focus navigation: among all keys other than the current
 * one, pick the closest key that lies roughly (within ~70 degrees) in the
 * requested direction. This is the same heuristic TV/console D-pad menu
 * navigation uses, and tolerates the keyboard's ragged row lengths (shorter
 * rows, the indented bottom row) without any hardcoded row/col table. */
static inline void kbc_move(KBCState *s, KBCDir dir)
{
    float dirx = 0.0f, diry = 0.0f;
    switch (dir) {
        case KBC_DIR_UP:    diry = -1.0f; break;
        case KBC_DIR_DOWN:  diry =  1.0f; break;
        case KBC_DIR_LEFT:  dirx = -1.0f; break;
        case KBC_DIR_RIGHT: dirx =  1.0f; break;
        default: return;
    }

    KBCKey *cur = &s->keys[s->selected];
    float best_score = 1e9f;
    int best = -1;
    for (int i = 0; i < s->num_keys; i++) {
        if (i == s->selected) continue;
        KBCKey *k = &s->keys[i];
        float dx = k->cx - cur->cx, dy = k->cy - cur->cy;
        float dist = sqrtf(dx * dx + dy * dy);
        if (dist < 1e-5f) continue;
        float ndx = dx / dist, ndy = dy / dist;
        float align = ndx * dirx + ndy * diry; /* cos(angle) to desired dir */
        if (align < 0.35f) continue;           /* outside a ~70 deg cone */
        float score = dist * (1.6f - align);   /* prefer close + well-aligned */
        if (score < best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best >= 0) {
        s->selected = best;
    }
}

/* tilt_x, tilt_y: roughly -1..1 (already normalized by the caller).
 * confirm: current state of the "fire" input (tap / click / button).
 * dt: seconds since the previous call. */
static inline void kbc_update(KBCState *s, float tilt_x, float tilt_y, bool confirm, float dt)
{
    s->tilt_x = tilt_x;
    s->tilt_y = tilt_y;

    KBCDir dir = KBC_DIR_NONE;
    if (fabsf(tilt_x) > fabsf(tilt_y)) {
        if (tilt_x > KBC_DEADZONE) dir = KBC_DIR_RIGHT;
        else if (tilt_x < -KBC_DEADZONE) dir = KBC_DIR_LEFT;
    } else {
        if (tilt_y > KBC_DEADZONE) dir = KBC_DIR_DOWN;
        else if (tilt_y < -KBC_DEADZONE) dir = KBC_DIR_UP;
    }

    if (dir == KBC_DIR_NONE) {
        s->active_dir = KBC_DIR_NONE;
        s->move_timer = 0.0f;
    } else if (dir != s->active_dir) {
        kbc_move(s, dir);
        s->active_dir = dir;
        s->move_timer = KBC_INITIAL_DELAY;
    } else {
        s->move_timer -= dt;
        if (s->move_timer <= 0.0f) {
            kbc_move(s, dir);
            s->move_timer = KBC_REPEAT_DELAY;
        }
    }

    bool confirm_edge = confirm && !s->prev_confirm;
    s->prev_confirm = confirm;
    if (confirm_edge) {
        KBCKey *k = &s->keys[s->selected];
        switch (k->kind) {
            case KBC_KEY_CHAR:
                kbc_append_char(s, k->ch);
                break;
            case KBC_KEY_SPACE:
                kbc_append_char(s, ' ');
                break;
            case KBC_KEY_BACKSPACE:
                if (s->text_len > 0) {
                    s->text[--s->text_len] = 0;
                }
                break;
            case KBC_KEY_ENTER:
                snprintf(s->last_submitted, sizeof(s->last_submitted), "%s", s->text);
                s->submit_count++;
                s->text_len = 0;
                s->text[0] = 0;
                break;
        }
    }
}

static inline void kbc_emit_text(KBCState *s, const char *text, float cx, float cy,
                                  float glyph_w, float glyph_h,
                                  float r, float g, float b, float a)
{
    int len = (int)strlen(text);
    if (len == 0) return;
    float adv = glyph_w * 1.25f;
    float total_w = len * adv - glyph_w * 0.25f;
    float start_x = cx - total_w / 2.0f;
    float px_w = glyph_w / KBFONT_W;
    float px_h = glyph_h / KBFONT_H;

    for (int i = 0; i < len; i++) {
        const uint8_t *rows = kbfont_glyph((char)toupper((unsigned char)text[i]));
        float gx0 = start_x + i * adv;
        if (!rows) continue;
        for (int ry = 0; ry < KBFONT_H; ry++) {
            uint8_t row = rows[ry];
            for (int cxp = 0; cxp < KBFONT_W; cxp++) {
                if ((row >> (KBFONT_W - 1 - cxp)) & 1) {
                    kbc_push_quad(s,
                                  gx0 + cxp * px_w,
                                  cy - glyph_h / 2.0f + ry * px_h,
                                  px_w * 1.1f, px_h * 1.1f,
                                  r, g, b, a);
                }
            }
        }
    }
}

/* Fills s->quads[0..num_quads) with the full frame: keyboard panel, each
 * key's background + label, the selected key's highlight, the typed-text
 * strip, and a small joystick (tilt) indicator. Layout space is 0..1 x
 * 0..1; the caller maps that to its own window/NDC coordinates. */
static inline void kbc_build_quads(KBCState *s)
{
    s->num_quads = 0;

    /* keyboard panel background */
    kbc_push_quad(s, 0.0f, 0.28f, 1.0f, 0.72f, 0.07f, 0.09f, 0.16f, 1.0f);

    for (int i = 0; i < s->num_keys; i++) {
        KBCKey *k = &s->keys[i];
        bool sel = (i == s->selected);

        float r = 0.16f, g = 0.19f, b = 0.26f;
        if (k->kind != KBC_KEY_CHAR) { r = 0.14f; g = 0.22f; b = 0.24f; }

        if (sel) {
            /* glow border: slightly larger quad behind, mint/teal accent */
            kbc_push_quad(s, k->cx - k->w / 2.0f - 0.006f, k->cy - k->h / 2.0f - 0.006f,
                          k->w + 0.012f, k->h + 0.012f,
                          0.25f, 0.85f, 0.75f, 1.0f);
        }
        kbc_push_quad(s, k->cx - k->w / 2.0f, k->cy - k->h / 2.0f, k->w, k->h, r, g, b, 1.0f);

        float glyph_h = k->h * 0.5f;
        float glyph_w = glyph_h * (KBFONT_W / (float)KBFONT_H);
        float lr = sel ? 0.05f : 0.92f, lg = sel ? 0.05f : 0.92f, lb = sel ? 0.05f : 0.95f;
        kbc_emit_text(s, k->label, k->cx, k->cy, glyph_w, glyph_h, lr, lg, lb, 1.0f);
    }

    /* typed-text strip along the top */
    kbc_push_quad(s, 0.02f, 0.02f, 0.96f, 0.14f, 0.03f, 0.04f, 0.08f, 1.0f);
    if (s->text_len > 0) {
        const char *shown = s->text;
        int max_chars = 22;
        if (s->text_len > max_chars) {
            shown = s->text + (s->text_len - max_chars);
        }
        kbc_emit_text(s, shown, 0.5f, 0.09f, 0.03f, 0.06f, 0.9f, 0.95f, 1.0f, 1.0f);
    }

    /* joystick (tilt) indicator, top-right corner */
    {
        float bx = 0.86f, by = 0.03f, bs = 0.11f;
        kbc_push_quad(s, bx, by, bs, bs, 0.03f, 0.04f, 0.08f, 1.0f);
        float dot_r = 0.018f;
        float dx = bx + bs / 2.0f + (s->tilt_x * 0.5f) * (bs / 2.0f - dot_r);
        float dy = by + bs / 2.0f + (s->tilt_y * 0.5f) * (bs / 2.0f - dot_r);
        kbc_push_quad(s, dx - dot_r, dy - dot_r, dot_r * 2.0f, dot_r * 2.0f,
                      0.95f, 0.75f, 0.2f, 1.0f);
    }
}

#endif /* KEYBOARD_CORE_H */
