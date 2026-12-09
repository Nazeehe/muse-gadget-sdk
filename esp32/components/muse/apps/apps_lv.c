/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "apps_lv.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_BENCH
#include "muse_bench_mem.h"
#include "muse_frame_stats.h"
#endif

#include "apps_canvas.h"
#include "apps_icons.h"
#include "apps_json.h"
#include "apps_pkg.h"
#include "apps_port.h"
#include "apps_rt.h"

/* The apply step, the layer and the cards over it; apps_lv.h has the contract. All of it runs on the LVGL task. */

LV_FONT_DECLARE(apps_digits_48)
LV_FONT_DECLARE(apps_digits_96)

static const char *TAG = "muse_apps";

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#define SCREEN_PX 466
#define SCREEN_R 233
#define IMAGE_HEADER 12  /* the first bytes of a .bin file: an lv_image_header_t */

#define LOCK_MS 2
#define SLOW_US 2000
#define SLOW_LOG_US 1000000  /* a slow pass is logged at most this often */
#if CONFIG_MUSE_BENCH
#define BENCH_SECOND_US 1000000  /* the apply summary's second */
#define SLOW_FRAME_MS 50         /* a frame after motion, or a refresh's own work, longer than this is a slow frame */
#define SLOW_FRAME_REST_MS 1000  /* a frame this long ends a rest: never slow for its time alone */
#endif

/* The bits that name a group of properties (and SCROLL, a w:scroll_to), as opposed to CREATE and DELETE. */
#define GROUPS (APPS_DIRTY_GEOM | APPS_DIRTY_STYLE | APPS_DIRTY_TEXT | APPS_DIRTY_VALUE | APPS_DIRTY_EVENTS | APPS_DIRTY_SCROLL | \
                APPS_DIRTY_DRAW)

/* A scroll box's scrollbar (LV_PART_SCROLLBAR), which lv_obj_remove_style_all took off with the theme's: a thin white bar at 40%,
 * rounded at its ends. And the y w:scroll_to("end") asks LVGL for, which lv_obj_scroll_to_y bounds to the bottom of the content. */
#define SCROLLBAR_W 4
#define SCROLLBAR_COLOR 0xFFFFFF
#define SCROLLBAR_OPA LV_OPA_40
#define SCROLL_END_Y LV_COORD_MAX

_Static_assert(sizeof(lv_image_header_t) == IMAGE_HEADER, "an image's header is the first 12 bytes of its file");

/* A widget's image: an asset's index, or APPS_UI_ASSETS_MAX + a runtime image's slot (apps_ui.h). */
#define IMAGES_ALL (APPS_UI_ASSETS_MAX + APPS_RT_IMAGES_MAX)
_Static_assert(APPS_RT_IMAGES_MAX < 255, "a record keeps a runtime image's slot + 1 in a byte");
_Static_assert(APPS_UI_SLOTS <= 0xFFFF, "a slot goes in 16 bits of a callback's user data");

/* What the pass knows of one slot's object. Slots are the table's, so a record says nothing the table has not
 * said once: the kind, gen and parent the object was made for, to tell a slot that is still that widget from one
 * that is not. */
typedef struct {
    lv_obj_t *obj;     /* NULL: the slot has no object */
    lv_obj_t *label;   /* a button's text; the button itself is obj */
    uint16_t gen;
    int16_t up;        /* the parent's slot + 1; 0: the layer */
    uint8_t kind;
    bool subscribed;   /* the touch callbacks are on obj */
    bool recolored;    /* an A8 image has the white recolor on it */
    uint8_t spin;      /* an image's: the turns a minute its spin animation runs at; 0: it has none */
    uint8_t runtime;   /* an image's: 1 + the slot of the runtime image its src was last set to; 0: none (a package image's) */
    uint32_t rotation_sets;  /* an image's: the widget's rotation_sets when its angle was last applied */
    bool capped;       /* an image's: cap_turn is on obj */
    float reach;       /* a turned image's: how far from its centre its picture draws, in px on the screen; 0: no cap */
    bool scrolls;      /* a box's: it was made scrollable up and down (scroll = "y") */
    bool notes_press;  /* a box's: on_app_press is on obj (from its first scroll = "y" on, once) */
    uint8_t layout, items, gap, pad;  /* a box's: what was last applied of them (a new object's: none, start, 0, 0) */
    uint32_t scroll_sets;  /* a box's: the widget's scroll_sets when its last scroll_to was applied, or dropped */
    /* What apply_style last gave LVGL of the widget's style (perf plan Task 4's PF2 b): a setter is called only for a value that
     * differs from it, since LVGL's setters don't compare (each one refreshes the style: an invalidation, and for a font, a
     * text_align or a border a layout, which measures a label's text again). styled false: nothing yet, so every one is set (a new
     * object). */
    bool styled;
    bool hidden, wrap;
    uint8_t opacity, font, text_align, border, thickness;
    int16_t radius;
    uint32_t color, bg, border_color, track_color;
    int16_t image;    /* an image's: the src and scale its picture was set from, */
    uint16_t scale;
    bool turned;      /* and whether it turned (a rotation or spin not 0) when its reach was worked out */
    uint16_t cv_w, cv_h;  /* a canvas's: the size its pixels were made for (0: none yet), */
    bool cv_argb;         /* and whether they are ARGB8888 (bg "none") rather than RGB565 */
    uint32_t cv_bg;       /* and the bg they were last filled with */
} node_t;

/* The records of the app on the layer, and the descriptors its images are drawn from: one block, from the apps'
 * heap (PSRAM on the device, so it takes no internal RAM), made by the first pass that has a table, with the lock
 * given back (the heap is not used under it), and freed by apps_lv_reset. */
#define CV_DROP_MAX (2 * APPS_UI_SLOTS)  /* a canvas lets go of at most one block in a pass (its old pixels, or its last as it goes) */
typedef struct {
    node_t node[APPS_UI_SLOTS];
    lv_image_dsc_t image[IMAGES_ALL];  /* per asset, then per runtime image's slot; data NULL until first drawn */
    uint32_t drawn;                    /* the runtime images the objects draw from, a bit a slot: the pass's report */
    /* The canvases' blocks (canvas_blocks), which the heap gives and takes only with the lock given back: */
    void *cv_ready[APPS_UI_SLOTS];          /* pixels made after a pass asked for them, for the slot's canvas at the next pass */
    uint32_t cv_ready_bytes[APPS_UI_SLOTS];
    uint32_t cv_want[APPS_UI_SLOTS];        /* the bytes of pixels the slot's canvas asked for in the last pass (0: none) */
    void *drop[CV_DROP_MAX];                /* blocks let go of in a pass, under the lock: freed after it */
    int n_drop;
    uint8_t *scratch;                       /* the drawing's scratch (draw_canvas), kept for the next draw */
    size_t scratch_bytes;
} state_t;

static lv_obj_t *s_layer;
static apps_ui_t *s_ui;          /* the app's table: written with the UI lock held, and read only with it held */
static state_t *s_state;
static apps_lv_event_cb_t s_event_cb;
static void (*s_close_cb)(void);
static volatile bool s_front;
/* Where the touch now down on the layer went down, for the edge's close (on_gesture), noted at the PRESSED of whatever on the layer took
 * it (note_app_press); and the layer's resets, one up at each apps_lv_reset and apps_lv_build, with the count it went down at, so a press
 * from before the last reset (on the bare layer, which a reset leaves) is told from the app's own. The LVGL task's plain data, in PSRAM
 * (no internal RAM); not the launcher's C.press, which its card's touches keep. */
static EXT_RAM_BSS_ATTR struct {
    lv_point_t at;
    uint32_t reset;   /* resets, when it went down */
    uint32_t resets;
} s_press;
static bool s_reject_logged;     /* the app's first reject is in the log */
static int64_t s_slow_next_log;  /* the esp_timer time a slow pass may be logged from (0: any) */
static uint32_t s_slow_unlogged; /* slow passes since the last line, and the longest of them */
static int64_t s_slow_worst_us;

static volatile uint32_t s_applies, s_skips, s_rejects, s_refused, s_slow;
/* The call-end poll (apps_lv_set_poll_cb, perf plan Task 4's PF1 a, ruling P12), and the display's refresh timer a pass that changed
 * something makes ready (taken at apps_lv_build: the display outlives the layer). The LVGL task's. */
static EXT_RAM_BSS_ATTR struct {
    lv_timer_t *timer;  /* made at the first apps_lv_poll(true) and kept; paused while off */
    void (*cb)(void);   /* what it runs: the app task's apply step, which calls apps_lv_apply when a call has ended */
} s_poll;
static lv_timer_t *s_refr_timer;
/* The images whose spin animates now: one up as an animation starts, one down in its deleted callback, which LVGL calls however it
 * goes (apps_lv's delete, or its object's). The LVGL task's alone; read by apps_lv_stats on any task. */
static EXT_RAM_BSS_ATTR volatile uint32_t s_spinning;

/* The cards' parent (made at the first show): the screen the layer is on. The cards themselves are with the launcher, below. */
static lv_obj_t *s_screen;
static void forget_cards(void);

/*
 * The canvas (apps_lv.h): the layer and the cards are SCREEN_PX square, centred on the screen, and on a round screen of another
 * size scaled about their centre to fit it (s_canvas_scale, 256 for none). Their objects keep the canvas's coordinates offset by
 * where the square starts (lv_obj_get_coords), and a touch is read on the screen: to_canvas brings it into the canvas, 0 to 465.
 */
static int32_t s_canvas_scale = LV_SCALE_NONE;

static void fit_canvas(lv_obj_t *obj) {
    if (s_canvas_scale == LV_SCALE_NONE) {
        lv_obj_set_size(obj, lv_pct(100), lv_pct(100));  /* the screen is the canvas */
        return;
    }
    lv_obj_set_size(obj, SCREEN_PX, SCREEN_PX);
    lv_obj_align(obj, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_transform_pivot_x(obj, SCREEN_R, LV_PART_MAIN);
    lv_obj_set_style_transform_pivot_y(obj, SCREEN_R, LV_PART_MAIN);
    lv_obj_set_style_transform_scale_x(obj, s_canvas_scale, LV_PART_MAIN);
    lv_obj_set_style_transform_scale_y(obj, s_canvas_scale, LV_PART_MAIN);
}

/* Where a canvas object (the layer or a card) starts on the screen, unscaled: its objects' coordinates are offset by it. */
static lv_point_t canvas_origin(const lv_obj_t *obj) {
    if (s_canvas_scale == LV_SCALE_NONE || obj == NULL) {
        return (lv_point_t){0, 0};
    }
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return (lv_point_t){a.x1, a.y1};
}

/* A point as an input device reads it, on obj's canvas. */
static lv_point_t to_canvas(const lv_obj_t *obj, lv_point_t p) {
    if (s_canvas_scale == LV_SCALE_NONE || obj == NULL) {
        return p;
    }
    lv_obj_transform_point(obj, &p, LV_OBJ_POINT_TRANSFORM_FLAG_INVERSE);
    const lv_point_t o = canvas_origin(obj);
    return (lv_point_t){p.x - o.x, p.y - o.y};
}

void apps_lv_to_screen(int32_t *x, int32_t *y) {
    if (s_canvas_scale == LV_SCALE_NONE || s_layer == NULL) {
        return;
    }
    const lv_point_t o = canvas_origin(s_layer);
    lv_point_t p = {o.x + *x, o.y + *y};
    lv_obj_transform_point(s_layer, &p, LV_OBJ_POINT_TRANSFORM_FLAG_NONE);
    *x = p.x;
    *y = p.y;
}
/* The board's frame pairing (apps_lv_set_pairing_cb): the callback, whether it was last told on, and the display its refreshes are
 * followed on. The LVGL task's. */
static void (*s_pairing_cb)(bool on);
static bool s_paired;
static lv_display_t *s_pairing_display;
static void watch_spin(lv_obj_t *screen);
#if CONFIG_MUSE_BENCH
static void watch_frames(lv_obj_t *screen);
static void watch_scroll_end(lv_obj_t *obj);
#endif

/* One pass: what it works on and what it found. */
typedef struct {
    apps_ui_t *ui;
    state_t *st;
    bool changed;            /* LVGL was called for a widget: lay out and write back */
    bool recoloured;         /* the layer's background was set: nothing to lay out, but a frame to draw */
    uint32_t rejects, refused;
    bool cv_wants;           /* a canvas waits for a block (cv_want, scratch_want): canvas_blocks makes them after the pass */
    size_t scratch_want;     /* the scratch the biggest drawing that waited for it needs */
    int reject_slot;         /* the first slot dropped, or -1 */
    const char *reject_why;
#if CONFIG_MUSE_BENCH
    int64_t layout_us, writeback_us;  /* the bench's slow pass: write_back's layout, and the rest of it */
    uint32_t creates, texts, styles;  /* the objects made, the texts set and the styles applied */
#endif
} pass_t;

#if CONFIG_MUSE_BENCH
/*
 * The bench's apply summary (apps_lv_bench_tick, perf plan Task 2): the second's counts, the pass's and the frame's. The LVGL task's,
 * but dump_pending_us, which the app task writes with the UI lock held (apps_lv_bench_dump_hold) and a pass takes in under it.
 */
static EXT_RAM_BSS_ATTR struct {
    bool second;                /* a second runs: an app is in front */
    int64_t since_us;           /* its start */
    uint32_t calls_at;          /* the app task's calls ended at its start */
    uint32_t applies, skips_in_call, skips_lock_busy, refr;
    int64_t pass_us, pass_max_us;   /* the passes' time in the second, and the longest */
    int64_t gap_max_us;         /* the most between the ends of two passes that changed something */
    bool changed_seen;          /* a pass changed something since the app came in front, */
    int64_t changed_at_us;      /* and the last one ended then */
    uint32_t dump_max_us;       /* the longest dump hold taken in, this second */
    uint32_t dump_pending_us;   /* the longest told since a pass last took them in */
    uint32_t frame_applies;     /* the passes since the last refresh, and their time: the slow frame's */
    int64_t frame_apply_us;
    uint32_t forced;            /* the forced passes of the second (apps_lv_bench_forced) */
} s_bench;
/* The app's calls that have ended since boot, by kind (apps_lv_bench_call_ended): the app task's alone to write, a word each, read by
 * the slow frame on the LVGL task. */
static EXT_RAM_BSS_ATTR volatile uint32_t s_ended[APPS_LV_CALL_KINDS];

/* The slow pass's phases: visits (the deletes, the visits and what came before them), the layout, the write-back (the scrolls and
 * every widget's place and overflow), and what the pass made, set and styled. The longest slow pass's since the last line. */
typedef struct {
    int64_t visits_us, layout_us, writeback_us;
    uint32_t creates, texts, styles;
} phases_t;
static EXT_RAM_BSS_ATTR phases_t s_slow_phases;
#endif

typedef enum { MADE, REFUSED, BAD } made_t;

/* ---- Mappings ---- */

static const lv_font_t *font_of(uint8_t font) {
    switch (font) {
        case APPS_FONT_SANS14: return &lv_font_montserrat_14;
        case APPS_FONT_SANS16: return &lv_font_montserrat_16;
        case APPS_FONT_SANS28: return &lv_font_montserrat_28;
        case APPS_FONT_MONO8: return &lv_font_unscii_8;
        case APPS_FONT_MONO16: return &lv_font_unscii_16;
        case APPS_FONT_DIGITS48: return &apps_digits_48;
        case APPS_FONT_DIGITS96: return &apps_digits_96;
        case APPS_FONT_SANS20:
        default: return &lv_font_montserrat_20;
    }
}

static lv_align_t align_of(uint8_t align) {
    static const lv_align_t map[] = {LV_ALIGN_CENTER,      LV_ALIGN_TOP_MID,      LV_ALIGN_BOTTOM_MID,
                                     LV_ALIGN_LEFT_MID,    LV_ALIGN_RIGHT_MID,    LV_ALIGN_TOP_LEFT,
                                     LV_ALIGN_TOP_RIGHT,   LV_ALIGN_BOTTOM_LEFT,  LV_ALIGN_BOTTOM_RIGHT};
    return align < ARRAY_LEN(map) ? map[align] : LV_ALIGN_CENTER;
}

static lv_text_align_t text_align_of(uint8_t align) {
    static const lv_text_align_t map[] = {LV_TEXT_ALIGN_LEFT, LV_TEXT_ALIGN_CENTER, LV_TEXT_ALIGN_RIGHT};
    return align < ARRAY_LEN(map) ? map[align] : LV_TEXT_ALIGN_CENTER;
}

static lv_color_t colour(uint32_t rgb) {
    return lv_color_hex(rgb & 0xFFFFFF);
}

static int32_t radius_of(int16_t radius) {
    return radius < 0 ? LV_RADIUS_CIRCLE : radius;
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

/* ---- Re-validation ---- */

/* Whether the widget's image is one of the asset table that apps_image_check passes; its size (from the file's header)
 * goes to *iw and *ih (either may be NULL). */
static bool image_size(const pass_t *p, const apps_widget_t *w, uint16_t *iw, uint16_t *ih) {
    const apps_asset_t *asset = apps_ui_asset(p->ui, w->image);
    return asset != NULL && w->image < IMAGES_ALL && apps_image_check(asset->data, asset->len, iw, ih, NULL, 0);
}

/* Why the widget at slot can't be given to LVGL, or NULL when it can. This is the table's invariants (apps_ui.h)
 * checked again, field by field, because LVGL asserts abort() and a loop here would hang the UI. The text is
 * read at most APPS_UI_TEXT_MAX + 1 bytes in. */
static const char *check_widget(const pass_t *p, int slot, const apps_widget_t *w) {
    if (w->kind > APPS_W_CANVAS) {
        return "kind";
    }
    if (w->kind == APPS_W_CANVAS && (w->w <= 0 || w->h <= 0)) {
        return "canvas size";
    }

    /* The parent chain: alive boxes, at most APPS_UI_BOX_DEPTH_MAX of them, and a box counts itself (the rule of
     * apps_ui.h: a box has at most APPS_UI_BOX_DEPTH_MAX - 1 boxes above it, any other widget at most
     * APPS_UI_BOX_DEPTH_MAX), so it is walked in at most one step more than that and a loop ends in a reject. */
    if (w->parent < -1 || w->parent >= APPS_UI_SLOTS || w->parent == slot) {
        return "parent";
    }
    int boxes = w->kind == APPS_W_BOX;
    for (int up = w->parent; up != -1;) {
        const apps_widget_t *a = apps_ui_slot(p->ui, up);
        if (a == NULL || !a->alive || a->kind != APPS_W_BOX || ++boxes > APPS_UI_BOX_DEPTH_MAX || a->parent < -1) {
            return "parent";
        }
        up = a->parent;
    }

    if (w->x < -SCREEN_PX || w->x > SCREEN_PX || w->y < -SCREEN_PX || w->y > SCREEN_PX) {
        return "position";
    }
    if (w->w != -1 && (w->w < 1 || w->w > SCREEN_PX)) {
        return "width";
    }
    if (w->h != -1 && (w->h < 1 || w->h > SCREEN_PX)) {
        return "height";
    }
    if (w->align > APPS_ALIGN_BOTTOM_RIGHT) {
        return "align";
    }
    if (w->opacity > 100) {
        return "opacity";
    }
    if (w->font > APPS_FONT_DIGITS96) {
        return "font";
    }
    if (w->text_align > 2) {
        return "text_align";
    }
    if (w->color > 0xFFFFFF || w->border_color > 0xFFFFFF || w->track_color > 0xFFFFFF ||
        (w->bg > 0xFFFFFF && w->bg != APPS_COLOR_NONE)) {
        return "colour";
    }
    if (w->radius < -1 || w->radius > SCREEN_R) {
        return "radius";
    }
    if (w->border > 20) {
        return "border";
    }
    if (w->thickness < 1 || w->thickness > 64) {
        return "thickness";
    }
    if (w->scale < 10 || w->scale > 400) {
        return "scale";
    }
    if (w->rotation < 0 || w->rotation > 359) {
        return "rotation";
    }
    if (w->spin > APPS_SPIN_RPM_MAX) {
        return "spin";
    }
    if (w->events > (APPS_UI_TAP | APPS_UI_LONG_PRESS | APPS_UI_PRESS | APPS_UI_RELEASE | APPS_UI_SWIPE)) {
        return "events";
    }
    if (w->scroll > APPS_SCROLL_Y || w->layout > APPS_LAYOUT_COLUMN || w->items > APPS_ITEMS_END) {
        return "layout";
    }
    if (w->gap > APPS_UI_SPACE_MAX || w->pad > APPS_UI_SPACE_MAX) {
        return "space";
    }
    if (w->scroll_target != APPS_UI_SCROLL_END && (w->scroll_target < 0 || w->scroll_target > APPS_UI_SCROLL_MAX)) {
        return "scroll";
    }
    if (w->min < -APPS_UI_VALUE_MAX || w->min > APPS_UI_VALUE_MAX || w->max < -APPS_UI_VALUE_MAX ||
        w->max > APPS_UI_VALUE_MAX || w->value < -APPS_UI_VALUE_MAX || w->value > APPS_UI_VALUE_MAX) {
        return "range";
    }
    if (w->start_angle < 0 || w->start_angle > 360 || w->end_angle < 0 || w->end_angle > 360) {
        return "angle";
    }
    if ((w->kind == APPS_W_ARC || w->kind == APPS_W_BAR) && (w->min >= w->max || w->value < w->min || w->value > w->max)) {
        return "range";
    }

    if (w->text != NULL) {
        const unsigned char *text = (const unsigned char *)w->text;
        const unsigned char *end = memchr(text, '\0', APPS_UI_TEXT_MAX + 1);
        if (end == NULL) {
            return "text";
        }
        for (const unsigned char *c = text; c < end;) {
            if (*c < 0x80) {
                c++;
                continue;
            }
            int n = apps_json_utf8_len(c, end);
            if (n <= 0) {  /* not UTF-8, or cut short */
                return "text";
            }
            c += n;
        }
    }

    if (w->kind == APPS_W_IMAGE && !image_size(p, w, NULL, NULL)) {
        return "image";
    }
    return NULL;
}

static void reject(pass_t *p, int slot, const char *why) {
    p->rejects++;
    if (p->reject_slot < 0) {
        p->reject_slot = slot;
        p->reject_why = why;
    }
}

/* ---- Records ---- */

static bool record_fits(const node_t *n, const apps_widget_t *w) {
    return n->obj != NULL && n->kind == w->kind && n->gen == w->gen && n->up == w->parent + 1;
}

/* Forgets the record of slot and every record inside it: LVGL deletes a parent's children with it. Which are
 * inside is worked out before anything is cleared, from the records' own parents, and the walk is bounded so a
 * set of records that loops (it can't, from this code) still ends. */
static void forget(state_t *st, int slot) {
    bool inside[APPS_UI_SLOTS] = {false};
    for (int i = 0; i < APPS_UI_SLOTS; i++) {
        int cur = i;
        for (int steps = 0; steps <= APPS_UI_SLOTS && cur >= 0 && st->node[cur].obj != NULL; steps++) {
            if (cur == slot) {
                inside[i] = true;
                break;
            }
            cur = st->node[cur].up - 1;
        }
    }
    for (int i = 0; i < APPS_UI_SLOTS; i++) {
        if (inside[i]) {
            memset(&st->node[i], 0, sizeof st->node[i]);
        }
    }
}

/* ---- Making objects ---- */

/* The touch now pressing went down on the layer, or on an object in it: where (s_press). Called on the PRESSED of every object there that
 * LVGL can press: the layer itself, a widget with a handler (on_touch) and a box with scroll = "y" (on_app_press), the only ones that are
 * clickable, so every press on the layer is noted. */
static void note_app_press(void) {
    lv_indev_t *indev = lv_indev_active();
    if (indev != NULL) {
        lv_indev_get_point(indev, &s_press.at);
        s_press.at = to_canvas(s_layer, s_press.at);  /* in_left_edge is the canvas's */
        s_press.reset = s_press.resets;
    }
}

/* The PRESSED of the layer, and of a box with scroll = "y", which is clickable with no handler (style_box). */
static void on_app_press(lv_event_t *e) {
    (void)e;
    note_app_press();
}

static void on_touch(lv_event_t *e) {
    uint8_t bit = 0;
    switch (lv_event_get_code(e)) {
        case LV_EVENT_SHORT_CLICKED: bit = APPS_UI_TAP; break;
        case LV_EVENT_LONG_PRESSED: bit = APPS_UI_LONG_PRESS; break;
        case LV_EVENT_PRESSED:
            note_app_press();
            bit = APPS_UI_PRESS;
            break;
        case LV_EVENT_RELEASED:
        case LV_EVENT_PRESS_LOST: bit = APPS_UI_RELEASE; break;  /* the lift after lv_indev_wait_release */
        default: return;
    }
    apps_lv_event_cb_t cb = s_event_cb;
    if (cb != NULL) {
        uintptr_t user = (uintptr_t)lv_event_get_user_data(e);
        cb((uint16_t)(user & 0xFFFF), (uint16_t)((user >> 16) & 0xFFFF), bit);
    }
}

/* An arc turns its value to follow a finger on it. The app's value is the app's: stop the arc's own handling of a
 * press that moves (this runs before it, see LV_EVENT_PREPROCESS). That also keeps lv_arc's drag code from ever
 * running on an app's arc, and it divides by the radius: an arc with no w and h, or a side of 1 px, has a radius of 0
 * and is still pressable (its click area reaches past its box), so the second PRESSING of a drag would be a division
 * by zero, which is a CPU exception on the ESP32-S3. Don't drop this as cosmetic. */
static void on_arc_press(lv_event_t *e) {
    lv_event_stop_processing(e);
}

/* A bare object of the kind, with LVGL's own style taken off it (every value a widget shows is then set by the
 * pass, none is the theme's) and neither scrollable nor clickable. NULL when LVGL gives none. */
static void canvas_deleted(lv_event_t *e);

static lv_obj_t *new_object(uint8_t kind, lv_obj_t *parent, lv_obj_t **label) {
    lv_obj_t *obj = NULL;
    switch (kind) {
        case APPS_W_LABEL: obj = lv_label_create(parent); break;
        case APPS_W_BUTTON: obj = lv_button_create(parent); break;
        case APPS_W_BOX: obj = lv_obj_create(parent); break;
        case APPS_W_ARC: obj = lv_arc_create(parent); break;
        case APPS_W_BAR: obj = lv_bar_create(parent); break;
        case APPS_W_IMAGE: obj = lv_image_create(parent); break;
        case APPS_W_SPINNER: obj = lv_spinner_create(parent); break;  /* LVGL's own animation, with its defaults */
        case APPS_W_CANVAS: obj = lv_canvas_create(parent); break;    /* its pixels come with its first draw (draw_canvas) */
        default: break;
    }
    if (obj == NULL) {
        return NULL;
    }
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
#if CONFIG_MUSE_BENCH
    if (kind == APPS_W_BOX) {
        watch_scroll_end(obj);  /* once for the object, whatever its scroll is set to later */
    }
#endif
    if (kind == APPS_W_IMAGE) {
        /* In a box that is not its size an image is centred, and a scale is drawn about its middle: so a box of the
         * scaled size is exactly filled (apply_geom). That is LVGL's default for an image, said here because the
         * box depends on it. */
        lv_image_set_inner_align(obj, LV_IMAGE_ALIGN_CENTER);
    }
    if (kind == APPS_W_CANVAS) {
        lv_obj_add_event_cb(obj, canvas_deleted, LV_EVENT_DELETE, NULL);  /* its pixels go with it, however it goes */
    }
    if (kind == APPS_W_ARC) {
        lv_arc_set_rotation(obj, 270);  /* 0 is 12 o'clock, as for the app */
        lv_obj_remove_style(obj, NULL, LV_PART_KNOB);  /* no knob: there is nothing on it to grab */
    } else if (kind == APPS_W_SPINNER) {
        lv_obj_remove_style(obj, NULL, LV_PART_KNOB);  /* its rotation and angles are lv_spinner's own */
    } else if (kind == APPS_W_BUTTON) {
        lv_obj_t *text = lv_label_create(obj);
        if (text == NULL) {
            lv_obj_delete(obj);
            return NULL;
        }
        lv_obj_remove_style_all(text);
        lv_obj_remove_flag(text, LV_OBJ_FLAG_SCROLLABLE);
        lv_label_set_long_mode(text, LV_LABEL_LONG_MODE_CLIP);
        lv_obj_align(text, LV_ALIGN_CENTER, 0, 0);
        *label = text;
    }
    return obj;
}

/* The groups a new widget has to apply, whatever bits it came with. */
static uint32_t groups_of_new(const apps_widget_t *w) {
    uint32_t groups = APPS_DIRTY_GEOM | APPS_DIRTY_STYLE;
    if (w->kind == APPS_W_LABEL || w->kind == APPS_W_BUTTON) {
        groups |= APPS_DIRTY_TEXT;
    }
    if (w->kind == APPS_W_ARC || w->kind == APPS_W_BAR) {
        groups |= APPS_DIRTY_VALUE;
    }
    if (w->kind == APPS_W_CANVAS) {
        groups |= APPS_DIRTY_DRAW;
    }
    if (w->events != 0) {
        groups |= APPS_DIRTY_EVENTS;
    }
    return groups;
}

static made_t make_object(pass_t *p, int slot, int depth);

/* The object of the box at slot for a widget to go inside, made first when its CREATE is still pending (a box may
 * sit in a higher slot than what is in it). */
static made_t box_object(pass_t *p, int slot, int depth, lv_obj_t **out) {
    apps_widget_t *w = apps_ui_slot(p->ui, slot);
    const node_t *n = &p->st->node[slot];
    if (w == NULL || !w->alive || w->kind != APPS_W_BOX) {
        return BAD;
    }
    if ((w->dirty & APPS_DIRTY_CREATE) != 0) {
        /* Its own slot comes later in the pass (or came, and said no): a box that is bad is not made, and what is in it
         * is rejected for having no parent. */
        if (check_widget(p, slot, w) != NULL) {
            return BAD;
        }
        made_t made = make_object(p, slot, depth);
        if (made != MADE) {
            return made;
        }
    } else if (!record_fits(n, w)) {
        return BAD;
    }
    *out = n->obj;
    return MADE;
}

/*
 * Makes the object of the widget at slot, which is alive and has CREATE. REFUSED when it can't be made now (the
 * PSRAM is low, LVGL had none) and the bits are to stay; BAD when it can't be made at all. Only on MADE is CREATE
 * cleared, and the groups the widget has to apply are put in its bits, for its own visit (or the visit that is
 * under way) to apply. The caller has checked the widget, and box_object has checked a box made for what is in it.
 */
static made_t make_object(pass_t *p, int slot, int depth) {
    apps_widget_t *w = apps_ui_slot(p->ui, slot);
    node_t *n = &p->st->node[slot];
    if (w == NULL || !w->alive || (w->dirty & APPS_DIRTY_CREATE) == 0 || depth > APPS_UI_BOX_DEPTH_MAX + 1) {
        return BAD;
    }
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < APPS_LV_MIN_PSRAM) {
        return REFUSED;
    }
    if (n->obj != NULL) {
        /* An object of an app that was never reset (or a table that lost its way): it goes, with what is in it. */
        lv_obj_t *stale = n->obj;
        forget(p->st, slot);
        lv_obj_delete(stale);
        p->changed = true;
    }
    lv_obj_t *parent = s_layer;
    if (w->parent >= 0) {
        made_t made = box_object(p, w->parent, depth + 1, &parent);
        if (made != MADE) {
            return made;
        }
    }
    lv_obj_t *label = NULL;
    lv_obj_t *obj = new_object(w->kind, parent, &label);
    if (obj == NULL) {
        return REFUSED;
    }
    n->obj = obj;
    n->label = label;
    n->gen = w->gen;
    n->up = (int16_t)(w->parent + 1);
    n->kind = w->kind;
    n->subscribed = false;
    n->recolored = false;
    n->spin = 0;            /* a new image is at LVGL's angle, 0, and still */
    n->runtime = 0;
    n->rotation_sets = 0;
    n->capped = false;
    n->reach = 0;
    n->scrolls = false;     /* new_object made it neither scrollable nor laid out, with no padding */
    n->notes_press = false;
    n->layout = APPS_LAYOUT_NONE;
    n->items = APPS_ITEMS_START;
    n->gap = n->pad = 0;
    n->scroll_sets = 0;     /* a scroll_to made with the box is still to apply */
    n->styled = false;      /* new_object took every style off: the first STYLE sets them all */
    n->cv_w = n->cv_h = 0;  /* a new canvas has no pixels */
    n->cv_argb = false;
    n->cv_bg = 0;
    w->dirty = (w->dirty & ~(uint32_t)APPS_DIRTY_CREATE) | groups_of_new(w);
    p->changed = true;
#if CONFIG_MUSE_BENCH
    p->creates++;
#endif
    return MADE;
}

/* ---- Applying a group ---- */

/* One side of an image drawn at scale percent, to the nearest pixel and within the screen. */
static int32_t scaled_side(uint16_t side, uint16_t scale) {
    return clamp_i32((int32_t)(((uint32_t)side * scale + 50) / 100), 1, SCREEN_PX);
}

/*
 * LVGL lays an image out at its own size and draws a scale as a transform about the middle of its box, which never
 * changes the box. So for a side of a scaled image that the app left to the content, the box is made the size that is
 * drawn (new_object centres the image in it): align, x and y place what is on the screen, and the layout written back,
 * and the overflow, describe it. A side the app sized is its box, as for any widget.
 */
static void apply_geom(const pass_t *p, const apps_widget_t *w, lv_obj_t *obj) {
    int32_t width = w->w < 0 ? LV_SIZE_CONTENT : w->w, height = w->h < 0 ? LV_SIZE_CONTENT : w->h;
    if (w->kind == APPS_W_SPINNER) {  /* a ring has no content of its own: a side the app left out is APPS_SPINNER_SIDE */
        width = w->w < 0 ? APPS_SPINNER_SIDE : width;
        height = w->h < 0 ? APPS_SPINNER_SIDE : height;
    }
    uint16_t iw, ih;
    if (w->kind == APPS_W_IMAGE && w->scale != 100 && image_size(p, w, &iw, &ih)) {
        width = w->w < 0 ? scaled_side(iw, w->scale) : width;
        height = w->h < 0 ? scaled_side(ih, w->scale) : height;
    }
    lv_obj_set_size(obj, width, height);
    lv_obj_align(obj, align_of(w->align), w->x, w->y);
}

/* In the style helpers below, n is what was last set (node_t) and all says nothing was yet: each value is set when all, or when it
 * differs from n's. apply_style brings n up to date after them. */

/* A label's text, or a button's: its font and colour. A font set measures the text again (LVGL: LV_EVENT_STYLE_CHANGED). */
static void style_text(const apps_widget_t *w, const node_t *n, lv_obj_t *text, bool all) {
    if (all || n->font != w->font) {
        lv_obj_set_style_text_font(text, font_of(w->font), LV_PART_MAIN);
    }
    if (all || n->color != w->color) {
        lv_obj_set_style_text_color(text, colour(w->color), LV_PART_MAIN);
    }
}

/* The surface of a box or button: its fill, corners and border. */
static void style_surface(const apps_widget_t *w, const node_t *n, lv_obj_t *obj, bool all) {
    if (all || n->bg != w->bg) {
        if (w->bg == APPS_COLOR_NONE) {
            lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, LV_PART_MAIN);
        } else {
            lv_obj_set_style_bg_color(obj, colour(w->bg), LV_PART_MAIN);
            if (all || n->bg == APPS_COLOR_NONE) {
                lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, LV_PART_MAIN);
            }
        }
    }
    if (all || n->radius != w->radius) {
        lv_obj_set_style_radius(obj, radius_of(w->radius), LV_PART_MAIN);
    }
    if (all || n->border != w->border) {
        lv_obj_set_style_border_width(obj, w->border, LV_PART_MAIN);
    }
    if (all || n->border_color != w->border_color) {
        lv_obj_set_style_border_color(obj, colour(w->border_color), LV_PART_MAIN);
    }
}

/* How a button shows the finger on it: LVGL gives an object LV_STATE_PRESSED from the press to the release (or to a drag
 * that scrolls), and this style holds while it does. A background with a luma ((299 R + 587 G + 114 B) / 1000) under 128 is
 * dark and moves 30% of the way to white; a light one moves 30% of the way to black. A button with no background is filled
 * with its text colour at LV_OPA_30. Both properties are set every time, so a new background replaces the last one's. The
 * state change redraws the button only (lv_obj_refresh_style: it and its label). */
#define PRESSED_SHIFT_PCT 30
static void style_pressed(const apps_widget_t *w, lv_obj_t *obj) {
    const lv_style_selector_t pressed = LV_PART_MAIN | LV_STATE_PRESSED;
    if (w->bg == APPS_COLOR_NONE) {
        lv_obj_set_style_bg_color(obj, colour(w->color), pressed);
        lv_obj_set_style_bg_opa(obj, LV_OPA_30, pressed);
        return;
    }
    uint32_t r = (w->bg >> 16) & 0xFF, g = (w->bg >> 8) & 0xFF, b = w->bg & 0xFF;
    bool dark = (299 * r + 587 * g + 114 * b) / 1000 < 128;
    uint32_t c[3] = {r, g, b};
    for (int i = 0; i < 3; i++) {
        c[i] = dark ? c[i] + (255 - c[i]) * PRESSED_SHIFT_PCT / 100 : c[i] - c[i] * PRESSED_SHIFT_PCT / 100;
    }
    lv_obj_set_style_bg_color(obj, colour(c[0] << 16 | c[1] << 8 | c[2]), pressed);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, pressed);
}

/* A bar's track (LV_PART_MAIN) or its indicator: a filled, rounded bar. Its colour when all or recolour, its fill once (all), its
 * corners when all or reshape. */
static void style_bar_part(lv_obj_t *obj, uint32_t rgb, int32_t radius, lv_style_selector_t part, bool recolour, bool reshape,
                           bool all) {
    if (all || recolour) {
        lv_obj_set_style_bg_color(obj, colour(rgb), part);
    }
    if (all) {
        lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, part);
    }
    if (all || reshape) {
        lv_obj_set_style_radius(obj, radius, part);
    }
}

/* The descriptor an image of the table draws from, made over its file in place: the header is the file's first bytes, the pixels the
 * rest. */
static void fill_image_dsc(lv_image_dsc_t *dsc, const apps_asset_t *asset) {
    memcpy(&dsc->header, asset->data, sizeof dsc->header);
    /* Only premultiplied alpha means anything to an image drawn in place; the others say what the memory is
     * (ALLOCATED: an lv_draw_buf, which this isn't, so LVGL refuses the image and it never shows).
     * apps_image_check refuses them already: this keeps out of LVGL what the header said when it was
     * copied, which may not be what the check saw. */
    dsc->header.flags &= LV_IMAGE_FLAGS_PREMULTIPLIED;
    dsc->data_size = (uint32_t)(asset->len - IMAGE_HEADER);
    dsc->data = asset->data + IMAGE_HEADER;
    dsc->reserved = NULL;
    dsc->reserved_2 = NULL;
}

/*
 * How far from its centre a picture draws, in its own px: to the outer corner of its farthest pixel that isn't
 * transparent, by the alpha of an RGB565A8 picture (a plane after the colour, stride / 2 a row) or an A8 one. A
 * picture with no alpha, or whose alpha isn't all there, fills its rectangle to the corners. Each row is read from
 * both ends to its first pixel that shows.
 */
static float picture_reach(const lv_image_dsc_t *dsc) {
    uint32_t w = dsc->header.w, h = dsc->header.h, stride = dsc->header.stride;
    const uint8_t *alpha = NULL;
    if (dsc->header.cf == LV_COLOR_FORMAT_RGB565A8 && (uint64_t)stride * h + (uint64_t)(stride / 2) * h <= dsc->data_size) {
        alpha = dsc->data + (size_t)stride * h;
        stride /= 2;
    } else if (dsc->header.cf == LV_COLOR_FORMAT_A8 && (uint64_t)stride * h <= dsc->data_size) {
        alpha = dsc->data;
    }
    if (alpha == NULL || stride < w) {
        return sqrtf((float)w * w + (float)h * h) / 2;
    }
    uint32_t far = 0;  /* the farthest corner's (2 dx)^2 + (2 dy)^2, dx and dy its px from the centre */
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = alpha + (size_t)y * stride;
        uint32_t l = 0, r = w;
        while (l < w && row[l] == 0) {
            l++;
        }
        if (l == w) {
            continue;
        }
        while (row[r - 1] == 0) {
            r--;
        }
        /* The row's pixels that show lie in [l, r) and [y, y + 1): its corners farthest out are at those edges. */
        int32_t dl = abs((int32_t)(2 * l) - (int32_t)w), dr = abs((int32_t)(2 * r) - (int32_t)w);
        int32_t dt = abs((int32_t)(2 * y) - (int32_t)h), db = abs((int32_t)(2 * y + 2) - (int32_t)h);
        uint32_t dx = (uint32_t)(dl > dr ? dl : dr), dy = (uint32_t)(dt > db ? dt : db);
        far = dx * dx + dy * dy > far ? dx * dx + dy * dy : far;
    }
    return sqrtf((float)far) / 2;
}

/*
 * LV_EVENT_REFR_EXT_DRAW_SIZE of a turned image, after lv_image's own handler, which makes room past the box for the
 * box turned (and for a scaled image, the box scaled again): no more room than the picture draws in, and 2 px. LVGL
 * invalidates and draws a turned image within its box and that room, so a picture with a circle in its alpha redraws
 * its own square at each step of a spin, not the turned square around it, and nothing it draws is cut.
 */
static void cap_turn(lv_event_t *e) {
    uintptr_t slot = (uintptr_t)lv_event_get_user_data(e);
    lv_obj_t *obj = lv_event_get_target_obj(e);
    if (s_state == NULL || slot >= APPS_UI_SLOTS || s_state->node[slot].obj != obj || s_state->node[slot].reach <= 0) {
        return;
    }
    int32_t w = lv_obj_get_width(obj), h = lv_obj_get_height(obj);
    float room = s_state->node[slot].reach + 2 - (float)(w < h ? w : h) / 2;
    int32_t cap = room > 0 ? (int32_t)ceilf(room) : 0;
    int32_t *s = lv_event_get_param(e);
    if (*s > cap) {
        *s = cap;
    }
}

/* Whether an image's src or scale differs from what its picture was set from, or nothing was set yet: the picture is set again, and
 * its box laid out again (visit_live). */
static bool picture_changes(const apps_widget_t *w, const node_t *n) {
    return !n->styled || n->image != w->image || n->scale != w->scale;
}

/*
 * An image's picture: its descriptor, its scale and the A8 recolor, set only when picture_changes (a runtime image's slot holds the
 * same picture for as long as an object draws it: the runtime frees an image, and gives its slot to the next, only once the pass's
 * report says no object draws the slot, so the slot's index says the picture); and, turned, how far it draws (cap_turn), worked out
 * again with the picture or when whether it turns changes. True when that reach was worked out.
 */
static bool apply_image(pass_t *p, const apps_widget_t *w, node_t *n) {
    lv_obj_t *obj = n->obj;
    const apps_asset_t *asset = apps_ui_asset(p->ui, w->image);
    if (asset == NULL || w->image >= IMAGES_ALL) {
        return false;
    }
    lv_image_dsc_t *dsc = &p->st->image[w->image];
    bool turned = w->rotation != 0 || w->spin != 0;
    if (!picture_changes(w, n)) {
        if (turned == n->turned) {
            return false;
        }
        n->turned = turned;
        n->reach = turned ? picture_reach(dsc) * w->scale / 100 : 0;
        return true;
    }
    /* One descriptor per asset, and one per runtime image's slot: its header is the file's first bytes, the pixels are the rest,
     * in place. Made again each time it is set: a slot's next runtime image can be another picture in a block at the same
     * address. Every object that draws from a slot's descriptor draws its current image (the runtime frees an image, and gives
     * its slot to the next, only once no object draws the slot: the report, below). */
    fill_image_dsc(dsc, asset);
    lv_image_set_src(obj, dsc);
    n->runtime = w->image >= APPS_UI_ASSETS_MAX ? (uint8_t)(w->image - APPS_UI_ASSETS_MAX + 1) : 0;
    lv_image_set_scale(obj, (uint32_t)w->scale * 256 / 100);
    /* LVGL draws an A8 image as a mask filled with the image recolor, which is black unless it is set: nothing
     * on the layer's black. An app has no colour for an image, so white, in full. The other two formats have
     * colours of their own (and one that was A8 and is not now has the recolor taken off). */
    if (dsc->header.cf == LV_COLOR_FORMAT_A8) {
        lv_obj_set_style_image_recolor(obj, colour(0xFFFFFF), LV_PART_MAIN);
        lv_obj_set_style_image_recolor_opa(obj, LV_OPA_COVER, LV_PART_MAIN);
        n->recolored = true;
    } else if (n->recolored) {
        lv_obj_set_style_image_recolor_opa(obj, LV_OPA_TRANSP, LV_PART_MAIN);
        n->recolored = false;
    }
    n->image = w->image;
    n->scale = w->scale;
    n->turned = turned;
    n->reach = turned ? picture_reach(dsc) * w->scale / 100 : 0;
    return true;
}

/*
 * An image's angle (apps_lv.h, Images). rotation is the image's own lv_image_set_rotation, in 0.1 degrees, which LVGL draws as a
 * transform about its pivot, the image's centre by default (lv_image_constructor), as it draws a scale: no layer. A spin is one
 * animation of that angle with the image object for its var, so LVGL deletes it with the object (lv_obj_destructor), whatever deletes
 * that. Its path holds each angle for a step of at least APPS_SPIN_STEP_MS, and LVGL calls the exec callback only when the value
 * changes, so the angle changes at most once a step. Everything here, and the animation's callbacks, run on the LVGL task.
 */
static void spin_exec(void *obj, int32_t angle) {
    lv_image_set_rotation(obj, angle % 3600);
}

/* A turn of duration ms in duration / APPS_SPIN_STEP_MS whole steps of equal time (one at least), the angle held for each: the
 * steps of a turn are a whole number, so a turn's last ends where the next turn's first begins and the motion stays even. */
static int32_t spin_path(const lv_anim_t *a) {
    int32_t duration = a->duration > 0 ? a->duration : 1;
    int32_t steps = duration / APPS_SPIN_STEP_MS > 0 ? duration / APPS_SPIN_STEP_MS : 1;
    int32_t t = a->act_time < 0 ? 0 : a->act_time > duration ? duration : a->act_time;
    int32_t k = (int32_t)((int64_t)t * steps / duration);
    return a->start_value + (int32_t)((int64_t)(a->end_value - a->start_value) * k / steps);
}

static void spin_deleted(lv_anim_t *a) {
    (void)a;
    if (s_spinning > 0) {
        s_spinning--;
    }
}

/* A spin of obj from the angle `from` (0.1 degrees, 0..3599) at rpm turns a minute, clockwise, without end. False when LVGL made
 * none. */
static bool start_spin(lv_obj_t *obj, int32_t from, uint8_t rpm) {
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, spin_exec);
    lv_anim_set_values(&a, from, from + 3600);
    lv_anim_set_duration(&a, 60000u / rpm);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&a, spin_path);
    lv_anim_set_deleted_cb(&a, spin_deleted);
    if (lv_anim_start(&a) == NULL) {
        return false;
    }
    s_spinning++;
    return true;
}

/* Applies rotation and spin, by what the record says was applied: a set of rotation (rotation_sets moved) turns the image to it,
 * spinning or not; a spin goes on from the angle the image is at; a spin that stops leaves it there. A style change that is neither
 * does nothing here. */
static void apply_turn(const apps_widget_t *w, node_t *n) {
    bool turn = n->rotation_sets != w->rotation_sets;
    if (!turn && n->spin == w->spin) {
        return;
    }
    lv_obj_t *obj = n->obj;
    if (n->spin != 0) {
        lv_anim_delete(obj, spin_exec);  /* the angle stays where the spin got to */
        n->spin = 0;
    }
    if (turn) {
        lv_image_set_rotation(obj, (int32_t)w->rotation * 10);
        n->rotation_sets = w->rotation_sets;
    }
    if (w->spin != 0 && start_spin(obj, lv_image_get_rotation(obj), w->spin)) {
        n->spin = w->spin;
    }
}

/* ---- Canvases (apps_canvas.h) ----
 * A canvas's pixels are one block from the apps' heap, through the floor (apps_port_realloc), made for its size and bg when it is first
 * drawn and made again when either changes: RGB565 for an opaque bg, ARGB8888 for bg "none". The heap is never used with the UI lock
 * held, and the pass holds it: a pass that finds a canvas without the pixels it needs asks for them (cv_want) and leaves the canvas to
 * wait (DRAW kept); once the lock is given back canvas_blocks makes them (cv_ready) and the pass runs again, which puts them on the
 * canvas and draws it. Pixels let go of under the lock (the old ones, or the last ones as the object goes: canvas_deleted, on its
 * LV_EVENT_DELETE, however it is deleted) are dropped (drop_block) and freed after the pass. The drawing's scratch is kept in the
 * records the same way. Each draw fills the pixels with the bg and replays the whole list in order: LVGL draws rects, circles,
 * lines, arcs, texts and images into them through a layer, and apps_canvas_fill_poly fills polys and ellipses straight into the
 * pixels between layers, so what comes later still draws over what came before. The list was checked when the app gave it
 * (apps_ui.c); what LVGL is handed is bounded again here. */

/* A block let go of, freed once the lock is given back (canvas_blocks, or the records' end). With no records (an old screen's
 * objects, deleted after its layer's records went) nothing holds the lock, and it is freed now. */
static void drop_block(void *block) {
    if (block == NULL) {
        return;
    }
    if (s_state != NULL && s_state->n_drop < CV_DROP_MAX) {
        s_state->drop[s_state->n_drop++] = block;
        return;
    }
    apps_port_free(block);
}

static void canvas_deleted(lv_event_t *e) {
    lv_draw_buf_t *buf = lv_canvas_get_draw_buf(lv_event_get_target_obj(e));
    if (buf != NULL && buf->data != NULL) {
        void *data = buf->data;
        buf->data = NULL;
        drop_block(data);
    }
}

/* Whether the canvas has pixels for its size and bg. When it hasn't, a block of the right size made after the last pass becomes them
 * (its old ones dropped); with none, the pass asks for one and the canvas waits. */
static bool canvas_pixels(pass_t *p, int slot, const apps_widget_t *w, node_t *n) {
    bool argb = w->bg == APPS_COLOR_NONE;
    lv_draw_buf_t *have = lv_canvas_get_draw_buf(n->obj);
    if (have != NULL && have->data != NULL && n->cv_w == w->w && n->cv_h == w->h && n->cv_argb == argb) {
        return true;
    }
    lv_color_format_t cf = argb ? LV_COLOR_FORMAT_ARGB8888 : LV_COLOR_FORMAT_RGB565;
    uint32_t bytes = lv_draw_buf_width_to_stride((uint32_t)w->w, cf) * (uint32_t)w->h;
    state_t *st = p->st;
    if (st->cv_ready[slot] == NULL || st->cv_ready_bytes[slot] != bytes) {
        st->cv_want[slot] = bytes;
        p->cv_wants = true;
        return false;
    }
    void *old = have != NULL ? have->data : NULL;
    lv_canvas_set_buffer(n->obj, st->cv_ready[slot], w->w, w->h, cf);
    st->cv_ready[slot] = NULL;
    st->cv_ready_bytes[slot] = 0;
    drop_block(old);
    n->cv_w = (uint16_t)w->w;
    n->cv_h = (uint16_t)w->h;
    n->cv_argb = argb;
    return true;
}

/* After a pass, with the lock given back: the blocks it dropped are freed, a block made for a canvas that no longer asks for it is
 * freed, and those asked for are made (a refusal of the floor is counted, and the canvas asks again at the next pass). True when one
 * was made: the pass runs again at once, so what waited is drawn in this frame. */
static bool canvas_blocks(const pass_t *p) {
    state_t *st = s_state;
    if (st == NULL) {
        return false;
    }
    for (int i = 0; i < st->n_drop; i++) {
        apps_port_free(st->drop[i]);
    }
    st->n_drop = 0;
    bool made = false;
    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        if (st->cv_ready[slot] != NULL && st->cv_ready_bytes[slot] != st->cv_want[slot]) {
            apps_port_free(st->cv_ready[slot]);
            st->cv_ready[slot] = NULL;
            st->cv_ready_bytes[slot] = 0;
        }
        if (p != NULL && p->cv_wants && st->cv_want[slot] != 0 && st->cv_ready[slot] == NULL) {
            st->cv_ready[slot] = apps_port_realloc(NULL, st->cv_want[slot]);
            if (st->cv_ready[slot] != NULL) {
                st->cv_ready_bytes[slot] = st->cv_want[slot];
                made = true;
            } else {
                s_refused++;
            }
        }
    }
    if (p != NULL && p->scratch_want > st->scratch_bytes) {
        apps_port_free(st->scratch);
        st->scratch = apps_port_realloc(NULL, p->scratch_want);
        st->scratch_bytes = st->scratch != NULL ? p->scratch_want : 0;
        made = made || st->scratch != NULL;
        s_refused += st->scratch != NULL ? 0 : 1;
    }
    return made;
}

/* The records' end (apps_lv_reset, apps_lv_build): their canvases' blocks with them. The objects are gone first, their pixels
 * dropped. */
static void free_state(void) {
    if (s_state == NULL) {
        return;
    }
    memset(s_state->cv_want, 0, sizeof s_state->cv_want);
    (void)canvas_blocks(NULL);  /* the dropped blocks, and every one made and not yet used */
    apps_port_free(s_state->scratch);
    apps_port_free(s_state);
    s_state = NULL;
}

static lv_opa_t opa_of(uint8_t opacity) {
    return (lv_opa_t)((unsigned)(opacity > 100 ? 100 : opacity) * 255 / 100);
}

/* A command's points, in the list: NULL when they aren't all there (they always are, from apps_ui.c). */
static const int32_t *cmd_points(const apps_cv_list_t *list, const apps_cv_cmd_t *c, uint32_t least) {
    if (c->n_pts < least || c->pts > list->n_points || c->n_pts > list->n_points - c->pts) {
        return NULL;
    }
    return list->points + 2 * (size_t)c->pts;
}

static int32_t px_of(int32_t sub) {  /* 1/16 px to the nearest px */
    return sub >= 0 ? (sub + APPS_CV_SUBPX / 2) / APPS_CV_SUBPX : -((-sub + APPS_CV_SUBPX / 2) / APPS_CV_SUBPX);
}

#define DASH_PIECES_MAX 2048  /* the most dashes one dashed line draws */

static void draw_line_cmd(lv_layer_t *layer, const apps_cv_list_t *list, const apps_cv_cmd_t *c, lv_point_precise_t *scratch) {
    const int32_t *pts = cmd_points(list, c, 2);
    if (pts == NULL) {
        return;
    }
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = colour(c->color);
    d.opa = opa_of(c->opacity);
    d.width = c->width < 1 ? 1 : c->width > APPS_CV_WIDTH_MAX ? APPS_CV_WIDTH_MAX : c->width;
    d.round_start = d.round_end = c->rounded;
    if (c->dash > 0 && c->gap > 0) {
        /* Dashes along the whole line, in step across its corners: LVGL dashes only lines that are level or upright. */
        float on = (float)c->dash, period = (float)(c->dash + c->gap), at = 0;
        int pieces = 0;
        for (int i = 0; i + 1 < c->n_pts && pieces < DASH_PIECES_MAX; i++) {
            float x0 = (float)pts[2 * i] / APPS_CV_SUBPX, y0 = (float)pts[2 * i + 1] / APPS_CV_SUBPX;
            float x1 = (float)pts[2 * i + 2] / APPS_CV_SUBPX, y1 = (float)pts[2 * i + 3] / APPS_CV_SUBPX;
            float len = sqrtf((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
            if (len <= 0) {
                continue;
            }
            float t = 0;
            while (t < len && pieces < DASH_PIECES_MAX) {
                float phase = fmodf(at + t, period);
                float step = phase < on ? on - phase : period - phase;
                float t1 = t + step > len ? len : t + step;
                if (phase < on) {
                    d.p1.x = (int32_t)lroundf(x0 + (x1 - x0) * t / len);
                    d.p1.y = (int32_t)lroundf(y0 + (y1 - y0) * t / len);
                    d.p2.x = (int32_t)lroundf(x0 + (x1 - x0) * t1 / len);
                    d.p2.y = (int32_t)lroundf(y0 + (y1 - y0) * t1 / len);
                    lv_draw_line(layer, &d);
                    pieces++;
                }
                t = t1;
            }
            at += len;
        }
        return;
    }
    if (c->n_pts == 2 || scratch == NULL) {
        for (int i = 0; i + 1 < c->n_pts; i++) {  /* without the scratch a polyline goes a segment at a time */
            d.p1.x = px_of(pts[2 * i]);
            d.p1.y = px_of(pts[2 * i + 1]);
            d.p2.x = px_of(pts[2 * i + 2]);
            d.p2.y = px_of(pts[2 * i + 3]);
            lv_draw_line(layer, &d);
        }
        return;
    }
    for (int i = 0; i < c->n_pts; i++) {
        scratch[i].x = px_of(pts[2 * i]);
        scratch[i].y = px_of(pts[2 * i + 1]);
    }
    d.points = scratch;  /* lv_draw_line copies them */
    d.point_cnt = c->n_pts;
    lv_draw_line(layer, &d);
}

/* LVGL's arc angle (0 at 3 o'clock, clockwise) of a clock angle (0 at 12 o'clock, clockwise). */
static int32_t lv_angle(int32_t clock) {
    return (clock + 270) % 360;
}

static void draw_command(pass_t *p, lv_layer_t *layer, const apps_cv_list_t *list, const apps_cv_cmd_t *c, lv_point_precise_t *scratch) {
    lv_opa_t opa = opa_of(c->opacity);
    switch (c->op) {
        case APPS_CV_RECT:
        case APPS_CV_CIRCLE: {
            lv_area_t a;
            lv_draw_rect_dsc_t d;
            lv_draw_rect_dsc_init(&d);
            if (c->op == APPS_CV_RECT) {
                if (c->w <= 0 || c->h <= 0) {
                    return;
                }
                lv_area_set(&a, c->x, c->y, c->x + c->w - 1, c->y + c->h - 1);
                d.radius = c->radius < 0 ? LV_RADIUS_CIRCLE : c->radius;
            } else {
                if (c->r <= 0) {
                    return;
                }
                lv_area_set(&a, c->x - c->r, c->y - c->r, c->x + c->r - 1, c->y + c->r - 1);
                d.radius = LV_RADIUS_CIRCLE;
            }
            if (c->color == APPS_COLOR_NONE) {
                d.bg_opa = LV_OPA_TRANSP;
            } else {
                d.bg_opa = opa;
                d.bg_color = colour(c->color);
                if (c->op == APPS_CV_RECT && (c->grad == APPS_CV_GRAD_V || c->grad == APPS_CV_GRAD_H)) {
                    lv_color_t stops[2] = {colour(c->color), colour(c->color2)};
                    lv_grad_init_stops(&d.bg_grad, stops, NULL, NULL, 2);
                    if (c->grad == APPS_CV_GRAD_V) {
                        lv_grad_vertical_init(&d.bg_grad);
                    } else {
                        lv_grad_horizontal_init(&d.bg_grad);
                    }
                }
            }
            if (c->border > 0) {
                d.border_width = c->border > APPS_CV_WIDTH_MAX ? APPS_CV_WIDTH_MAX : c->border;
                d.border_color = colour(c->border_color);
                d.border_opa = opa;
            }
            lv_draw_rect(layer, &d, &a);
            return;
        }
        case APPS_CV_LINE:
            draw_line_cmd(layer, list, c, scratch);
            return;
        case APPS_CV_ARC: {
            if (c->r <= 0) {
                return;
            }
            lv_draw_arc_dsc_t d;
            lv_draw_arc_dsc_init(&d);
            d.center.x = c->x;
            d.center.y = c->y;
            d.radius = (uint16_t)c->r;
            d.width = c->width < 1 ? 1 : c->width > APPS_CV_WIDTH_MAX ? APPS_CV_WIDTH_MAX : c->width;
            d.color = colour(c->color);
            d.opa = opa;
            d.rounded = c->rounded;
            int32_t from = clamp_i32(c->start_angle, 0, 360), to = clamp_i32(c->end_angle, 0, 360);
            if (to - from >= 360 || from - to >= 360) {
                d.start_angle = 0;  /* the whole ring */
                d.end_angle = 360;
            } else if (from == to) {
                return;
            } else {
                d.start_angle = lv_angle(from);
                d.end_angle = lv_angle(to);
            }
            lv_draw_arc(layer, &d);
            return;
        }
        case APPS_CV_TEXT: {
            if (c->text >= list->text_bytes || memchr(list->texts + c->text, '\0', list->text_bytes - c->text) == NULL) {
                return;
            }
            const char *text = list->texts + c->text;
            if (text[0] == '\0') {
                return;
            }
            const lv_font_t *font = font_of(c->font);
            int32_t spacing = clamp_i32(c->spacing, -16, 64);
            lv_point_t size;
            lv_text_get_size(&size, text, font, spacing, 0, c->w > 0 ? c->w : LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            lv_area_t a;
            lv_area_set(&a, c->x, c->y, c->x + (c->w > 0 ? c->w : size.x) - 1, c->y + size.y - 1);
            lv_draw_label_dsc_t d;
            lv_draw_label_dsc_init(&d);
            d.text = text;  /* the list outlives the layer: it is drawn before this pass lets go of the lock */
            d.font = font;
            d.color = colour(c->color);
            d.opa = opa;
            d.letter_space = spacing;
            d.align = text_align_of(c->align);
            lv_draw_label(layer, &d, &a);
            return;
        }
        case APPS_CV_IMAGE: {
            const apps_asset_t *asset = apps_ui_asset(p->ui, c->image);
            uint16_t iw, ih;
            if (asset == NULL || c->image < 0 || c->image >= APPS_UI_ASSETS_MAX ||
                !apps_image_check(asset->data, asset->len, &iw, &ih, NULL, 0)) {
                return;
            }
            lv_image_dsc_t *dsc = &p->st->image[c->image];
            fill_image_dsc(dsc, asset);
            lv_draw_image_dsc_t d;
            lv_draw_image_dsc_init(&d);
            d.src = dsc;
            d.opa = opa;
            uint32_t scale = (uint32_t)clamp_i32(c->scale, 10, 400) * 256 / 100;
            d.scale_x = d.scale_y = (int32_t)scale;
            d.pivot.x = d.pivot.y = 0;  /* scaled about its top left, which stays at x, y */
            if (dsc->header.cf == LV_COLOR_FORMAT_A8) {  /* a mask: white, as a ui.image draws it */
                d.recolor = colour(0xFFFFFF);
                d.recolor_opa = LV_OPA_COVER;
            }
            lv_area_t a;
            lv_area_set(&a, c->x, c->y, c->x + iw - 1, c->y + ih - 1);
            lv_draw_image(layer, &d, &a);
            return;
        }
        default:
            return;
    }
}

/* A poly or an ellipse, straight into the pixels (no layer is open). */
static void fill_shape(const apps_cv_list_t *list, const apps_cv_cmd_t *c, lv_draw_buf_t *buf, bool argb, void *poly_scratch,
                       int32_t *ellipse) {
    if (poly_scratch == NULL || c->color == APPS_COLOR_NONE) {
        return;
    }
    const int32_t *pts;
    int n;
    if (c->op == APPS_CV_ELLIPSE) {
        if (c->w <= 0 || c->h <= 0) {
            return;
        }
        n = apps_canvas_ellipse(ellipse, c->x, c->y, c->w, c->h);
        pts = ellipse;
    } else {
        pts = cmd_points(list, c, 3);
        n = c->n_pts;
        if (pts == NULL) {
            return;
        }
    }
    apps_canvas_fill_poly(buf->data, (int)buf->header.stride, (int)buf->header.w, (int)buf->header.h, argb, pts, n, c->color & 0xFFFFFF,
                          opa_of(c->opacity), poly_scratch);
}

/* The scratch a draw of the list into a canvas w px wide needs: the longest polyline's points, the biggest poly's crossings with
 * the rows' coverage, and an ellipse's points. *line_bytes and *ellipse_bytes say where the parts start. */
static size_t scratch_of(const apps_cv_list_t *list, int32_t w, size_t *line_bytes, size_t *ellipse_bytes) {
    uint32_t line_pts = 0, poly_pts = APPS_CV_ELLIPSE_POINTS_MAX;
    uint32_t n_cmds = list->n < APPS_CV_CMDS_MAX ? list->n : APPS_CV_CMDS_MAX;
    for (uint32_t i = 0; i < n_cmds; i++) {
        const apps_cv_cmd_t *c = &list->cmds[i];
        if (c->op == APPS_CV_LINE && c->n_pts > line_pts) {
            line_pts = c->n_pts;
        } else if (c->op == APPS_CV_POLY && c->n_pts > poly_pts) {
            poly_pts = c->n_pts;
        }
    }
    *line_bytes = (size_t)line_pts * sizeof(lv_point_precise_t);
    *ellipse_bytes = (size_t)APPS_CV_ELLIPSE_POINTS_MAX * 2 * sizeof(int32_t);
    return *line_bytes + *ellipse_bytes + apps_canvas_poly_scratch((int)poly_pts, (int)w);
}

/*
 * The canvas's pixels for what the widget is now: when draw (a c:draw, or a new canvas) or when its size or bg changed since they
 * were drawn, they are filled with its bg and its list is drawn over it. False when the pixels or the scratch it needs aren't there
 * yet: the pass has asked for them, the caller keeps DRAW, and the slot comes again.
 */
static bool draw_canvas(pass_t *p, int slot, const apps_widget_t *w, node_t *n, bool draw) {
    bool argb = w->bg == APPS_COLOR_NONE;
    if (!draw && n->cv_w == w->w && n->cv_h == w->h && n->cv_argb == argb && n->cv_bg == w->bg) {
        return true;  /* a move, or a style that isn't the pixels' */
    }
    const apps_cv_list_t *list = w->drawing;
    size_t line_bytes = 0, ellipse_bytes = 0;
    size_t need = list != NULL ? scratch_of(list, w->w, &line_bytes, &ellipse_bytes) : 0;
    bool ready = true;
    if (need > p->st->scratch_bytes) {
        p->scratch_want = need > p->scratch_want ? need : p->scratch_want;
        p->cv_wants = true;
        ready = false;
    }
    if (!canvas_pixels(p, slot, w, n) || !ready) {
        return false;
    }
    lv_obj_t *obj = n->obj;
    lv_canvas_fill_bg(obj, colour(argb ? 0 : w->bg), argb ? LV_OPA_TRANSP : LV_OPA_COVER);
    n->cv_bg = w->bg;
    lv_draw_buf_t *buf = lv_canvas_get_draw_buf(obj);
    if (list != NULL && buf != NULL) {
        uint8_t *scratch = p->st->scratch;
        lv_point_precise_t *line_scratch = line_bytes > 0 ? (lv_point_precise_t *)scratch : NULL;
        int32_t *ellipse = (int32_t *)(scratch + line_bytes);
        void *poly_scratch = scratch + line_bytes + ellipse_bytes;
        uint32_t n_cmds = list->n < APPS_CV_CMDS_MAX ? list->n : APPS_CV_CMDS_MAX;
        lv_layer_t layer;
        bool open = false;
        for (uint32_t i = 0; i < n_cmds; i++) {
            const apps_cv_cmd_t *c = &list->cmds[i];
            if (c->op == APPS_CV_POLY || c->op == APPS_CV_ELLIPSE) {
                if (open) {
                    lv_canvas_finish_layer(obj, &layer);  /* what came before is in the pixels first */
                    open = false;
                }
                fill_shape(list, c, buf, argb, poly_scratch, ellipse);
                continue;
            }
            if (!open) {
                lv_canvas_init_layer(obj, &layer);
                open = true;
            }
            draw_command(p, &layer, list, c, line_scratch);
        }
        if (open) {
            lv_canvas_finish_layer(obj, &layer);
        }
    }
    lv_obj_invalidate(obj);
    return true;
}

static lv_flex_align_t items_of(uint8_t items) {
    static const lv_flex_align_t map[] = {LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END};
    return items < ARRAY_LEN(map) ? map[items] : LV_FLEX_ALIGN_START;
}

/*
 * A box's scroll, layout, gap, pad and items, each called only when it differs from what the record says was applied. scroll = "y"
 * makes it scrollable up and down only, with LVGL's own scrollbar while its content is taller (AUTO), styled here (the theme's went
 * with lv_obj_remove_style_all), and the elastic edge and the throw lv_obj_constructor gave it; it is clickable whatever its
 * handlers, so a drag that begins on its own area finds it (LVGL's hit test passes over an object that isn't), and its press is noted for
 * the layer's swipe (on_app_press, once for the object, however often its scroll goes off and on). "none" brings the
 * content back to the top first, and leaves it clickable only for a handler. layout = "column" is LVGL's flex column (it sets
 * LV_LAYOUT_FLEX), the children across the box by items; "none" is no layout, which puts them back by their align, x and y. gap is
 * the column's pad_row, pad the four sides' padding (their declared setters: pad_all is inline).
 */
static void style_box(const apps_widget_t *w, node_t *n) {
    lv_obj_t *obj = n->obj;
    bool scrolls = w->scroll == APPS_SCROLL_Y;
    if (scrolls && !n->scrolls) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scroll_dir(obj, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_AUTO);
        lv_obj_set_style_width(obj, SCROLLBAR_W, LV_PART_SCROLLBAR);
        lv_obj_set_style_bg_color(obj, colour(SCROLLBAR_COLOR), LV_PART_SCROLLBAR);
        lv_obj_set_style_bg_opa(obj, SCROLLBAR_OPA, LV_PART_SCROLLBAR);
        lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, LV_PART_SCROLLBAR);
        lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
        if (!n->notes_press) {
            lv_obj_add_event_cb(obj, on_app_press, LV_EVENT_PRESSED, NULL);
            n->notes_press = true;
        }
    } else if (!scrolls && n->scrolls) {
        lv_obj_scroll_to_y(obj, 0, LV_ANIM_OFF);
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
        if (w->events == 0) {
            lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
        }
    }
    n->scrolls = scrolls;

    if (w->layout == APPS_LAYOUT_COLUMN && (n->layout != APPS_LAYOUT_COLUMN || n->items != w->items)) {
        if (n->layout != APPS_LAYOUT_COLUMN) {
            lv_obj_set_flex_flow(obj, LV_FLEX_FLOW_COLUMN);
        }
        /* items is the track's place too: a column is one track, as wide as its widest child, so the track goes across the box
         * as each child goes across the track, and a child lands at the box's start, middle or end (lv_flex.c place_content). */
        lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_START, items_of(w->items), items_of(w->items));
    } else if (w->layout == APPS_LAYOUT_NONE && n->layout != APPS_LAYOUT_NONE) {
        lv_obj_set_layout(obj, LV_LAYOUT_NONE);
    }
    n->layout = w->layout;
    n->items = w->items;
    if (n->gap != w->gap) {
        lv_obj_set_style_pad_row(obj, w->gap, LV_PART_MAIN);
        n->gap = w->gap;
    }
    if (n->pad != w->pad) {
        lv_obj_set_style_pad_top(obj, w->pad, LV_PART_MAIN);
        lv_obj_set_style_pad_bottom(obj, w->pad, LV_PART_MAIN);
        lv_obj_set_style_pad_left(obj, w->pad, LV_PART_MAIN);
        lv_obj_set_style_pad_right(obj, w->pad, LV_PART_MAIN);
        n->pad = w->pad;
    }
}

/*
 * The STYLE group: only what differs from what was last set (node_t), every value for a new object. A font, a text_align or a wrap set
 * measures a label's text again (in LVGL: the first two by LV_EVENT_STYLE_CHANGED, the last by lv_label_set_long_mode), whether its
 * text is set again or not (Review Focus 3); a colour alone measures nothing.
 */
static void apply_style(pass_t *p, const apps_widget_t *w, node_t *n) {
    lv_obj_t *obj = n->obj;
    bool all = !n->styled;
    if (all || n->hidden != w->hidden) {
        if (w->hidden) {
            lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (all || n->opacity != w->opacity) {
        lv_obj_set_style_opa(obj, (lv_opa_t)((unsigned)w->opacity * 255 / 100), LV_PART_MAIN);
    }
    switch (w->kind) {
        case APPS_W_LABEL:
            style_text(w, n, obj, all);
            if (all || n->text_align != w->text_align) {
                lv_obj_set_style_text_align(obj, text_align_of(w->text_align), LV_PART_MAIN);
            }
            if (all || n->wrap != w->wrap) {
                lv_label_set_long_mode(obj, w->wrap ? LV_LABEL_LONG_MODE_WRAP : LV_LABEL_LONG_MODE_CLIP);
            }
            break;
        case APPS_W_BUTTON:
            style_surface(w, n, obj, all);
            /* The pressed fill follows the background, and the text colour when there is none. */
            if (all || n->bg != w->bg || (w->bg == APPS_COLOR_NONE && n->color != w->color)) {
                style_pressed(w, obj);
            }
            style_text(w, n, n->label, all);  /* the text is the button's label's */
            break;
        case APPS_W_BOX:
            style_surface(w, n, obj, all);
            style_box(w, n);
            break;
        case APPS_W_ARC:
        case APPS_W_SPINNER: {
            bool thick = all || n->thickness != w->thickness;
            if (thick) {
                lv_obj_set_style_arc_width(obj, w->thickness, LV_PART_MAIN);
            }
            if (all || n->track_color != w->track_color) {
                lv_obj_set_style_arc_color(obj, colour(w->track_color), LV_PART_MAIN);
            }
            if (thick) {
                lv_obj_set_style_arc_width(obj, w->thickness, LV_PART_INDICATOR);
            }
            if (all || n->color != w->color) {
                lv_obj_set_style_arc_color(obj, colour(w->color), LV_PART_INDICATOR);
            }
            break;
        }
        case APPS_W_BAR: {
            bool reshape = n->radius != w->radius;
            style_bar_part(obj, w->track_color, radius_of(w->radius), LV_PART_MAIN, n->track_color != w->track_color, reshape, all);
            style_bar_part(obj, w->color, radius_of(w->radius), LV_PART_INDICATOR, n->color != w->color, reshape, all);
            break;
        }
        case APPS_W_IMAGE: {
            bool reached = apply_image(p, w, n);
            apply_turn(w, n);  /* the object's own angle, whatever its picture's descriptor came from */
            if (n->reach > 0 && !n->capped) {
                lv_obj_add_event_cb(obj, cap_turn, LV_EVENT_REFR_EXT_DRAW_SIZE, (void *)(uintptr_t)(n - p->st->node));
                n->capped = true;
            }
            if (n->capped && reached) {
                /* The room for this picture, at this scale, now. A turn alone needs none: lv_image_set_rotation sends for it
                 * itself. */
                lv_obj_refresh_ext_draw_size(obj);
            }
            break;
        }
        default:
            break;
    }
    n->styled = true;
    n->hidden = w->hidden;
    n->wrap = w->wrap;
    n->opacity = w->opacity;
    n->font = w->font;
    n->text_align = w->text_align;
    n->border = w->border;
    n->thickness = w->thickness;
    n->radius = w->radius;
    n->color = w->color;
    n->bg = w->bg;
    n->border_color = w->border_color;
    n->track_color = w->track_color;
}

static void apply_text(const apps_widget_t *w, const node_t *n) {
    lv_obj_t *label = w->kind == APPS_W_BUTTON ? n->label : w->kind == APPS_W_LABEL ? n->obj : NULL;
    if (label != NULL) {
        lv_label_set_text(label, w->text != NULL ? w->text : "");
    }
}

static void apply_value(const apps_widget_t *w, lv_obj_t *obj) {
    if (w->kind == APPS_W_ARC) {
        lv_arc_set_range(obj, w->min, w->max);
        lv_arc_set_bg_angles(obj, w->start_angle, w->end_angle);
        lv_arc_set_value(obj, w->value);
    } else if (w->kind == APPS_W_BAR) {
        lv_bar_set_range(obj, w->min, w->max);
        lv_bar_set_value(obj, w->value, LV_ANIM_OFF);
    }
}

static void apply_events(int slot, const apps_widget_t *w, node_t *n) {
    if (w->events == 0) {
        if (w->scroll != APPS_SCROLL_Y) {  /* a scroll box takes a drag on it with no handler (style_box) */
            lv_obj_remove_flag(n->obj, LV_OBJ_FLAG_CLICKABLE);
        }
        return;
    }
    if (!n->subscribed) {
        /* The slot and gen the widget was made for travel with the callback: the app's side drops a touch whose
         * widget is gone, and an object can't send one once it is deleted. SHORT_CLICKED is the tap; CLICKED also
         * follows a long press. PRESS_LOST is what the lift sends instead of RELEASED once a swipe has taken the touch
         * (lv_indev_wait_release), and it is the app's release: a press is never left open. */
        void *user = (void *)(uintptr_t)((uint32_t)slot | ((uint32_t)w->gen << 16));
        lv_obj_add_event_cb(n->obj, on_touch, LV_EVENT_SHORT_CLICKED, user);
        lv_obj_add_event_cb(n->obj, on_touch, LV_EVENT_LONG_PRESSED, user);
        lv_obj_add_event_cb(n->obj, on_touch, LV_EVENT_PRESSED, user);
        lv_obj_add_event_cb(n->obj, on_touch, LV_EVENT_RELEASED, user);
        lv_obj_add_event_cb(n->obj, on_touch, LV_EVENT_PRESS_LOST, user);
        if (w->kind == APPS_W_ARC || w->kind == APPS_W_SPINNER) {  /* a spinner is an lv_arc: the same guard */
            lv_obj_add_event_cb(n->obj, on_arc_press, (lv_event_code_t)(LV_EVENT_PRESSING | LV_EVENT_PREPROCESS), NULL);
        }
        n->subscribed = true;
    }
    lv_obj_add_flag(n->obj, LV_OBJ_FLAG_CLICKABLE);
}

/* ---- The slots ---- */

/* Whether an object that is to be deleted in this pass holds the one at slot: an ancestor (by the table, which
 * keeps a deleted widget's parent for this) that is dead, waiting for its delete, and has an object. LVGL
 * deletes what is inside with it, so a call for the inner one would be on an object that is gone. */
static bool inside_pending_delete(const pass_t *p, int slot) {
    const apps_widget_t *w = apps_ui_slot(p->ui, slot);
    int up = w != NULL ? w->parent : -1;
    for (int steps = 0; up >= 0 && steps <= APPS_UI_BOX_DEPTH_MAX + 1; steps++) {
        const apps_widget_t *a = apps_ui_slot(p->ui, up);
        if (a == NULL) {
            break;
        }
        if (!a->alive && (a->dirty & APPS_DIRTY_DELETE) != 0 && p->st->node[up].obj != NULL) {
            return true;
        }
        up = a->parent;
    }
    return false;
}

/* A slot that is not alive and has bits: a delete (and its object, if it has one, goes), or bits that only a live
 * widget has (dropped, counted). */
static void visit_dead(pass_t *p, int slot, apps_widget_t *w) {
    if ((w->dirty & ~(uint32_t)APPS_DIRTY_DELETE) != 0) {
        reject(p, slot, "bits of a dead widget");
    }
    if ((w->dirty & APPS_DIRTY_DELETE) != 0) {
        node_t *n = &p->st->node[slot];
        lv_obj_t *obj = n->obj;
        if (obj != NULL) {
            bool covered = inside_pending_delete(p, slot);
            forget(p->st, slot);
            if (!covered) {
                lv_obj_delete(obj);
                p->changed = true;
            }
        }
    }
    w->dirty = 0;
}

static void visit_live(pass_t *p, int slot, apps_widget_t *w) {
    node_t *n = &p->st->node[slot];
    const char *why = check_widget(p, slot, w);
    if (why == NULL && (w->dirty & APPS_DIRTY_DELETE) != 0) {
        why = "delete of a live widget";
    }
    if (why == NULL && (w->dirty & APPS_DIRTY_CREATE) == 0 && !record_fits(n, w)) {
        why = "no object of this widget";
    }
    if (why != NULL) {
        reject(p, slot, why);
        w->dirty = 0;
        return;
    }

    if ((w->dirty & APPS_DIRTY_CREATE) != 0) {
        made_t made = make_object(p, slot, 0);
        if (made == REFUSED) {
            p->refused++;  /* the bits stay: the slot comes again */
            return;
        }
        if (made == BAD) {
            reject(p, slot, "no parent object");
            w->dirty = 0;
            return;
        }
    }
    uint32_t todo = w->dirty & GROUPS;
    if (w->kind == APPS_W_IMAGE && (todo & APPS_DIRTY_STYLE) != 0 && picture_changes(w, n)) {
        todo |= APPS_DIRTY_GEOM;  /* a src or a scale (both are STYLE) changes the size an image's box is made */
    }
    if ((todo & APPS_DIRTY_GEOM) != 0) {
        apply_geom(p, w, n->obj);
    }
    if ((todo & APPS_DIRTY_STYLE) != 0) {
        apply_style(p, w, n);
#if CONFIG_MUSE_BENCH
        p->styles++;
#endif
    }
    if ((todo & APPS_DIRTY_TEXT) != 0) {
        apply_text(w, n);
#if CONFIG_MUSE_BENCH
        p->texts++;
#endif
    }
    if ((todo & APPS_DIRTY_VALUE) != 0) {
        apply_value(w, n->obj);
    }
    if ((todo & APPS_DIRTY_EVENTS) != 0) {
        apply_events(slot, w, n);
    }
    uint32_t keep = 0;
    if (w->kind == APPS_W_CANVAS && (todo & (APPS_DIRTY_GEOM | APPS_DIRTY_STYLE | APPS_DIRTY_DRAW)) != 0 &&
        !draw_canvas(p, slot, w, n, (todo & APPS_DIRTY_DRAW) != 0)) {
        keep = APPS_DIRTY_DRAW;  /* its blocks are made after the pass (canvas_blocks): the slot comes again */
    }
    /* SCROLL has nothing to apply here: the pass scrolls after its layout (apply_scrolls). */
    if (todo != 0) {
        p->changed = true;
    }
    w->dirty = keep;
}

/* ---- Laying out, and what it says to the app ---- */

static bool is_hidden(const pass_t *p, const apps_widget_t *w) {
    for (int steps = 0; w != NULL && steps <= APPS_UI_BOX_DEPTH_MAX + 1; steps++) {
        if (w->hidden) {
            return true;
        }
        w = w->parent >= 0 ? apps_ui_slot(p->ui, w->parent) : NULL;
    }
    return false;
}

/* Whether a box above the widget scrolls (scroll = "y"): its rows go off the screen as it scrolls, by design. */
static bool in_scroll_box(const pass_t *p, const apps_widget_t *w) {
    w = w->parent >= 0 ? apps_ui_slot(p->ui, w->parent) : NULL;
    for (int steps = 0; w != NULL && steps <= APPS_UI_BOX_DEPTH_MAX + 1; steps++) {
        if (w->kind == APPS_W_BOX && w->scroll == APPS_SCROLL_Y) {
            return true;
        }
        w = w->parent >= 0 ? apps_ui_slot(p->ui, w->parent) : NULL;
    }
    return false;
}

/* The integer square root of n, rounded down. */
static uint32_t isqrt(uint64_t n) {
    uint64_t root = 0, bit = (uint64_t)1 << 62;
    while (bit > n) {
        bit >>= 2;
    }
    while (bit != 0) {
        if (n >= root + bit) {
            n -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)root;
}

/*
 * How far the widget goes past the round edge (a circle of radius SCREEN_R about (SCREEN_R, SCREEN_R)), in px,
 * to the nearest, or 0; always 0 for a widget in a scroll box, whose rows scroll past the edge by design (the box
 * itself is measured). The widget covers x1.. x1 + w, y1 .. y1 + h in continuous coordinates. A rectangle goes as
 * far as its farthest corner; the real outline is used for what is round: an arc is the circle that fits its box,
 * and a box whose radius is at least half its shorter side is a stadium (a segment along its long axis, with a
 * circle of half the shorter side round it). The farthest point of such a shape is its circle's, about the
 * segment's end that is farther from the centre: that distance and the radius, less SCREEN_R.
 *
 * All in integers, in half pixels, so a centre is a whole number: with s the farthest distance (doubled) and two_r
 * the doubled radius (0 for a corner), the overflow is floor((s + two_r - 2 * SCREEN_R + 1) / 2), which is
 * round(distance + r - SCREEN_R), halves up.
 */
static int16_t overflow_of(const pass_t *p, const apps_widget_t *w, int32_t x1, int32_t y1, int32_t rw, int32_t rh) {
    if (rw <= 0 || rh <= 0 || is_hidden(p, w) || in_scroll_box(p, w) || w->kind == APPS_W_CANVAS) {
        return 0;  /* a canvas is drawn to be cut by the round edge, as a full-screen scene is */
    }
    const int64_t c = 2 * SCREEN_R;  /* the screen's centre, doubled */
    int64_t far2 = 0;                /* the farthest distance, squared, doubled */
    int32_t two_r = 0;
    int32_t half = (rw < rh ? rw : rh) / 2;  /* the most LVGL rounds a corner by */
    bool round_shape = w->kind == APPS_W_ARC || w->kind == APPS_W_SPINNER || (w->kind == APPS_W_BOX && half > 0 && (w->radius < 0 || w->radius >= half));
    if (round_shape) {
        int64_t cx = 2 * (int64_t)x1 + rw, cy = 2 * (int64_t)y1 + rh;  /* the box's centre, doubled */
        int64_t reach = w->kind == APPS_W_ARC || w->kind == APPS_W_SPINNER ? 0 : (rw > rh ? rw - rh : rh - rw);
        two_r = rw < rh ? rw : rh;
        for (int end = -1; end <= 1; end += 2) {
            int64_t ex = cx + (rw >= rh ? end * reach : 0), ey = cy + (rw >= rh ? 0 : end * reach);
            int64_t d2 = (ex - c) * (ex - c) + (ey - c) * (ey - c);
            far2 = d2 > far2 ? d2 : far2;
        }
    } else {
        for (int corner = 0; corner < 4; corner++) {
            int64_t ex = 2 * (int64_t)x1 + ((corner & 1) != 0 ? 2 * (int64_t)rw : 0);
            int64_t ey = 2 * (int64_t)y1 + ((corner & 2) != 0 ? 2 * (int64_t)rh : 0);
            int64_t d2 = (ex - c) * (ex - c) + (ey - c) * (ey - c);
            far2 = d2 > far2 ? d2 : far2;
        }
    }
    int64_t over = (int64_t)isqrt((uint64_t)far2) + two_r - (c - 1);
    return over <= 0 ? 0 : (int16_t)(over / 2 > INT16_MAX ? INT16_MAX : over / 2);
}

/*
 * The w:scroll_to calls not yet applied (a record's scroll_sets behind its widget's), after the layout, so "end" is the end of the
 * rows made in the same callback (code map 4.5). A box that doesn't show waits for the pass that shows it, which a STYLE change
 * brings; one that no longer scrolls drops its call, and so does one whose target is out of range (check_widget's rule: this may be a
 * box no visit of this pass checked). lv_obj_scroll_to_y stops a scroll animation that runs and bounds the y to the content
 * (lv_obj_scroll_by_bounded).
 */
static void apply_scrolls(pass_t *p) {
    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        apps_widget_t *w = apps_ui_slot(p->ui, slot);
        node_t *n = &p->st->node[slot];
        if (!w->alive || w->kind != APPS_W_BOX || !record_fits(n, w) || n->scroll_sets == w->scroll_sets) {
            continue;
        }
        bool target_ok = w->scroll_target == APPS_UI_SCROLL_END || (w->scroll_target >= 0 && w->scroll_target <= APPS_UI_SCROLL_MAX);
        if (!n->scrolls || !target_ok) {
            n->scroll_sets = w->scroll_sets;
            continue;
        }
        if (is_hidden(p, w)) {
            continue;
        }
        int32_t y = w->scroll_target == APPS_UI_SCROLL_END ? SCROLL_END_Y : w->scroll_target;
        lv_obj_scroll_to_y(n->obj, y, w->scroll_animate ? LV_ANIM_ON : LV_ANIM_OFF);
        n->scroll_sets = w->scroll_sets;
    }
}

/* Lays the layer out, scrolls what was asked to, and writes where each widget with an object is, and how far it goes over the edge,
 * back. */
static void write_back(pass_t *p) {
#if CONFIG_MUSE_BENCH
    int64_t t0 = esp_timer_get_time();
#endif
    lv_obj_update_layout(s_layer);
#if CONFIG_MUSE_BENCH
    int64_t t1 = esp_timer_get_time();
    p->layout_us += t1 - t0;
#endif
    apply_scrolls(p);
    const lv_point_t origin = canvas_origin(s_layer);
    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        apps_widget_t *w = apps_ui_slot(p->ui, slot);
        const node_t *n = &p->st->node[slot];
        if (!w->alive || n->obj == NULL || n->kind != w->kind || n->gen != w->gen) {
            continue;
        }
        lv_area_t area;
        lv_obj_get_coords(n->obj, &area);
        area.x1 -= origin.x, area.x2 -= origin.x, area.y1 -= origin.y, area.y2 -= origin.y;  /* the canvas's, as ui has them */
        int32_t x1 = clamp_i32(area.x1, -30000, 30000), y1 = clamp_i32(area.y1, -30000, 30000);
        int32_t rw = clamp_i32(area.x2 - area.x1 + 1, 0, 30000), rh = clamp_i32(area.y2 - area.y1 + 1, 0, 30000);
        w->rx = (int16_t)x1;
        w->ry = (int16_t)y1;
        w->rw = (int16_t)rw;
        w->rh = (int16_t)rh;
        w->overflow = overflow_of(p, w, x1, y1, rw, rh);
    }
#if CONFIG_MUSE_BENCH
    p->writeback_us += esp_timer_get_time() - t1;
#endif
}

/* ---- The pass ---- */

/* The runtime images the objects draw from now, a bit a slot (what each image object's src was last set to). Only a pass that called
 * LVGL for a widget can change it, so the pass works it out only then. */
static uint32_t drawn_images(const state_t *st) {
    uint32_t drawn = 0;
    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        const node_t *n = &st->node[slot];
        if (n->obj != NULL && n->runtime != 0) {
            drawn |= 1u << (n->runtime - 1);
        }
    }
    return drawn;
}

/* Everything the pass does, with the UI lock held. */
static void run_pass(pass_t *p) {
    memset(p->st->cv_want, 0, sizeof p->st->cv_want);  /* each canvas that waits asks again */
    if (apps_ui_take_clear(p->ui)) {
        lv_obj_clean(s_layer);
        memset(p->st->node, 0, sizeof p->st->node);
        p->changed = true;
    }
    bool bg_changed = false;
    uint32_t bg = apps_ui_take_bg(p->ui, &bg_changed);
    if (bg_changed) {
        lv_obj_set_style_bg_color(s_layer, colour(bg), LV_PART_MAIN);
        p->recoloured = true;
    }

    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        apps_widget_t *w = apps_ui_slot(p->ui, slot);
        if (!w->alive && w->dirty != 0) {
            visit_dead(p, slot, w);
        }
    }
    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        apps_widget_t *w = apps_ui_slot(p->ui, slot);
        if (w->alive && w->dirty != 0) {
            visit_live(p, slot, w);
        }
    }
    if (p->changed) {
        write_back(p);
        p->st->drawn = drawn_images(p->st);
    }
    apps_ui_report_drawn(p->ui, p->st->drawn);
}

/* The records, once per layer. Called without the lock: the heap is not used with it held. */
static bool make_state(void) {
    s_state = apps_port_realloc(NULL, sizeof *s_state);
    if (s_state == NULL) {
        return false;
    }
    memset(s_state, 0, sizeof *s_state);
    return true;
}

void apps_lv_set_ui(apps_ui_t *ui) {
    s_ui = ui;
}

#if CONFIG_MUSE_BENCH
/* A pass that ran, into the bench's second and the frame it is in: its time, and the gap since the last pass that changed something
 * when it changed something too. */
static void bench_pass(const pass_t *p, int64_t took, int64_t end) {
    s_bench.applies++;
    s_bench.pass_us += took;
    if (took > s_bench.pass_max_us) {
        s_bench.pass_max_us = took;
    }
    s_bench.frame_applies++;
    s_bench.frame_apply_us += took;
    if (p->changed) {
        if (s_bench.changed_seen && end - s_bench.changed_at_us > s_bench.gap_max_us) {
            s_bench.gap_max_us = end - s_bench.changed_at_us;
        }
        s_bench.changed_seen = true;
        s_bench.changed_at_us = end;
    }
}

static phases_t phases_of(const pass_t *p, int64_t took) {
    phases_t ph = {took - p->layout_us - p->writeback_us, p->layout_us, p->writeback_us, p->creates, p->texts, p->styles};
    return ph;
}
#endif

/* ---- The call-end poll (apps_lv.h) ---- */

static void on_poll(lv_timer_t *timer) {
    (void)timer;
    void (*cb)(void) = s_poll.cb;
    if (cb != NULL) {
        cb();
    }
}

void apps_lv_poll(bool on) {
    if (!on || s_poll.cb == NULL) {
        if (s_poll.timer != NULL) {
            lv_timer_pause(s_poll.timer);
        }
        return;
    }
    if (s_poll.timer == NULL) {
        s_poll.timer = lv_timer_create(on_poll, APPS_APPLY_POLL_MS, NULL);  /* running, due a period from now; NULL: none to be had */
    } else if (lv_timer_get_paused(s_poll.timer)) {
        lv_timer_resume(s_poll.timer);
    }
}

void apps_lv_set_poll_cb(void (*cb)(void)) {
    s_poll.cb = cb;
    if (cb == NULL) {
        apps_lv_poll(false);
    }
}

/* A pass skipped for a call that runs (the changes of one that has ended wait for it), and one skipped for the lock. */
static void skip_in_call(void) {
    s_skips++;
#if CONFIG_MUSE_BENCH
    s_bench.skips_in_call++;
#endif
}

static void skip_busy(void) {
    s_skips++;
#if CONFIG_MUSE_BENCH
    s_bench.skips_lock_busy++;
#endif
}

/* Whether the canvases' blocks were made after the last pass (canvas_blocks): apply_pass runs another, so what waited is drawn in
 * this frame. The LVGL task's. */
static bool s_canvas_again;

/* The pass: the lock, the records, run_pass and what it found. */
static bool locked_pass(void) {
    s_canvas_again = false;
    /* The table is read with the lock held. The app task clears the pointer under it before it frees the table, so
     * a table seen here stays until the unlock: a pass that holds the lock finishes first, a later one sees NULL. */
    if (!apps_port_ui_trylock(LOCK_MS)) {
        skip_busy();
        return false;
    }
    apps_ui_t *ui = s_ui;
    if (ui != NULL && s_state == NULL) {
        /* The first pass of a layer needs its records. Let go of the lock to make them, and look again: the app may
         * have ended meanwhile. */
        apps_port_ui_unlock();
        if (!make_state()) {
            s_skips++;  /* no memory: the bench counts it as neither a callback's skip nor the lock's */
            return false;
        }
        if (!apps_port_ui_trylock(LOCK_MS)) {
            skip_busy();
            return false;
        }
        ui = s_ui;
    }
#if CONFIG_MUSE_BENCH
    /* The app task's dump holds told since the last pass, taken in under the lock they were told under. */
    if (s_bench.dump_pending_us > s_bench.dump_max_us) {
        s_bench.dump_max_us = s_bench.dump_pending_us;
    }
    s_bench.dump_pending_us = 0;
#endif
    if (ui == NULL) {
        apps_port_ui_unlock();
        return false;
    }
    pass_t pass = {.ui = ui, .st = s_state, .reject_slot = -1};
    int64_t start = esp_timer_get_time();
    run_pass(&pass);
    int64_t end = esp_timer_get_time();
    int64_t took = end - start;
    apps_port_ui_unlock();
    s_canvas_again = canvas_blocks(&pass);  /* the heap, now that the lock is given back */

    s_applies++;
    if ((pass.changed || pass.recoloured) && s_refr_timer != NULL) {
        lv_timer_ready(s_refr_timer);  /* the frame goes out in this walk of LVGL's timers, not up to a refresh period later */
    }
    s_rejects += pass.rejects;
    s_refused += pass.refused;
#if CONFIG_MUSE_BENCH
    bench_pass(&pass, took, end);
#endif
    if (pass.reject_slot >= 0 && !s_reject_logged) {
        s_reject_logged = true;
        ESP_LOGW(TAG, "widget %d dropped: bad %s (more are only counted)", pass.reject_slot, pass.reject_why);
    }
    if (took > SLOW_US) {
        s_slow++;
        /* Every slow pass is counted, and the log has one line a second: a console that is written to at the frame
         * rate blocks the LVGL task (its UART spins the task that prints), which makes the passes slower. The line says how many there were
         * since the last and the longest of them (and, in a bench build, where the longest one's time went). */
        s_slow_unlogged++;
        if (took > s_slow_worst_us) {
            s_slow_worst_us = took;
#if CONFIG_MUSE_BENCH
            s_slow_phases = phases_of(&pass, took);
#endif
        }
        if (end >= s_slow_next_log) {
#if CONFIG_MUSE_BENCH
            const phases_t *ph = &s_slow_phases;
            ESP_LOGW(TAG, "apply %u us (%u slow since last) visits=%u layout=%u writeback=%u creates=%u texts=%u styles=%u",
                     (unsigned)s_slow_worst_us, (unsigned)s_slow_unlogged, (unsigned)ph->visits_us, (unsigned)ph->layout_us,
                     (unsigned)ph->writeback_us, (unsigned)ph->creates, (unsigned)ph->texts, (unsigned)ph->styles);
#else
            ESP_LOGW(TAG, "apply %u us (%u slow since last)", (unsigned)s_slow_worst_us, (unsigned)s_slow_unlogged);
#endif
            s_slow_next_log = end + SLOW_LOG_US;
            s_slow_unlogged = 0;
            s_slow_worst_us = 0;
        }
    }
    return true;
}

/* The pass. In a bench build, W1's stack paint is around it (perf plan Task 2), outside the lock (the
 * paint is a memset, which would lengthen the hold), and only for an app on the layer in front: the layer shown and the app's records
 * made (s_state, the LVGL task's, read without the lock). A layer behind, or one no app is on, runs its frames unpainted. */
static bool apply_pass(void) {
#if CONFIG_MUSE_BENCH
    bool painted = s_front && s_state != NULL && muse_stack_paint();
    bool ran = locked_pass();
    if (ran && s_canvas_again) {
        (void)locked_pass();  /* once more for a canvas whose blocks were just made: what this one asks for waits for the next */
    }
    if (painted) {
        muse_stack_note("apply");
    }
    return ran;
#else
    bool ran = locked_pass();
    if (ran && s_canvas_again) {
        (void)locked_pass();  /* once more for a canvas whose blocks were just made: what this one asks for waits for the next */
    }
    return ran;
#endif
}

bool apps_lv_apply(bool in_callback) {
    if (s_layer == NULL) {
        return false;
    }
    if (in_callback) {
        skip_in_call();  /* no pass while a call runs: the app task asks again once it has ended */
        return false;
    }
    return apply_pass();
}

#if CONFIG_MUSE_BENCH
void apps_lv_bench_dump_hold(uint32_t us) {
    if (us > s_bench.dump_pending_us) {
        s_bench.dump_pending_us = us;
    }
}
#endif

/* ---- The layer ---- */

static int slot_of(const lv_obj_t *obj);

/* Whether a press at p begins the way out of the app: in the screen's left APPS_LV_CLOSE_EDGE_PX columns, inside its circle (the
 * launcher's in_close_edge turned sideways: a lens at the left middle, y 104 to 362 at x 39). */
static bool in_left_edge(lv_point_t p) {
    int32_t dx = p.x - SCREEN_R, dy = p.y - SCREEN_R;
    return p.x < APPS_LV_CLOSE_EDGE_PX && dx * dx + dy * dy <= SCREEN_R * SCREEN_R;
}

/* LVGL's way of a gesture as the app's (apps_ui.h), or -1 for none. */
static int dir_of(lv_dir_t dir) {
    switch (dir) {
        case LV_DIR_LEFT: return APPS_UI_LEFT;
        case LV_DIR_RIGHT: return APPS_UI_RIGHT;
        case LV_DIR_TOP: return APPS_UI_UP;
        case LV_DIR_BOTTOM: return APPS_UI_DOWN;
        default: return -1;
    }
}

/*
 * Every swipe on the app, whatever it began on (its objects keep GESTURE_BUBBLE: only the layer stops one). It takes the touch first,
 * whichever way it goes, so no swipe is ever also a tap (S3): the lift sends the pressed object PRESS_LOST and nothing else. Then nothing
 * more while the app isn't in front or a card covers it (a voice turn that hid the layer mid-touch: LVGL doesn't end a touch for a hide),
 * or for a press from before the last reset (S5). A right swipe whose press went down at the left edge closes the app (S4: apps_task.c's on_close); any
 * other is the app's, for the widget pressed (lv_indev_get_active_obj: PRESS_LOCK keeps it for the whole touch): the bare layer is no
 * widget's, and the app's side takes it from the widget up to the nearest box with a swipe handler. On the LVGL task, deep in its input
 * read: it posts and returns, and logs nothing.
 */
static void on_gesture(lv_event_t *e) {
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }
    lv_indev_wait_release(indev);  /* the rest of the touch is nobody's: not the widget's tap, nor what shows under the layer */
    if (!s_front || apps_lv_cards_shown() || s_press.reset != s_press.resets) {
        return;
    }
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir == LV_DIR_RIGHT && in_left_edge(s_press.at)) {
        void (*close_cb)(void) = s_close_cb;
        if (close_cb != NULL) {
            close_cb();
        }
        return;
    }
    int way = dir_of(dir);
    lv_obj_t *pressed = lv_indev_get_active_obj();
    int slot = pressed != NULL ? slot_of(pressed) : -1;
    apps_lv_event_cb_t cb = s_event_cb;
    if (way >= 0 && slot >= 0 && cb != NULL) {
        cb((uint16_t)slot, s_state->node[slot].gen, (uint8_t)APPS_UI_SWIPE_CODE(way));
    }
}

void apps_lv_build(lv_obj_t *screen) {
    if (screen == NULL) {
        return;
    }
    /* Records belong to the layer they were made on, and the cards to the screen; and a press to the layer it went down on. */
    free_state();
    s_press.resets++;
    s_reject_logged = false;
    s_front = false;
    s_screen = screen;
    s_refr_timer = lv_display_get_refr_timer(lv_obj_get_display(screen));  /* NULL: none, and no pass makes one ready */
    forget_cards();
    watch_spin(screen);
#if CONFIG_MUSE_BENCH
    watch_frames(screen);
#endif

    /* A round screen smaller or larger than the apps' draws their canvas scaled to its width. */
    const int32_t side = lv_display_get_horizontal_resolution(NULL);  /* the default display: the gadget has one */
    s_canvas_scale = side > 0 && side != SCREEN_PX ? (side * LV_SCALE_NONE + SCREEN_PX / 2) / SCREEN_PX : LV_SCALE_NONE;

    lv_obj_t *layer = lv_obj_create(screen);
    if (layer == NULL) {
        s_layer = NULL;
        return;
    }
    lv_obj_remove_style_all(layer);
    fit_canvas(layer);
    lv_obj_set_style_bg_color(layer, colour(0), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(layer, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(layer, LV_OBJ_FLAG_CLICKABLE);  /* a touch on no widget is the layer's, not the screen's */
    lv_obj_remove_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
    /* A swipe bubbles up past an object to the screen unless the object stops it. */
    lv_obj_remove_flag(layer, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(layer, on_gesture, LV_EVENT_GESTURE, NULL);
    lv_obj_add_event_cb(layer, on_app_press, LV_EVENT_PRESSED, NULL);  /* a touch on no widget: where, for the edge */
    lv_obj_add_flag(layer, LV_OBJ_FLAG_HIDDEN);
    s_layer = layer;
}

void apps_lv_set_event_cb(apps_lv_event_cb_t cb) {
    s_event_cb = cb;
}

void apps_lv_set_close_cb(void (*cb)(void)) {
    s_close_cb = cb;
}

void apps_lv_set_pairing_cb(void (*cb)(bool on)) {
    if (s_pairing_cb != NULL && s_paired) {
        s_pairing_cb(false);  /* the one replaced is left off */
    }
    s_pairing_cb = cb;
    s_paired = false;
    watch_spin(s_screen);
}

void apps_lv_reset(void) {
    if (s_layer != NULL) {
        lv_obj_clean(s_layer);
        lv_obj_set_style_bg_color(s_layer, colour(0), LV_PART_MAIN);
    }
    free_state();  /* after the clean, which dropped its canvases' pixels */
    s_press.resets++;  /* a press still down on the layer was the last app's: its swipe is nobody's (on_gesture) */
    s_reject_logged = false;
}

void apps_lv_set_front(bool front) {
    if (s_layer == NULL) {
        return;
    }
    if (front) {
        lv_obj_remove_flag(s_layer, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_layer, LV_OBJ_FLAG_HIDDEN);
        /* App sound is for the app in front: every back goes through here (a swipe, a hang, the app's own, a voice turn, which the
         * voice task's own cut misses when the press comes during a reply), and each one fades it out at once. The app task's hide
         * comes later and cuts again (apps_rt_show), which leaves these fades to play: a voice the app started in between fades out
         * too if it has sounded, and is dropped if it hasn't. It waits for the mixer's lock at most as long as one render holds it,
         * and takes none with nothing playing (apps_mix.h). */
        apps_port_sound_cut();
    }
    s_front = front;
}

bool apps_lv_front(void) {
    return s_front;
}

/* ---- For app.control tap and drag (apps_touch.h) ---- */

/* The slot whose record has obj (as its object, or as a button's text), or -1. */
static int slot_of(const lv_obj_t *obj) {
    for (int slot = 0; s_state != NULL && slot < APPS_UI_SLOTS; slot++) {
        if (s_state->node[slot].obj == obj || (s_state->node[slot].label == obj && s_state->node[slot].obj != NULL)) {
            return slot;
        }
    }
    return -1;
}

int apps_lv_hit(int32_t x, int32_t y) {
    if (s_layer == NULL || lv_obj_has_flag(s_layer, LV_OBJ_FLAG_HIDDEN)) {
        return APPS_LV_HIT_OUTSIDE;
    }
    /* lv_indev.c's: the read's point turned as the display is (indev_read_core), then pointer_search_obj's four layers in order. */
    lv_display_t *disp = lv_obj_get_display(s_layer);
    lv_point_t p = {x, y};
    lv_display_rotate_point(disp, &p);
    lv_obj_t *const layers[] = {lv_display_get_layer_sys(disp), lv_display_get_layer_top(disp), lv_display_get_screen_active(disp),
                                lv_display_get_layer_bottom(disp)};
    lv_obj_t *found = NULL;
    for (size_t i = 0; i < sizeof layers / sizeof layers[0] && found == NULL; i++) {
        lv_point_t at = p;  /* each search has the point as the read gave it */
        found = layers[i] != NULL ? lv_indev_search_obj(layers[i], &at) : NULL;
    }
    int slot = -1;
    for (lv_obj_t *o = found; o != NULL; o = lv_obj_get_parent(o)) {
        if (o == s_layer) {
            return slot >= 0 ? slot : APPS_LV_HIT_LAYER;
        }
        if (slot < 0) {
            slot = slot_of(o);
        }
    }
    return APPS_LV_HIT_OUTSIDE;  /* nothing, or something that isn't in the layer: a card, an image, the screen's own */
}

int apps_lv_kind(int slot) {
    if (s_state == NULL || slot < 0 || slot >= APPS_UI_SLOTS || s_state->node[slot].obj == NULL) {
        return -1;
    }
    return s_state->node[slot].kind;
}

int apps_lv_scrolls(apps_lv_scroll_t *out, int max) {
    int n = 0;
    for (int slot = 0; s_state != NULL && out != NULL && slot < APPS_UI_SLOTS && n < max; slot++) {
        const node_t *node = &s_state->node[slot];
        if (node->obj != NULL && node->kind == APPS_W_BOX && node->scrolls) {
            out[n++] = (apps_lv_scroll_t){.slot = (int16_t)slot, .y = lv_obj_get_scroll_y(node->obj),
                                          .moving = lv_obj_is_scrolling(node->obj)};
        }
    }
    return n;
}

void apps_lv_stats(apps_lv_stats_t *out) {
    if (out == NULL) {
        return;
    }
    out->applies = s_applies;
    out->skips = s_skips;
    out->rejects = s_rejects;
    out->refused_creates = s_refused;
    out->slow = s_slow;
    out->spinning = s_spinning;
}

/* ---- The launcher and the crash card ---- */

#define COLOR_TEXT 0xf2efff     /* muse_ui's, the menu's and the settings' */
#define COLOR_CAPTION 0xd8d2ff
#define COLOR_DIM 0x8b84a8
#define CARD_TEXT_W 330         /* ui.SAFE: text this wide stays inside the circle near the middle */
#define EMPTY_W 300             /* the empty and the loading text */
#define TITLE_MAX 96            /* "<name> stopped responding": a manifest's name is at most 24 bytes */
#define LAUNCHER_NAME_MAX 24    /* a manifest's name, as the launcher keeps it */

/* The carousel (apps_lv.h). The row is the screen's width and an item's height, CAROUSEL_Y from the middle; an item is the
 * icon's box with room under it for the dot; padding of SIDE_PAD at each end lets the first and the last come to the centre.
 * On the 466 px screen: the centre's face spans y 134 to 293, under the title (56 to 77) with room to spare, and its dot 300 to
 * 307; a neighbour's 63 px face is at x 371 to 433 (58 px from the centre's), y 182 to 244, its corners at most 208 px from
 * the middle, inside the 233 px circle; the apps two away start past x 540, off the screen. The name is one line under the row, inside
 * the circle: corners at about (165, 109) from the middle. */
#define DOT_PX 8
#define DOT_GAP 6
#define ITEM_H (APPS_LV_ICON_PX + DOT_GAP + DOT_PX)
#define FACE_DY (-(ITEM_H - APPS_LV_ICON_PX) / 2)  /* the face's centre from the item's: the top of the box is the icon's */
#define SIDE_PAD ((SCREEN_PX - APPS_LV_ICON_PX) / 2)
#define CAROUSEL_Y (-12)
#define NAME_H 24               /* one line of montserrat_20 */
#define NAME_GAP 10
/* A tap lifts less than this from where it went down, on each axis: LVGL 9.5.0's scroll limit (LV_INDEV_DEF_SCROLL_LIMIT), the movement
 * at which it makes a drag on something scrollable a scroll and no click (lv_indev_scroll.c, lv_indev_find_scroll_obj). LVGL clicks the
 * card, which doesn't scroll, after any slide that isn't a gesture: under its 50 px, or slower than 3 px a read (lv_indev.c:1787-1797). */
#define TAP_SLOP_PX 10

_Static_assert(APPS_LV_ICON_SIDE_SCALE > 0 && APPS_LV_ICON_SIDE_SCALE < 256, "a neighbour is drawn smaller than the centre");
_Static_assert(APPS_LV_ITEM_PITCH > 0 && APPS_LV_ITEM_PITCH >= APPS_LV_ICON_PX, "items don't overlap at rest");
_Static_assert(APPS_LV_HOLD_KEEP % 2 == 1 && APPS_LV_HOLD_KEEP <= APPS_ICONS_WINDOW, "the hold keeps the centre and as many each side");

/* Eight colours a white letter reads on, by the CRC-32 of the id. */
static const uint32_t TILE_PALETTE[8] = {0xE53935, 0xD81B60, 0x8E24AA, 0x5E35B1, 0x1E88E5, 0x00897B, 0x43A047, 0xF4511E};

/* One app of the carousel: what the launcher copied of it, and its objects. A face is its tile, or its icon's image (made the
 * first time an icon came, hidden and with no source while the tile shows). */
typedef struct {
    char id[APPS_ID_MAX + 1], name[LAUNCHER_NAME_MAX + 1], icon[APPS_PATH_MAX + 1];
    lv_obj_t *box, *tile, *image;
    lv_obj_t *dot;              /* the running app's, under its face; NULL for the others */
    const lv_image_dsc_t *dsc;  /* the icon the image shows, NULL while the tile shows */
    int scale;                  /* the scale it is drawn at */
    bool recolored;             /* the image has the white recolor on it (an A8 icon) */
} item_t;

/* X12, and no internal RAM: the LVGL task's plain data, in PSRAM. Made again at each show; forgotten with the screen. */
static EXT_RAM_BSS_ATTR struct {
    item_t item[APPS_LV_LAUNCHER_MAX];
    int n;                      /* items made */
    int centre;                 /* the item nearest the centre, -1 until the first update */
    lv_obj_t *row, *name;
    lv_point_t press;           /* where the last press on the card itself or on an item went down */
    bool press_moving;          /* the row was scrolling when the last press on the card or an item went down */
    bool holding;               /* a pick holds it for the app's first frame (apps_lv.h) */
    int64_t hold_until;         /* esp_timer_get_time() at which the hold's bound closes it */
} C;

static lv_obj_t *s_launcher, *s_crash, *s_crash_title, *s_crash_body;
static bool s_launcher_shown, s_crash_shown;
static void (*s_pick)(const char *id);

/* The CRC-32 of s, zlib's: apps_store.c's crc32_of (static there, and the store is no business of the launcher's). */
static uint32_t crc32_of(const char *s) {
    uint32_t crc = 0xffffffffu;
    for (; *s != '\0'; s++) {
        crc ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

uint32_t apps_lv_tile_color(const char *id) {
    return TILE_PALETTE[crc32_of(id != NULL ? id : "") % ARRAY_LEN(TILE_PALETTE)];
}

char apps_lv_tile_letter(const char *name) {
    char c = name != NULL ? name[0] : '\0';
    if (c >= 'a' && c <= 'z') {
        return (char)(c - 'a' + 'A');
    }
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ? c : '?';
}

int apps_lv_carousel_scale(int dx_px) {
    if (dx_px <= -APPS_LV_ITEM_PITCH || dx_px >= APPS_LV_ITEM_PITCH) {
        return APPS_LV_ICON_SIDE_SCALE;  /* first: -dx_px of INT_MIN would overflow */
    }
    int d = dx_px < 0 ? -dx_px : dx_px;
    return 256 - (256 - APPS_LV_ICON_SIDE_SCALE) * d / APPS_LV_ITEM_PITCH;
}

static lv_obj_t *new_label(lv_obj_t *parent, const lv_font_t *font, uint32_t rgb) {
    lv_obj_t *label = lv_label_create(parent);
    if (label == NULL) {
        return NULL;
    }
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, colour(rgb), LV_PART_MAIN);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    return label;
}

/* Full-screen and black, it takes every touch on it (labels on it aren't clickable, so theirs are its own), and a
 * swipe stops at it: the pages under it see nothing. Hidden until shown. */
static lv_obj_t *new_card(void) {
    lv_obj_t *card = lv_obj_create(s_screen);
    if (card == NULL) {
        return NULL;
    }
    lv_obj_remove_style_all(card);
    fit_canvas(card);
    lv_obj_set_style_bg_color(card, colour(0), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN);
    return card;
}

/* ---- The carousel's faces ---- */

/* The item drawn at its scale: the face that shows, the tile by its size (about the face's centre, where it is aligned) or the
 * icon by LVGL's image scale, either side across; and the running app's dot DOT_GAP under that face as drawn, not under the box, so a
 * neighbour's small face keeps it close (6a m2). */
static void draw_scale(item_t *it) {
    int32_t side = (APPS_LV_ICON_PX * it->scale + 128) / 256;
    if (it->dsc != NULL) {
        uint32_t w = it->dsc->header.w;  /* 1 to APPS_ICON_MAX_PX: apps_icon_check passed it */
        lv_image_set_scale(it->image, ((uint32_t)it->scale * APPS_LV_ICON_PX + w / 2) / w);
    } else {
        lv_obj_set_size(it->tile, side, side);
    }
    if (it->dot != NULL) {  /* at the centre's scale, the bottom of the box, as ITEM_H leaves room for */
        lv_obj_align(it->dot, LV_ALIGN_CENTER, 0, FACE_DY + side / 2 + DOT_GAP + DOT_PX / 2);
    }
}

static void set_scale(item_t *it, int scale) {
    if (scale != it->scale) {
        it->scale = scale;
        draw_scale(it);
    }
}

/* The item shows dsc (NULL: its tile). The only place an image is given a descriptor or loses one. */
static void set_face(item_t *it, const lv_image_dsc_t *dsc) {
    if (dsc == it->dsc) {
        return;
    }
    if (dsc != NULL && it->image == NULL) {
        lv_obj_t *image = lv_image_create(it->box);
        if (image == NULL) {
            return;  /* no memory for it: the tile stays, and the next refresh tries again */
        }
        lv_obj_remove_style_all(image);
        lv_obj_remove_flag(image, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(image, APPS_LV_ICON_PX, APPS_LV_ICON_PX);
        lv_obj_align(image, LV_ALIGN_CENTER, 0, FACE_DY);
        lv_image_set_inner_align(image, LV_IMAGE_ALIGN_CENTER);  /* centred, and scaled about its middle */
        it->image = image;
    }
    it->dsc = dsc;
    if (dsc == NULL) {
        lv_image_set_src(it->image, NULL);  /* nothing of the old icon is kept: its block may be freed now */
        lv_obj_add_flag(it->image, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(it->tile, LV_OBJ_FLAG_HIDDEN);
        draw_scale(it);
        return;
    }
    lv_image_set_src(it->image, dsc);
    /* An A8 icon is a mask LVGL fills with the image recolor, black unless set: white, as an app's A8 image (apply_style). */
    if (dsc->header.cf == LV_COLOR_FORMAT_A8) {
        lv_obj_set_style_image_recolor(it->image, colour(0xFFFFFF), LV_PART_MAIN);
        lv_obj_set_style_image_recolor_opa(it->image, LV_OPA_COVER, LV_PART_MAIN);
        it->recolored = true;
    } else if (it->recolored) {
        lv_obj_set_style_image_recolor_opa(it->image, LV_OPA_TRANSP, LV_PART_MAIN);
        it->recolored = false;
    }
    draw_scale(it);
    lv_obj_remove_flag(it->image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(it->tile, LV_OBJ_FLAG_HIDDEN);
}

/* Every item's descriptor asked for again: after each apps_icons_want and apps_icons_drop_all (which free what left the window, or
 * everything), and when a poll says icons came. A pointer that is the same is the same icon: a ready descriptor stays until a want or
 * a drop, and each of those is followed by this. */
static void refresh_faces(void) {
    for (int i = 0; i < C.n; i++) {
        item_t *it = &C.item[i];
        set_face(it, it->icon[0] != '\0' ? apps_icons_get(it->id) : NULL);
    }
}

/* The window around the centre item, centre first, two each side (apps_icons.h), then the faces. */
static void want_window(void) {
    const char *ids[APPS_ICONS_WINDOW], *icons[APPS_ICONS_WINDOW];
    int n = 0;
    for (int step = 0; n < APPS_ICONS_WINDOW && step < 2 * APPS_ICONS_WINDOW; step++) {
        int k = C.centre + (step % 2 == 1 ? (step + 1) / 2 : -(step / 2));  /* c, c+1, c-1, c+2, c-2 ... */
        if (k >= 0 && k < C.n) {
            ids[n] = C.item[k].id;
            icons[n] = C.item[k].icon;
            n++;
        }
    }
    apps_icons_want(ids, icons, n);
    refresh_faces();
}

/* The scroll as it is: each item drawn at the scale its distance from the centre gives it, and, when another item is nearest the
 * centre, its name and the icons' window. */
static void update_carousel(void) {
    if (C.row == NULL || C.n == 0) {
        return;
    }
    int32_t sx = lv_obj_get_scroll_x(C.row);  /* item k's centre is k pitches less this from the screen's */
    for (int k = 0; k < C.n; k++) {
        set_scale(&C.item[k], apps_lv_carousel_scale(k * APPS_LV_ITEM_PITCH - (int)sx));
    }
    int centre = sx <= 0 ? 0 : (int)((sx + APPS_LV_ITEM_PITCH / 2) / APPS_LV_ITEM_PITCH);
    centre = centre < C.n ? centre : C.n - 1;
    if (centre != C.centre) {
        C.centre = centre;
        if (C.name != NULL) {
            lv_label_set_text(C.name, C.item[centre].name);
        }
        want_window();
    }
}

/* Every frame of a swipe, a fling, the snap's animation and an elastic end. Those go on after a close (LVGL animates a fling to its
 * snap point, 200 to 400 ms, and stops for no hide, no tap and no hidden parent; a drag may still be under the finger when an alarm
 * or a voice turn closes the card): closed, the launcher asks nothing of the icons, so it holds none until it is shown again, which
 * makes the carousel again. Here, not in update_carousel: make_carousel runs that before the launcher is shown. */
static void on_carousel_scroll(lv_event_t *e) {
    (void)e;
    if (!s_launcher_shown || C.holding) {
        return;  /* holding: the row doesn't scroll, and nothing changes the window */
    }
#if CONFIG_MUSE_BENCH
    bool painted = muse_stack_paint();  /* W1's stack paint around the scroll's work (perf plan Task 2) */
#endif
    update_carousel();
#if CONFIG_MUSE_BENCH
    if (painted) {
        muse_stack_note("carousel");
    }
#endif
}

/* An image spins on the layer in front, with no launcher or card over it: what the board's frame pairing and the bench's spin frames
 * follow. */
static bool spin_in_front(void) {
    return s_spinning > 0 && s_front && !s_launcher_shown && !s_crash_shown;
}

/* The launcher or a card has come over the layer in front (spin_in_front's test of what covers it): the app's sound fades out, as when
 * the layer goes behind (apps_lv_set_front). A card over a layer behind has nothing to cut. */
static void cut_sound_if_covered(void) {
    if (s_front && (s_launcher_shown || s_crash_shown)) {
        apps_port_sound_cut();
    }
}

/* A spinner is shown on the layer in front, with no launcher or card over it: its own object is not hidden and no box above it is
 * (lv_obj_has_flag up to the layer). Its two-band refreshes tear without the board's frame pairing (R8a), so it follows the spin.
 * A spinner is not an image that spins: no spin cap and no spin frames count it. */
static bool spinner_in_front(void) {
    if (s_state == NULL || !s_front || s_launcher_shown || s_crash_shown) {
        return false;
    }
    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        const node_t *n = &s_state->node[slot];
        if (n->obj == NULL || n->kind != APPS_W_SPINNER) {
            continue;
        }
        bool shown = true;
        for (const lv_obj_t *o = n->obj; o != NULL && o != s_layer; o = lv_obj_get_parent(o)) {
            if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) {
                shown = false;
                break;
            }
        }
        if (shown) {
            return true;
        }
    }
    return false;
}

/* LV_EVENT_REFR_READY, once a pairing callback is set: the board's frame pairing on while an image spins in front or a spinner is
 * shown there, off when not, each change once. A change takes effect from the next refresh (the board's pairing is read as LVGL flushes). */
static void follow_spin(lv_event_t *e) {
    (void)e;
    bool on = spin_in_front() || spinner_in_front();
    if (s_pairing_cb != NULL && on != s_paired) {
        s_paired = on;
        s_pairing_cb(on);
    }
}

static void watch_spin(lv_obj_t *screen) {
    lv_display_t *display = s_pairing_cb != NULL && screen != NULL ? lv_obj_get_display(screen) : NULL;
    if (display != NULL && display != s_pairing_display) {
        lv_display_add_event_cb(display, follow_spin, LV_EVENT_REFR_READY, NULL);
        s_pairing_display = display;
    }
}

#if CONFIG_MUSE_BENCH
/* The frame gates' measurements, in a bench build only. LVGL sends LV_EVENT_REFR_READY at the end of every refresh, drawn or not, and
 * refreshes at most every LV_DEF_REFR_PERIOD while something is invalid, unless an apply pass that changed something makes its timer
 * ready sooner (locked_pass), so while something moves the gap between two is the frame's time. A gap is timed only when the refresh before it found the same motion: the first refresh of one follows a rest of any length.
 * Each motion's frames go into its summary (muse_frame_stats.h), printed at the refresh that finds the motion stopped, a second into
 * it, or at 128 frames: one line, where a line a frame spun the console in this task and stalled the screen it measured.
 * - The launcher's (launcher carousel Task 6), "launcher frames: ...": while the carousel scrolls (a drag, a fling's snap, a side tap's
 *   animation). At rest, closed (a snap LVGL still animates on a hidden row) or holding (the row is still) nothing is timed.
 * - The spin's (connected apps Task 1), "spin frames: ...": while an image spins on the layer in front, with no card over it. Behind,
 *   under a card or with no image spinning, nothing is.
 * - A list's (games Task 5), "scroll frames: ...": while an app's box with scroll = "y" scrolls on the layer in front (a drag, its
 *   throw, an elastic end, an animated scroll_to), with no launcher or card over it. Its scroll can also end with no refresh to see it
 *   (R5f): a throw that stops short of the ends stops at an input read that moves nothing, so nothing is invalidated and LVGL draws
 *   nothing more. So a box's LV_EVENT_SCROLL_END (the throw's end, in lv_indev_scroll_throw_handler, and any scroll animation's,
 *   completed or deleted) ends the motion too: the refresh after it isn't timed, and prints the summary, however late it comes. The
 *   callback only notes the end: it runs deep in LVGL's input read, where vprintf's frame would sit on this task's thin stack. One
 *   sent while an animation still runs on the box ends nothing: the throw's, as it hands the scroll to the spring-back from an elastic
 *   end. A scroll that goes on past a real one costs that refresh's frame and splits its summary in two: a press that catches the list
 *   moving, a scroll_to that replaces a running one (lv_anim_start deletes the old animation, which sends its SCROLL_END, before the
 *   new one is on the box).
 * One test each refresh, and a summary only for something that moved. */
static EXT_RAM_BSS_ATTR struct {
    lv_display_t *display;  /* the display on_refresh is on: once, however often the layer is built */
    int64_t last_us;        /* esp_timer_get_time() of the last refresh that found the row scrolling; 0: the last one didn't */
    int64_t spin_last_us;   /* the same for an image spinning in front */
    int64_t scroll_last_us; /* and for an app's scroll box scrolling in front */
    bool scroll_ended;      /* an app's box's LV_EVENT_SCROLL_END came since the last refresh */
    muse_frame_stats_t launcher, spin, scroll;   /* each motion's frames so far, named in watch_frames */
    /* The slow frame's (perf plan Task 2): this refresh's phases, as on_phase saw them, and the last refresh's end. */
    bool started, rendered;           /* LV_EVENT_REFR_START came for this refresh; and LV_EVENT_RENDER_START */
    int64_t refr_start_us, render_start_us, render_ready_us;
    int64_t wait_start_us, flush_us;  /* the wait for the panel under way, and the waits so far */
    bool ready_in_front;              /* the last refresh ended with an app in front, */
    int64_t ready_us;                 /* then, */
    bool followed;                    /* and came within SLOW_FRAME_REST_MS of the one before it (both timed): motion */
    /* Fix round 1 (ruling P15): the first invalidation of the display after the last refresh's end, outside a refresh; the app's calls
     * ended by then (s_ended's counts), and those that ended between it and this refresh's start. */
    bool inv_seen;
    int64_t inv_us;
    uint32_t ended_at_ready[APPS_LV_CALL_KINDS], ended_in_gap[APPS_LV_CALL_KINDS];
} s_frames;

/* LV_EVENT_SCROLL_END on an app's box: its scroll ended, seen by a refresh or not. The next refresh prints its summary. A throw that
 * reaches an end sends its SCROLL_END as the spring-back it has just started animates the box (lv_indev_scroll_throw_handler): with an
 * animation on the box the scroll goes on, and that animation's own SCROLL_END, sent once it is off the box, ends it. */
static void on_scroll_end(lv_event_t *e) {
    if (lv_anim_get(lv_event_get_target_obj(e), NULL) != NULL) {
        return;
    }
    s_frames.scroll_last_us = 0;
    s_frames.scroll_ended = true;
}

/* Every box gets the callback as it is made, so one that turns scroll off and on doesn't collect more. */
static void watch_scroll_end(lv_obj_t *obj) {
    lv_obj_add_event_cb(obj, on_scroll_end, LV_EVENT_SCROLL_END, NULL);
}

/* An app's box with scroll = "y" scrolls on the layer in front, with no launcher or card over it (spin_in_front's test of what
 * covers it). The records' walk, as spinner_in_front's: what style_box applied, read on the LVGL task with no UI lock. */
static bool scroll_box_scrolling(void) {
    if (s_state == NULL || !s_front || s_launcher_shown || s_crash_shown) {
        return false;
    }
    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        const node_t *n = &s_state->node[slot];
        if (n->obj != NULL && n->kind == APPS_W_BOX && n->scrolls && lv_obj_is_scrolling(n->obj)) {
            return true;
        }
    }
    return false;
}

/* One motion at one refresh (on_refresh's): moving, the gap since the refresh before goes into its summary when that one found it
 * moving too; stopped, its summary is printed. */
static void time_frame(muse_frame_stats_t *s, bool moving, int64_t *last_us, int64_t now) {
    if (!moving) {
        *last_us = 0;
        muse_frame_stats_flush(s);
        return;
    }
    if (*last_us != 0) {
        muse_frame_stats_add(s, (int)((now - *last_us + 500) / 1000), now);
    }
    *last_us = now;
}

/* The phases of a refresh, as lv_display_refr_timer sends them (perf plan Task 2's slow frame): its start, the drawing's start and
 * end, and each wait for the panel in it. Only times, in the refresh: on_refresh, at its LV_EVENT_REFR_READY, reads them. */
static void on_phase(lv_event_t *e) {
    int64_t now = esp_timer_get_time();
    switch (lv_event_get_code(e)) {
        case LV_EVENT_REFR_START:
            s_frames.started = true;
            s_frames.rendered = false;
            s_frames.refr_start_us = now;
            s_frames.flush_us = 0;
            for (int k = 0; k < APPS_LV_CALL_KINDS; k++) {
                s_frames.ended_in_gap[k] = s_ended[k] - s_frames.ended_at_ready[k];
            }
            break;
        case LV_EVENT_RENDER_START:
            s_frames.rendered = true;
            s_frames.render_start_us = now;
            s_frames.render_ready_us = now;
            break;
        case LV_EVENT_RENDER_READY: s_frames.render_ready_us = now; break;
        case LV_EVENT_FLUSH_WAIT_START: s_frames.wait_start_us = now; break;
        case LV_EVENT_FLUSH_WAIT_FINISH: s_frames.flush_us += now - s_frames.wait_start_us; break;
        default: break;
    }
}

static int ms_of(int64_t us) {
    return us <= 0 ? 0 : (int)((us + 500) / 1000);
}

/* LV_EVENT_INVALIDATE_AREA on the display (lv_inv_area: every area marked for redraw): the first after a refresh's end, outside a
 * refresh (not a layout's, nor LVGL's probe of the rounder in it), for the slow frame's inv=. A time and a flag, at every invalidation. */
static void on_invalidate(lv_event_t *e) {
    (void)e;
    if (!s_frames.started && !s_frames.inv_seen) {
        s_frames.inv_seen = true;
        s_frames.inv_us = esp_timer_get_time();
    }
}

/* An app on the layer in front, with no launcher or card over it: what the apply summary and the slow frame follow. */
static bool app_in_front(void) {
    return s_front && !s_launcher_shown && !s_crash_shown;
}

/*
 * The slow frame (perf plan Task 2, ruling P5b), at a refresh's LV_EVENT_REFR_READY, with an app in front at it and at the refresh
 * before it, and its start seen by on_phase. Its time is from the refresh before's LV_EVENT_REFR_READY to its own. It is slow when
 * that time is over SLOW_FRAME_MS and under SLOW_FRAME_REST_MS and the refresh before came within SLOW_FRAME_REST_MS of its own
 * predecessor (it followed motion), or when its own work (LV_EVENT_REFR_START to _READY) is over SLOW_FRAME_MS, whatever came before.
 * A rest of a second or more never prints; a pause under a second after motion can, and reads as small work, no applies and scroll=0.
 * It prints
 *     slow frame <ms> ms: gap=<ms> layout=<ms> render=<ms> flush=<ms> applies=<n>/<us> scroll=<0|1> inv=<ms> ended=<t>/<e>/<o>
 * its time, the gap (from the refresh before to this one's start: the timers, the apply), its layout (to the drawing's start, or its
 * end with nothing to draw), the drawing less its waits for the panel, those waits, the passes since the refresh before and their
 * time, whether an app's scroll box was scrolling (listing: scroll_box_scrolling, the scroll frames' test), when the display was first
 * invalidated after the refresh before (from its end, outside a refresh: on_invalidate; -1 with none), and the app's calls that ended
 * in the gap, by kind: a timer's, a widget event's and any other (apps_lv_bench_call_ended; a call that ends inside a refresh is in
 * neither gap).
 */
static void time_slow_frame(int64_t now, bool listing) {
    bool front = app_in_front();
    bool followed = false;
    if (front && s_frames.ready_in_front && s_frames.started) {
        int ms = ms_of(now - s_frames.ready_us);
        int work = ms_of(now - s_frames.refr_start_us);
        bool in_motion = s_frames.followed && ms > SLOW_FRAME_MS && ms < SLOW_FRAME_REST_MS;
        if (in_motion || work > SLOW_FRAME_MS) {
            int64_t layout_end = s_frames.rendered ? s_frames.render_start_us : now;
            int64_t render = s_frames.rendered ? s_frames.render_ready_us - s_frames.render_start_us - s_frames.flush_us : 0;
            int inv = s_frames.inv_seen ? ms_of(s_frames.inv_us - s_frames.ready_us) : -1;
            ESP_LOGW(TAG, "slow frame %d ms: gap=%d layout=%d render=%d flush=%d applies=%u/%u scroll=%d inv=%d ended=%u/%u/%u", ms,
                     ms_of(s_frames.refr_start_us - s_frames.ready_us), ms_of(layout_end - s_frames.refr_start_us), ms_of(render),
                     ms_of(s_frames.flush_us), (unsigned)s_bench.frame_applies, (unsigned)s_bench.frame_apply_us, listing ? 1 : 0, inv,
                     (unsigned)s_frames.ended_in_gap[APPS_LV_CALL_TIMER], (unsigned)s_frames.ended_in_gap[APPS_LV_CALL_EVENT],
                     (unsigned)s_frames.ended_in_gap[APPS_LV_CALL_OTHER]);
        }
        followed = ms < SLOW_FRAME_REST_MS;
    }
    s_frames.followed = followed;
    s_frames.started = false;
    s_frames.ready_in_front = front;
    s_frames.ready_us = now;
    s_frames.inv_seen = false;
    for (int k = 0; k < APPS_LV_CALL_KINDS; k++) {
        s_frames.ended_at_ready[k] = s_ended[k];
    }
    s_bench.frame_applies = 0;
    s_bench.frame_apply_us = 0;
}

static void on_refresh(lv_event_t *e) {
    (void)e;
    bool scrolling = s_launcher_shown && C.row != NULL && lv_obj_is_scrolling(C.row);
    bool spinning = spin_in_front();
    bool listing = scroll_box_scrolling();
    s_bench.refr++;
    time_slow_frame(esp_timer_get_time(), listing);
    if (s_frames.scroll_ended) {
        s_frames.scroll_ended = false;
        muse_frame_stats_flush(&s_frames.scroll);
    }
    int64_t now = scrolling || spinning || listing ? esp_timer_get_time() : 0;
    time_frame(&s_frames.launcher, scrolling, &s_frames.last_us, now);
    time_frame(&s_frames.spin, spinning, &s_frames.spin_last_us, now);
    time_frame(&s_frames.scroll, listing, &s_frames.scroll_last_us, now);
}

static void watch_frames(lv_obj_t *screen) {
    lv_display_t *display = lv_obj_get_display(screen);
    if (display != NULL && display != s_frames.display) {
        s_frames.launcher.name = "launcher";
        s_frames.spin.name = "spin";
        s_frames.scroll.name = "scroll";
        lv_display_add_event_cb(display, on_refresh, LV_EVENT_REFR_READY, NULL);
        static const lv_event_code_t phases[] = {LV_EVENT_REFR_START, LV_EVENT_RENDER_START, LV_EVENT_RENDER_READY,
                                                 LV_EVENT_FLUSH_WAIT_START, LV_EVENT_FLUSH_WAIT_FINISH};
        for (size_t i = 0; i < ARRAY_LEN(phases); i++) {
            lv_display_add_event_cb(display, on_phase, phases[i], NULL);
        }
        lv_display_add_event_cb(display, on_invalidate, LV_EVENT_INVALIDATE_AREA, NULL);
        s_frames.display = display;
    }
}

void apps_lv_bench_tick(uint32_t calls) {
    if (s_layer == NULL || !app_in_front()) {
        s_bench.second = false;  /* no app in front: no second, and the next one starts afresh */
        return;
    }
    int64_t now = esp_timer_get_time();
    if (s_bench.second && now - s_bench.since_us < BENCH_SECOND_US) {
        return;
    }
    if (s_bench.second) {
        int peak = -1;
        const char *path = muse_stack_peak(&peak);
        uint32_t avg = s_bench.applies != 0 ? (uint32_t)(s_bench.pass_us / s_bench.applies) : 0;
        ESP_LOGI(TAG, "apply: calls=%u applies=%u skips=%u/%u refr=%u gap_max=%d avg=%u max=%u dump_hold=%u stack_peak=%s:%d forced=%u",
                 (unsigned)(calls - s_bench.calls_at), (unsigned)s_bench.applies, (unsigned)s_bench.skips_in_call,
                 (unsigned)s_bench.skips_lock_busy, (unsigned)s_bench.refr, ms_of(s_bench.gap_max_us), (unsigned)avg,
                 (unsigned)s_bench.pass_max_us, (unsigned)s_bench.dump_max_us, path != NULL ? path : "none", peak,
                 (unsigned)s_bench.forced);
    } else {
        s_bench.changed_seen = false;  /* the app has just come in front: no gap from before */
    }
    s_bench.second = true;
    s_bench.since_us = now;
    s_bench.calls_at = calls;
    s_bench.applies = s_bench.skips_in_call = s_bench.skips_lock_busy = s_bench.refr = 0;
    s_bench.pass_us = s_bench.pass_max_us = s_bench.gap_max_us = 0;
    s_bench.dump_max_us = 0;
    s_bench.forced = 0;
}

void apps_lv_bench_call_ended(int kind) {
    if (kind >= 0 && kind < APPS_LV_CALL_KINDS) {
        s_ended[kind] = s_ended[kind] + 1;  /* the app task alone writes it: a plain load and store */
    }
}

void apps_lv_bench_forced(void) {
    s_bench.forced++;
}
#endif

static void close_launcher(void);

void apps_lv_launcher_poll(void) {
    if (s_launcher_shown && C.holding) {
        /* Its icons stay as they are (a load that ends meanwhile isn't polled in: the close drops it), until the bound. */
        if (esp_timer_get_time() >= C.hold_until) {
            ESP_LOGW(TAG, "the launch didn't show in %d ms: the launcher closes", APPS_LV_LAUNCH_HOLD_MS);
            close_launcher();
        }
        return;
    }
    if (s_launcher_shown && C.n > 0 && apps_icons_poll()) {
        refresh_faces();
    }
}

/* ---- The cards ---- */

/* Closed, the launcher drops its icons, and every item is its tile again, so no image is left on a freed block. Its objects stay
 * until it is shown again: a close is often inside an item's own tap, where it can't be deleted. */
static void close_launcher(void) {
    if (s_launcher != NULL) {
        lv_obj_add_flag(s_launcher, LV_OBJ_FLAG_HIDDEN);
    }
    s_launcher_shown = false;
    C.holding = false;
    apps_icons_drop_all();
    refresh_faces();
}

/* A pick: the launcher stays as it looks, and takes no input, until the glue closes it at the app's first frame or the bound does. The
 * row stops being scrollable, so a drag on it moves nothing (it is at rest: only a settled centre picks); it is made scrollable again
 * only by a new row, at the next show. Of its icons only those on the screen stay, the centre's and its neighbours' (the apps two away
 * are off it, at rest): the rest are freed now, and the loads in flight as they end, so the launch is admitted without them, and nothing
 * more is loaded while it holds (I1). An item that loses its icon is off the screen, and its tile again before LVGL draws. */
static void hold_launcher(void) {
    C.holding = true;
    C.hold_until = esp_timer_get_time() + (int64_t)APPS_LV_LAUNCH_HOLD_MS * 1000;
    if (C.row != NULL) {
        lv_obj_remove_flag(C.row, LV_OBJ_FLAG_SCROLLABLE);
    }
    const char *shown[APPS_LV_HOLD_KEEP];
    int n = 0;
    for (int k = C.centre - APPS_LV_HOLD_KEEP / 2; k <= C.centre + APPS_LV_HOLD_KEEP / 2; k++) {
        if (k >= 0 && k < C.n && C.item[k].dsc != NULL) {
            shown[n++] = C.item[k].id;
        }
    }
    apps_icons_keep(shown, n);
    refresh_faces();
}

static void close_crash(void) {
    if (s_crash != NULL) {
        lv_obj_add_flag(s_crash, LV_OBJ_FLAG_HIDDEN);
    }
    s_crash_shown = false;
}

/* Where the touch now pressing went down, for the tap or the gesture it may become: called on the PRESSED of the card or an item. */
static void note_press(void) {
    lv_indev_t *indev = lv_indev_active();
    if (indev != NULL) {
        lv_indev_get_point(indev, &C.press);
        C.press = to_canvas(s_launcher, C.press);  /* in_close_edge and in_name_strip are the canvas's */
    }
}

/* Whether the touch LVGL calls a click is a tap: its finger came up less than TAP_SLOP_PX from where it went down (C.press), on each
 * axis. The card or the item that clicks heard that touch's PRESSED: LVGL clicks only the object a touch went down on, which keeps it
 * (LV_OBJ_FLAG_PRESS_LOCK). */
static bool lifted_in_place(void) {
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return false;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    p = to_canvas(s_launcher, p);
    int32_t dx = p.x - C.press.x, dy = p.y - C.press.y;
    return dx > -TAP_SLOP_PX && dx < TAP_SLOP_PX && dy > -TAP_SLOP_PX && dy < TAP_SLOP_PX;
}

/* Whether a press at p went down in the strip under the row that names the centre app: from the row's bottom through the name's, as
 * wide as the name's box (the final review's m1). Laid out as LVGL hit-tests the press, from the objects' coordinates. */
static bool in_name_strip(lv_point_t p) {
    if (C.row == NULL || C.name == NULL || C.n == 0 || C.centre < 0) {
        return false;  /* no carousel (no apps yet, loading), or no name: the card's */
    }
    lv_area_t row, name;
    lv_obj_get_coords(C.row, &row);
    lv_obj_get_coords(C.name, &name);
    const lv_point_t o = canvas_origin(s_launcher);  /* p is the canvas's */
    row.x1 -= o.x, row.x2 -= o.x, row.y1 -= o.y, row.y2 -= o.y;
    name.x1 -= o.x, name.x2 -= o.x, name.y1 -= o.y, name.y2 -= o.y;
    return p.x >= name.x1 && p.x <= name.x2 && p.y > row.y2 && p.y <= name.y2;
}

/* A tap on item k: the settled centre opens (the launcher holds, then pick, which only posts, is given its id copied); any other tap brings
 * its item to the centre and opens nothing (M2, M3: see on_item_event). Nothing is deleted here, inside a tap: the items go when the
 * launcher is next shown. */
static void tap_item(int k) {
    if (C.press_moving || lv_obj_is_scrolling(C.row) || k != C.centre) {
        lv_obj_scroll_to_view(C.item[k].box, LV_ANIM_ON);
        return;
    }
    char id[APPS_ID_MAX + 1];
    memcpy(id, C.item[k].id, sizeof id);
    if (s_pick == NULL) {
        close_launcher();  /* nothing to launch: nothing to hold for */
        return;
    }
    hold_launcher();
    s_pick(id);
}

/* A tap that lands on no app: on the launcher itself, or on its text, which isn't clickable. One in the strip of the centre app's name
 * is a tap on that app (m1: tapping a name to open it is a natural guess); anywhere else it closes the launcher (C12). A slide there is
 * no tap (I1): LVGL clicks the card after one that didn't become a gesture, and it does nothing. Nor does any touch while it holds, or
 * one it closed under (LVGL doesn't end a touch for a hide). */
static void on_launcher_tap(lv_event_t *e) {
    (void)e;
    if (!s_launcher_shown || C.holding || !lifted_in_place()) {
        return;
    }
    if (in_name_strip(C.press)) {
        tap_item(C.centre);
        return;
    }
    close_launcher();
}

/* A press on the card itself (not on an app, or the row between them: those are clickable, and LVGL sends their presses to them): where
 * it went down, and whether the row moved then, for a tap on the name (as on_item_event's press). */
static void on_launcher_press(lv_event_t *e) {
    (void)e;
    note_press();
    C.press_moving = C.row != NULL && lv_obj_is_scrolling(C.row);
}

/* Whether a press at p begins the close: in the screen's bottom APPS_LV_CLOSE_EDGE_PX rows, inside its circle. (A press on the card
 * is on the screen: LVGL finds the card only for a point in its box.) */
static bool in_close_edge(lv_point_t p) {
    int32_t dx = p.x - SCREEN_R, dy = p.y - SCREEN_R;
    return p.y >= SCREEN_PX - APPS_LV_CLOSE_EDGE_PX && dx * dx + dy * dy <= SCREEN_R * SCREEN_R;
}

/* A swipe that isn't the carousel's scroll (LVGL sends no gesture while a drag scrolls the row): whatever it began on gets no click
 * (LVGL would click it at the lift, as nothing scrolled). A swipe up (LV_DIR_TOP) closes the launcher when its press went down on the
 * card itself in the bottom band: the card is then the touch's object (lv_indev_get_active_obj; every object LVGL makes with a parent
 * keeps the press it began with, LV_OBJ_FLAG_PRESS_LOCK), so C.press is this touch's. Nothing else closes it: a sideways swipe, a
 * swipe up from higher, outside the circle, from an app or from between two apps (the card never heard that press). */
static void on_launcher_gesture(lv_event_t *e) {
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }
    bool close = s_launcher_shown && !C.holding && lv_indev_get_gesture_dir(indev) == LV_DIR_TOP && s_launcher != NULL &&
                 lv_indev_get_active_obj() == s_launcher && in_close_edge(C.press);
    lv_indev_wait_release(indev);
    if (close) {
        close_launcher();
    }
}

/* An item's press and its tap. The settled centre opens: a tap on the item nearest the centre, with the row neither scrolling when the
 * finger went down nor when it came up (lv_obj_is_scrolling: a drag, a fling's snap, an lv_obj_scroll_to_view; LVGL stops none of
 * them for a tap, so an item pressed while the row moves has moved on by the lift). Any other tap brings its item to the centre and
 * opens nothing: a side app, anywhere in its box, which is wider than its face (M2: a tap there can only scroll), or any app while the
 * row moves (M3). LVGL sends no tap at all at the lift of a drag that scrolled; a slide up or down (the row doesn't scroll that way) that
 * isn't a gesture it does click, and that is no tap: it does nothing (I1). Opening: the launcher holds (apps_lv.h), then pick (tap_item).
 * While it holds no touch on an item does anything, and a touch the launcher closed under (an app to the front, a voice turn: hiding it
 * doesn't end the touch) does nothing at its lift. */
static void on_item_event(lv_event_t *e) {
    intptr_t k = (intptr_t)lv_event_get_user_data(e);
    if (!s_launcher_shown || C.holding || k < 0 || k >= C.n || C.row == NULL) {
        return;
    }
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        note_press();
        C.press_moving = lv_obj_is_scrolling(C.row);
        return;
    }
    if (lifted_in_place()) {
        tap_item((int)k);
    }
}

static void on_crash_tap(lv_event_t *e) {
    (void)e;
    close_crash();
}

/* Both cards, once, just above the layer: over the app, under what muse_ui made after the layer. False when there is
 * no layer, or LVGL had no memory for them (what was made goes, and the next show tries again). */
static bool make_cards(void) {
    if (s_launcher != NULL) {
        return true;
    }
    if (s_layer == NULL || s_screen == NULL) {
        return false;
    }
    lv_obj_t *launcher = new_card();
    lv_obj_t *crash = launcher != NULL ? new_card() : NULL;
    lv_obj_t *title = crash != NULL ? new_label(crash, &lv_font_montserrat_20, COLOR_TEXT) : NULL;
    lv_obj_t *body = title != NULL ? new_label(crash, &lv_font_montserrat_16, COLOR_CAPTION) : NULL;
    lv_obj_t *hint = body != NULL ? new_label(crash, &lv_font_montserrat_14, COLOR_DIM) : NULL;
    if (hint == NULL) {
        if (launcher != NULL) {
            lv_obj_delete(launcher);
        }
        if (crash != NULL) {
            lv_obj_delete(crash);
        }
        return false;
    }
    lv_obj_add_event_cb(launcher, on_launcher_tap, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(launcher, on_launcher_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(launcher, on_launcher_gesture, LV_EVENT_GESTURE, NULL);
    lv_obj_add_event_cb(crash, on_crash_tap, LV_EVENT_CLICKED, NULL);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_size(title, CARD_TEXT_W, LV_SIZE_CONTENT);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -72);
    lv_label_set_long_mode(body, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(body, CARD_TEXT_W, 80);  /* four lines of the error at most */
    lv_obj_align(body, LV_ALIGN_CENTER, 0, 12);
    lv_label_set_text(hint, "Tap to close");
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 112);
    lv_obj_move_to_index(launcher, lv_obj_get_index(s_layer) + 1);
    lv_obj_move_to_index(crash, lv_obj_get_index(s_layer) + 2);
    s_launcher = launcher;
    s_crash = crash;
    s_crash_title = title;
    s_crash_body = body;
    return true;
}

/* The row, scrolling sideways and snapping an item to the centre. NULL when LVGL had no memory for it. */
static lv_obj_t *new_row(void) {
    lv_obj_t *row = lv_obj_create(s_launcher);
    if (row == NULL) {
        return NULL;
    }
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), ITEM_H);
    lv_obj_align(row, LV_ALIGN_CENTER, 0, CAROUSEL_Y);
    lv_obj_set_style_pad_left(row, SIDE_PAD, LV_PART_MAIN);  /* the first and the last can come to the centre */
    lv_obj_set_style_pad_right(row, SIDE_PAD, LV_PART_MAIN);
    lv_obj_set_scroll_dir(row, LV_DIR_HOR);
    lv_obj_set_scroll_snap_x(row, LV_SCROLL_SNAP_CENTER);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(row, on_carousel_scroll, LV_EVENT_SCROLL, NULL);
    return row;  /* clickable, as an object is, so that a drag that begins between items scrolls it too; a tap there does nothing */
}

/* Item k of the row: its box (clickable, a snap point: LVGL's default), its tile and letter, and the dot when its app runs. False
 * when LVGL had no memory for the box, the tile or the letter (what was made of it goes). */
static bool new_item(int k, bool runs) {
    item_t *it = &C.item[k];
    lv_obj_t *box = lv_obj_create(C.row);
    if (box == NULL) {
        return false;
    }
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);  /* a drag on it is the row's */
    lv_obj_set_size(box, APPS_LV_ICON_PX, ITEM_H);
    lv_obj_align(box, LV_ALIGN_TOP_LEFT, k * APPS_LV_ITEM_PITCH, 0);
    lv_obj_t *tile = lv_obj_create(box);
    lv_obj_t *letter = tile != NULL ? new_label(tile, &lv_font_montserrat_28, 0xFFFFFF) : NULL;
    if (letter == NULL) {
        lv_obj_delete(box);
        return false;
    }
    lv_obj_remove_style_all(tile);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_CLICKABLE);  /* its taps are the item's */
    lv_obj_set_style_bg_color(tile, colour(apps_lv_tile_color(it->id)), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(tile, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_align(tile, LV_ALIGN_CENTER, 0, FACE_DY);  /* a size kept about the face's centre */
    const char text[2] = {apps_lv_tile_letter(it->name), '\0'};
    lv_label_set_text(letter, text);
    lv_obj_align(letter, LV_ALIGN_CENTER, 0, 0);
    lv_obj_t *dot = runs ? lv_obj_create(box) : NULL;
    if (dot != NULL) {  /* without one, the app is still there; draw_scale places it */
        lv_obj_remove_style_all(dot);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(dot, DOT_PX, DOT_PX);
        lv_obj_set_style_bg_color(dot, colour(COLOR_TEXT), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    }
    lv_obj_add_event_cb(box, on_item_event, LV_EVENT_PRESSED, (void *)(intptr_t)k);
    lv_obj_add_event_cb(box, on_item_event, LV_EVENT_CLICKED, (void *)(intptr_t)k);
    it->box = box;
    it->tile = tile;
    it->image = NULL;
    it->dot = dot;
    it->dsc = NULL;
    it->scale = 256;  /* as made: the tile is sized at the first update */
    it->recolored = false;
    draw_scale(it);
    return true;
}

/* The carousel of apps[0..n-1] on the launcher: the copies, the row and its items, the name, and the first update (the scales,
 * the name and the icons' window). What LVGL had no memory for is left out, and what was made shows. */
static void make_carousel(const apps_lv_app_t *apps, int n, const char *running_id) {
    C.row = new_row();
    if (C.row == NULL) {
        return;
    }
    for (int i = 0; i < n && C.n < APPS_LV_LAUNCHER_MAX; i++) {
        const apps_lv_app_t *a = &apps[i];
        if (a->id == NULL || a->id[0] == '\0') {
            continue;
        }
        item_t *it = &C.item[C.n];
        snprintf(it->id, sizeof it->id, "%s", a->id);
        snprintf(it->name, sizeof it->name, "%s", a->name != NULL && a->name[0] != '\0' ? a->name : a->id);
        snprintf(it->icon, sizeof it->icon, "%s", a->icon != NULL ? a->icon : "");
        bool runs = running_id != NULL && strcmp(running_id, a->id) == 0;
        if (!new_item(C.n, runs)) {
            break;
        }
        C.n++;
    }
    C.name = new_label(s_launcher, &lv_font_montserrat_20, COLOR_TEXT);
    if (C.name != NULL) {
        lv_label_set_long_mode(C.name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_size(C.name, CARD_TEXT_W, NAME_H);  /* one line, ellipsised by LVGL inside the circle */
        lv_obj_align(C.name, LV_ALIGN_CENTER, 0, CAROUSEL_Y + ITEM_H / 2 + NAME_GAP + NAME_H / 2);
        lv_label_set_text(C.name, "");
    }
    C.centre = -1;
    update_carousel();
}

void apps_lv_show_launcher(const apps_lv_app_t *apps, int n, const char *running_id, void (*pick)(const char *id)) {
    if (!make_cards()) {
        return;
    }
    /* The last showing's records are forgotten, its objects go, then its icons (a change of the list drops them: apps_icons.h). */
    memset(&C, 0, sizeof C);
    lv_obj_clean(s_launcher);
    apps_icons_drop_all();
    s_pick = pick;
    lv_obj_t *title = new_label(s_launcher, &lv_font_montserrat_20, COLOR_DIM);
    if (title != NULL) {
        lv_label_set_text(title, "Apps");
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 56);
    }
    if (apps != NULL && n > 0) {
        make_carousel(apps, n, running_id);
    }
    if (C.row == NULL) {
        lv_obj_t *empty = new_label(s_launcher, &lv_font_montserrat_16, COLOR_DIM);
        if (empty != NULL) {
            lv_label_set_long_mode(empty, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_size(empty, EMPTY_W, LV_SIZE_CONTENT);
            lv_label_set_text(empty, n == APPS_LV_LOADING ? "Loading apps..." : "No apps yet. Ask Muse to make one.");
            lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
        }
    }
    lv_obj_remove_flag(s_launcher, LV_OBJ_FLAG_HIDDEN);
    s_launcher_shown = true;
    cut_sound_if_covered();
}

void apps_lv_show_crash(const char *name, const char *first_line) {
    if (!make_cards()) {
        return;
    }
    char title[TITLE_MAX];
    snprintf(title, sizeof title, "%s %s", name != NULL && name[0] != '\0' ? name : "The app",
             first_line != NULL ? "stopped" : "stopped responding");
    lv_label_set_text(s_crash_title, title);
    if (first_line != NULL) {
        lv_label_set_text(s_crash_body, first_line);
        lv_obj_remove_flag(s_crash_body, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_crash_body, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_remove_flag(s_crash, LV_OBJ_FLAG_HIDDEN);
    s_crash_shown = true;
    cut_sound_if_covered();
}

void apps_lv_show_refusal(const char *name, const char *why) {
    if (!make_cards()) {
        return;
    }
    char title[TITLE_MAX];
    snprintf(title, sizeof title, "%s couldn't start", name != NULL && name[0] != '\0' ? name : "The app");
    lv_label_set_text(s_crash_title, title);
    lv_label_set_text(s_crash_body, why != NULL && why[0] != '\0' ? why : "Try again in a moment");
    lv_obj_remove_flag(s_crash_body, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_crash, LV_OBJ_FLAG_HIDDEN);
    s_crash_shown = true;
    cut_sound_if_covered();
}

void apps_lv_hide_cards(void) {
    if (s_launcher_shown) {
        close_launcher();
    }
    if (s_crash_shown) {
        close_crash();
    }
}

void apps_lv_close_launcher(void) {
    if (s_launcher_shown) {
        close_launcher();
    }
}

bool apps_lv_cards_shown(void) {
    return s_launcher_shown || s_crash_shown;
}

bool apps_lv_launcher_shown(void) {
    return s_launcher_shown;
}

bool apps_lv_launcher_holding(void) {
    return s_launcher_shown && C.holding;
}

/* A new screen: the cards and the carousel of the old one are forgotten (apps_lv_build). Its icons are dropped at the next show. */
static void forget_cards(void) {
    s_launcher = s_crash = s_crash_title = s_crash_body = NULL;
    s_launcher_shown = s_crash_shown = false;
    memset(&C, 0, sizeof C);
}
