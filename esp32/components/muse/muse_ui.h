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

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"

/*
 * Bring up the display and build the UI: the avatar on the main tile,
 * settings one swipe left, and one swipe right either the pocket watch
 * (CONFIG_MUSE_CLOCK), where the screen starts, or the optional Latest reply.
 * Also owns screen sleep and brightness.
 */
esp_err_t muse_ui_start(void);

/* From any task: the screen has gone dark for sleep (and not yet woken). */
bool muse_ui_dark(void);

/* From any task: the brightness a running app asks for, 1 to 100, or 0 for
 * the person's own setting again. */
void muse_ui_app_brightness(int pct);

/* From any task: the face tile is the currently visible tile. */
bool muse_ui_face_active(void);
/* From any task: the pocket watch is the page showing, asleep or not. */
bool muse_ui_clock_showing(void);
/* From any task: slides to Muse's face at the next frame. */
void muse_ui_request_face(void);
/* From any task: one page right (dir > 0) or left at the next frame, as a knob's detent (MUSE_BTN_PAGE_*). The
 * pages are the app that runs (with Muse apps), the pocket watch, Muse's face and Settings: left of the watch
 * fronts the app, and right of the app closes it (puts it behind, with the background permission). Nothing past
 * either end, nor while the launcher or a card shows or the swipe is off (a Settings sub-page). */
void muse_ui_request_page_step(int dir);
/* From any task: a vertical volume drag owns the current touch (no hold PTT). */
bool muse_ui_volume_swiping(void);

/* The functions below run in the LVGL task (or with the display lock held). */

/* Slide back to the face (e.g. when a talk starts). */
void muse_ui_show_face(void);
/* Settings sub-pages turn off the tile swipe so they can use horizontal gestures. */
void muse_ui_set_swipe_enabled(bool enabled);
/* Temporarily applies a brightness while a slider is dragged. */
void muse_ui_preview_brightness(int pct);
/* Whether this screen's replies follow the Text size setting: a bigger
 * screen's reading page, or a small one's full-screen reply. */
bool muse_ui_text_size_applies(void);

/*
 * display.draw_url, from any task. An image covers the face until a tap, a
 * talk, the menu or muse_ui_image_hide(). Pixels are RGB565, high byte first.
 * The size is false without PSRAM for the image. Before the UI is up, the
 * LVGL UI already gives the board's size, so display.* can be listed early;
 * draws fail until the UI starts.
 */
bool muse_ui_image_size(int *w, int *h);
/* What the panel shows of those pixels: 16 (colour), or 2 on a four-gray e-paper. */
int muse_ui_image_bits(void);
/* The image is complete: a four-gray e-paper dithers it to its grays. */
void muse_ui_image_done(void);
bool muse_ui_image_draw(int x, int y, int w, int h, const uint16_t *pixels);
void muse_ui_image_hide(void);
/* Watcher camera mode: shows an on-screen shutter hint over the live image. */
void muse_ui_camera_hint(bool visible);

/* Bench testing, from any task: streams the screen over USB serial (SNAP OFF
 * where the build leaves it out: CONFIG_LV_USE_SNAPSHOT). */
void muse_ui_request_snapshot(void);
#if CONFIG_MUSE_BENCH
typedef enum {
    MUSE_UI_PAGE_FACE,
    MUSE_UI_PAGE_SETTINGS,
    MUSE_UI_PAGE_CLOCK,     /* the face, without CONFIG_MUSE_CLOCK */
} muse_ui_page_t;
/* Bench-only, from any task: select the touch tile without pretending a/s
 * are touch-menu navigation. No effect on non-touch boards. */
void muse_ui_bench_page(muse_ui_page_t page);
/* Display-only demo name for privacy-safe screenshots; no provisioning changes. */
void muse_ui_bench_demo(bool enabled);
#endif

/*
 * The touch player, built for the bench (its console's >tap, >longpress,
 * >swipe and >drag) and for Muse apps (app.control's tap and drag, below).
 *
 * From any task: a scripted touch, played through LVGL's input
 * read so the widgets see presses, clicks, scrolls and gestures as from a
 * finger. A tap and a long press hold the point (x, y) for 80 and 900 ms; a
 * swipe ignores x and y and drags along y=233 between x=406 and x=60 over
 * 240 ms, its point following the clock on every read, a left swipe from the
 * right; an up swipe drags from 8 px above the bottom, at the middle (inside
 * the launcher's close edge), straight up 200 px in as long. While a script
 * plays the real touch isn't read. A request made while
 * one plays waits for it, and the latest of several waits. LVGL doesn't read
 * its input while the screen sleeps on battery: wake it first. No effect on
 * boards without a touch screen, or whose touch reads only on its interrupt.
 */
#if CONFIG_MUSE_BENCH || CONFIG_MUSE_APPS
typedef enum {
    MUSE_UI_TOUCH_TAP,
    MUSE_UI_TOUCH_LONG,
    MUSE_UI_TOUCH_SWIPE_LEFT,
    MUSE_UI_TOUCH_SWIPE_RIGHT,
    MUSE_UI_TOUCH_SWIPE_UP,
    MUSE_UI_TOUCH_DRAG,   /* muse_ui_bench_drag's: muse_ui_bench_touch drops it */
} muse_ui_touch_t;
void muse_ui_bench_touch(muse_ui_touch_t kind, int x, int y);
/* A drag, played as the touches above are: it presses at (x1, y1), its point
 * follows the clock on the straight line to (x2, y2) over ms, and it lets go
 * there. Points off the screen go to its edge, and ms to the nearest of these
 * limits. */
#define MUSE_UI_DRAG_MS_MIN 50
#define MUSE_UI_DRAG_MS_MAX 2000
void muse_ui_bench_drag(int x1, int y1, int x2, int y2, int ms);

/*
 * A guarded drag (Muse apps' app.control tap and drag: apps/apps_touch.h), played as muse_ui_bench_drag's is (a tap is a drag
 * to its own point), from a slot of its own that a bench request never replaces, with three checks of its caller's, all called
 * on the LVGL task from inside the input read, with nothing of LVGL's in between:
 * - At the read that takes it, the real touch is read first: a finger on the screen refuses it (MUSE_UI_GUARD_FINGER) and LVGL
 *   gets that read, the finger's own; so does a finger LVGL still holds from its last read (lv_indev_get_state), one lifting
 *   on this very read, whose press LVGL would otherwise carry on with the drag's point. Otherwise admit(x1, y1) says whether
 *   it may press there, before LVGL sees the point (false: MUSE_UI_GUARD_REFUSED, and LVGL gets the real read).
 * - At every read after that, the real touch is read into a read of its own, which LVGL never sees, and keep(x, y) is asked
 *   about the point this read would give, its release's included. A finger on the screen, or a keep that says false, cuts the
 *   drag: lv_indev_wait_release, then a release at the last point given, so LVGL sends the object pressed PRESS_LOST and no
 *   RELEASED and no click, and presses nothing more until the next touch (MUSE_UI_GUARD_CUT_FINGER, MUSE_UI_GUARD_CUT).
 * - end(how, ms) once, with how long it played: inside the take's read for a refusal, else at the start of the first read
 *   after its release went out, when LVGL has sent all that the release made it send.
 * False, with nothing asked and end never called, on a board with no touch to script (as above) or while a guarded drag
 * waits to be taken; true once it waits. guard must outlive it (a static). Points and ms as muse_ui_bench_drag's.
 * muse_ui_guarded_withdraw takes back one that is still waiting: true when it did (its end never comes), false when it had
 * been taken or there was none. Any task.
 */
typedef enum {
    MUSE_UI_GUARD_PLAYED,      /* it played to its release */
    MUSE_UI_GUARD_REFUSED,     /* admit said no: nothing was pressed */
    MUSE_UI_GUARD_FINGER,      /* a finger was on the screen at the take: nothing was pressed */
    MUSE_UI_GUARD_CUT,         /* keep said no: lifted early, the press lost */
    MUSE_UI_GUARD_CUT_FINGER,  /* a finger came down: lifted early the same way */
} muse_ui_guard_end_t;
typedef struct {
    bool (*admit)(int x, int y);
    bool (*keep)(int x, int y);
    void (*end)(muse_ui_guard_end_t how, uint32_t ms);
} muse_ui_guard_t;
bool muse_ui_guarded_drag(int x1, int y1, int x2, int y2, int ms, const muse_ui_guard_t *guard);
bool muse_ui_guarded_withdraw(void);
#endif
