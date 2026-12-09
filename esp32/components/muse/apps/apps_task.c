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

#include "apps_task.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_BENCH
#include "esp_timer.h"
#endif

#include "apps_alarm.h"
#include "apps_ask.h"
#include "apps_io.h"
#include "apps_json.h"
#include "apps_lv.h"
#include "apps_net.h"
#include "apps_port.h"
#include "apps_snapshot.h"
#include "apps_store.h"
#include "apps_touch.h"
#include "apps_ui.h"
#include "apps_values.h"
#include "apps_vm.h"
#include "apps_vmio.h"
#include "muse_lua_apps.h"
#include "muse_input.h"
#include "muse_state.h"

/*
 * The app task, and the glue muse_ui calls on the LVGL task (muse_lua_apps.h). apps_task.h has the contract; this is how
 * the three kinds of task meet.
 *
 * Who touches what. The app task alone runs Lua and owns the runtime, the package and its own state (T below). The
 * LVGL task alone makes LVGL calls (apps_lv), and owns its own state (L). They meet in the record (record_t, in
 * PSRAM): word-sized atomics with one writer each (hung's two take turns), read and written with plain loads and
 * stores (no read-modify-write: PSRAM doesn't promise one), and the rest under a lock. The LVGL task never waits for
 * the app task: it posts with no wait and takes locks with a 2 ms try. The app task waits for the LVGL task only with
 * a bound (a reset, a pass of the apply step). The callers wait for the app task with a bound and poll, so a hung app
 * task can't hold them.
 *
 * The locks. None is held across an allocation, a call into the app, or a wait for another task's progress (a reset,
 * an answer); the record's and a request's are held while apps_ui_dump takes the UI lock, which the LVGL task holds
 * for one pass of the apply step at most.
 * - s_rec_lock: the record's status, taken by the app task to write it and by apps_task_status to copy it;
 * - s_req_lock: a request's last fields and the caller's buffers, which the app task writes only while the caller
 *   still waits; a caller that gives up marks the request abandoned under it, and the app task writes nothing more;
 * - s_names_lock: what the LVGL task reads of the apps (the app that runs, the store's list for the launcher, a crash
 *   card to show), written by the app task and by the store's owner, the I/O worker;
 * - apps_port_ui_lock: the widget table (apps_ui.h), and the table's pointer in apps_lv (apps_lv_set_ui).
 * The order, where two are held: s_req_lock or s_rec_lock, then the UI lock.
 *
 * An app's end, the reset and the package's bytes: apps_task.h. The reset is a pair of counters: the app task asks
 * (reset_req), the LVGL task runs apps_lv_reset in muse_apps_ui_supervise, before any apply in the frame and while the
 * screen sleeps, and says so (reset_done). A table is published only while no reset is outstanding, so no pass meets
 * a new table before the old one's objects are gone. Only an app whose table was published asks for a reset when it
 * ends; its package, if the reset didn't come in time, is parked, and freed by the app task once reset_done reaches
 * it. So at most one package is parked: until its reset has run no table is published, and an app that ends with its
 * table unpublished frees its package at once.
 *
 * The layer's place. The app task asks (front_req, tagged with the asking app); the LVGL task carries it out in
 * muse_apps_ui_supervise, holds a front back during a voice turn and until the app's table is published, and decides
 * at the turn's end, after it has seen the frame's requests. What it knows of an app goes when another begins.
 *
 * The echo. An app's print only queues its line (apps_port_log); the app task prints the queue after every call and in
 * its housekeeping (apps_port_log_drain), never inside a call, so a console another task holds never counts against an
 * app's wall clock.
 *
 * The alarms. They are the system's (apps_alarm.h): the esp_timer task marks one fired, rings and wakes the screen, and posts
 * APPS_EV_ALARM with no payload and no wait (on_alarm_fired: once while the loop hasn't looked, and never into the last REQ_ROOM
 * slots); the app task delivers on every round, whatever woke it (deliver_alarms), so a post that finds the queue full loses
 * nothing: the alarm keeps its slot in the table, and the loop comes round at least once a second (C22). An alarm of the app that
 * runs fronts it (request_front, C11) and calls alarm(name); any other is a launch of that app (the I/O worker's job, C5:
 * muse_apps_launch_alarm) that the alarm waits for, in its slot, until the app runs, and then it is delivered as above, after
 * start(). A launch has an identity, the gen of the last firing it was asked for, and the worker reports each outcome with a post
 * (APPS_EV_ALARM_LAUNCH): one the worker refused is asked for again each second and given up after APPS_TASK_ALARM_REFUSED_MS, one it
 * took is waited for until APPS_TASK_ALARM_BACKSTOP_MS, and a launch whose alarms are gone runs nothing. Every app's end tells the
 * alarms (end_alarms): the ring ends with the app that was told it, and an app that its alarm launched and that crashed loses its
 * alarms. What they record to log, the app task prints (drain_logs: in housekeeping and after each call, never inside one).
 *
 * The store (apps_store.h). The task submits the mount job once the boot lets it (I2, boot_open: the Link has registered or won't
 * come up, or APPS_BOOT_DEADLINE_MS has passed; at its start or at a round), and housekeeping asks again every APPS_STORE_RETRY_MS
 * while the worker refuses it (the worker's first step mounts too: apps_io_set_first). Housekeeping also offers the values' saves that wait
 * and brings the alarms' records in line (apps_values_tick): the names an app touched are its records' to follow (an arming or a
 * cancel in the port, a firing that is told or given up on here, and a cancel of all of an app's alarms, the budget's, a crash's or a
 * remove's, through apps_alarm_take_cancelled), and the records the mount handed over whose names nothing touched are armed again
 * there. An app's end writes the save of it that waits (apps_values_flush), whatever the write budget says. A failure of the values'
 * backend, and a budget that begins to hold an app's saves back, are each said once per streak, in the app's log if it runs. The
 * quarantine's marker (apps_store_marker) is marked at every launch (begin_app) and cleared at every end that isn't a reset (end_app,
 * no_app).
 */

static const char *TAG = "muse_apps";

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* 56 KB of PSRAM (the amended constraint): Task 4's review measured luaL_Buffer-heavy recursion at about 990 B per C
 * level on Xtensa. */
#define APPS_TASK_STACK 57344
#define APPS_TASK_PRIORITY 2       /* under the draw threads, at 3 */
#define APPS_TASK_HUNG_PRIORITY 1  /* a hung call's: whatever it spins on, the rest comes first */
#define APPS_TASK_CORE 1
#define CAPS_PSRAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

#define RECEIVE_MS 1000      /* C22: the loop comes round at least once a second */
#define POLL_MS 10           /* how often a task waiting on another looks again */
#define REQ_ROOM 2           /* slots of the queue a touch leaves to requests */
#define STATUS_LOCK_MS 200   /* apps_task_status's wait for the record */
#define LOCK_MS 1000         /* the app task's for the record and the names, held by others only for copies */
#define NAMES_LOCK_MS 2      /* the LVGL task's: it tries again next frame */
#define REFUSAL_CARD_MS 10000  /* a pick's one more try is refused within this, or a refusal after it is another launch's */
#define REFRESH_MS 1000      /* while an app runs, the record's log and dump are at most this old */
#define SETTLE_MAX_MS 60000
#define ALARM_RETRY_MS 1000  /* a launch the I/O worker refused is asked for again this much later */
#define KEEP_AWAKE_POKE_MS 1000  /* while an app keeps the screen awake and is in front, the idle timer is poked this often */
#define ALARM_PASSES 3       /* looks at the table in one round: another comes when telling an app ended it, or a launch was given up */
#define FIRST_LINE_MAX 160   /* a crash card's line, and a failed run's */
#define SHOWN_MAX 40         /* text an app supplied, as a message shows it (apps_ui.h) */
#define WHAT_MAX (APPS_PATH_MAX + 32)

#define NO_WARNED ((size_t)-1)

#define MSG_HUNG APPS_TASK_MSG_HUNG
#define MSG_BUSY APPS_TASK_MSG_BUSY
#define MSG_DOWN APPS_TASK_MSG_DOWN
#define MSG_SELF "the app task can't wait for itself"
#define MSG_ASLEEP "layout not checked: the screen was asleep"
#define MSG_EXITED "the app exited (sys.exit)"

static const char *const KINDS[] = {"label", "button", "box", "arc", "bar", "image", "spinner"};
_Static_assert(ARRAY_LEN(KINDS) == APPS_W_SPINNER + 1, "a name for each kind of widget");

/* ---- Requests ---- */

typedef enum { REQ_RUN, REQ_LAUNCH, REQ_STOP, REQ_COMPILE, REQ_MESSAGE } req_op_t;

/* A caller's request (run, stop, compile, message), which it waits for, or a launch, which nobody waits for. One PSRAM
 * block; a compile's copy of the package's code follows it, or a message's event and data. */
typedef struct {
    uint8_t op;
    bool front;                 /* a run's and a launch's place; a message's show */
    int settle_ms;
    apps_pkg_t *pkg;            /* a run's: the request's until the app task takes it */
    char id[APPS_ID_MAX + 1];   /* a launch's and a message's */
    uint16_t memory_kb;         /* a compile's, and its copy of the .lua files, main first */
    int n_code;
    apps_code_t code[APPS_MAX_FILES];
    const char *event, *data;   /* a message's, in the block: NUL-terminated, data data_len bytes */
    size_t data_len;
    bool by_id;                 /* a run's: a launch by id, which fronts an app of pkg's id that runs (F10) */
    bool for_room;              /* a stop's: for a launch's room (apps_task_stop_for_room) */
    uint32_t alarm_upto;        /* a run's: the identity of a launch for alarms (apps_alarm_wanted), or 0 */
    apps_status_t *st;          /* the caller's buffers */
    char *err;
    size_t err_len;
    /* Under s_req_lock. */
    bool finished, abandoned, ok;
    char *reply;                /* a message's answer: the caller takes it; the block's until then */
    uint8_t holders;            /* the caller and the app task (a launch: the app task); the last to let go frees it */
} req_t;

/* ---- The record ---- */

typedef struct {
    atomic_uint in_call;       /* app task: a call into the app runs */
    atomic_uint committed;     /* app task: calls into the app that have ended (call_finish), stored after in_call's 0: the apply
                                * step's cue (apply_step) */
    atomic_uint call_started;  /* app task: when it began, apps_port_mono_ms's low 32 bits; stored before in_call */
    atomic_uint call_stolen;   /* app task: apps_rt_stolen_ms then; stored before call_started */
    atomic_uint app_gen;       /* app task: the current app's number; touches, show and hide carry it */
    atomic_uint published;     /* app task: its table is published */
    atomic_uint waiting;       /* app task: it waits for a reset, with a table to publish or a package to free */
    atomic_uint reset_req;     /* app task: resets asked for */
    atomic_uint reset_done;    /* LVGL task: resets run */
    atomic_uint front_req;     /* app task: the last front or back request (front_word) */
    /* The supervisor sets it, and the app task clears it once the hung app is gone: never at once, as the supervisor
     * sets it only during a call, and the app task acts on it only after the call has returned. */
    atomic_uint hung;
    atomic_uint dropped;       /* LVGL task: touches the queue had no room for, since boot */
    /* Under s_rec_lock; the app task, its only writer, reads them without it. */
    apps_status_t st;
    bool loaded;               /* an app is loaded: apps_task_status reads dropped_events live */
    size_t heap_bytes;         /* its Lua heap at the last refresh (apps_vm_mem_used), and its package's blocks (N3) */
    size_t pkg_bytes;
    uint32_t dropped_base;     /* dropped when it was launched */
    /* Under s_names_lock. */
    struct {
        bool running;                       /* the app below runs: from when it is up (start() has returned) until
                                             * it ends */
        char id[APPS_ID_MAX + 1], name[25]; /* the last app launched, and the name it shows (the hung card's too) */
        uint32_t gen;                       /* its app_gen (app.control tap and drag read it with the id) */
        int list_n;                         /* the store's apps, most recent first (apps_task_set_list) */
        apps_listed_t list[APPS_TASK_LIST_MAX];
        bool card;                          /* a crash card to show, once reset card_after has run */
        uint32_t card_after;
        char card_name[25], card_line[FIRST_LINE_MAX];
        char refused[FIRST_LINE_MAX];       /* the last launch refusal's words (apps_task_launch_refused), for the launcher's card */
    } names;
    apps_listed_t rows[APPS_TASK_LIST_MAX];  /* the LVGL task's alone: the launcher's apps, copied out of names */
} record_t;

static atomic_bool s_up;
static TaskHandle_t s_task;
static QueueHandle_t s_queue;
static record_t *s_rec;
static StaticSemaphore_t s_rec_lock_buf, s_req_lock_buf, s_names_lock_buf;
static SemaphoreHandle_t s_rec_lock, s_req_lock, s_names_lock;
static atomic_bool s_launcher_wanted;  /* any task asks; the LVGL task shows it */
static atomic_bool s_alarm_posted;     /* the esp_timer task posted APPS_EV_ALARM and the loop hasn't looked at the table since */
static atomic_bool s_list_changed;     /* the store gave a new list: the LVGL task shows the launcher again if it is up */
static atomic_bool s_vm_posted;        /* the network worker posted APPS_EV_VM_DONE and the loop hasn't taken the results since */
static atomic_uint s_vm_gen;           /* the app whose vm requests are wanted (its app_gen), 0 when none: the worker skips the rest */
static atomic_bool s_ask_posted;       /* a turn's end posted APPS_EV_ASK_DONE and the loop hasn't taken the results since */

/* ---- The app task's own ---- (plain state of one task: PSRAM, I2) */

typedef struct parked {
    struct parked *next;
    apps_pkg_t *pkg;
    void *images[APPS_RT_IMAGES_MAX];  /* its runtime's images (apps_rt_images_take), which objects drew from too */
    int n_images;
    uint32_t reset;  /* freed once this reset has run */
} parked_t;

static EXT_RAM_BSS_ATTR struct {
    apps_rt_t *rt;
    apps_pkg_t *pkg;
    uint32_t gen;
    bool shown;              /* show() came last, not hide() */
    bool abandoned;          /* it hung: none of its code runs again */
    bool publish;            /* its table waits for a reset to be published */
    bool was_published;      /* its table was published: objects may draw from its package */
    req_t *pending;          /* the run that waits for its settle */
    int64_t settle_until;
    char what[WHAT_MAX];     /* what a crash now is, to the pending run */
    int64_t call_began;
    uint32_t call_stolen;    /* apps_rt_stolen_ms when the call began: the time others took from the core isn't the call's */
    uint8_t cpu_pct;         /* what the runtime last said of the share of a window its calls took (apps_rt_cpu_pct) */
    uint32_t worst_ms;
    bool dirty;              /* the app ran since the record was refreshed */
    int64_t refresh_at;
    size_t warned;           /* the bytes of apps_rt_warnings that the record has taken; NO_WARNED until the run has taken
                              * main.lua's own, after start() */
    parked_t *parked;
    /* The launch for alarms in flight (one app at a time): its app ("" for none), its identity (the gen of the last firing it was asked
     * for, which apps_alarm_wanted answers for), when it was first asked for, when a refused one may be asked for again, and whether the
     * worker took it (queued, since alarm_queued_at): then only its result, or the backstop, ends the wait. */
    char alarm_app[APPS_ID_MAX + 1];
    uint32_t alarm_upto;
    int64_t alarm_since, alarm_retry, alarm_queued_at;
    bool alarm_queued;
    bool run_alarm;           /* the app that runs was launched for its alarms, and no delivery round has come since it began (P1) */
    bool exit_asked;          /* sys.exit() was called in the call that runs: the app ends when it returns (call_end) */
    bool keep_awake;          /* sys.keep_awake(true): while the layer is in front, the idle timer is poked each second */
    int64_t poke_at;          /* the earliest the next poke may be (apps_port_mono_ms) */
    bool boot_open;           /* I2: the boot's mount may go (boot_open) */
} T;

/* I2: the Link's word on the boot's mount (muse_lua_apps.h): the first one stays. Any task; internal, as an atomic. */
enum { BOOT_WAITING, BOOT_REGISTERED, BOOT_OFFLINE };
static atomic_int s_boot_word;

/* ---- The LVGL task's own ---- (plain state of one task: PSRAM, I2) */

static EXT_RAM_BSS_ATTR struct {
    bool in_turn;
    bool dark;               /* the screen was dark at the last frame (apps_port_dark) */
    bool turn_ended;         /* the next supervise decides the layer's place */
    uint32_t gen;            /* the app (app_gen) the two below are about */
    bool front_before_turn;  /* it was in front when the voice turn began */
    bool want_front;         /* it asked for the front: carried out out of a turn, once its table is published */
    uint32_t front_seen;
    bool hung_card;          /* the supervisor's card, still to show (a voice turn holds it back) */
    uint32_t hung_gen;       /* the app it is about */
    char hung_name[25];
    apps_lv_app_t launcher[APPS_TASK_LIST_MAX];  /* what apps_lv_show_launcher is given: s_rec->rows, and the app that runs */
    char running[APPS_ID_MAX + 1];
    uint32_t hold_refusals;  /* s_launch_refusals when the launcher's last pick was made: a refusal since ends its hold */
    uint32_t hold_memory_refusals;  /* s_launch_memory_refusals then: one since tries the pick once more (I1) */
    char hold_id[APPS_ID_MAX + 1];  /* the app it picked */
    bool retried;            /* the pick was asked for once more, without the launcher: its refusal is said on a card too */
    int64_t retried_ms;      /* when (apps_port_mono_ms): REFUSAL_CARD_MS after it, a refusal is no longer taken for that try's */
    bool refusal_card;       /* a pick's refusal, still to show (a voice turn holds it back) */
    char refusal_name[25], refusal_why[FIRST_LINE_MAX];
    uint32_t applied;        /* s_rec->committed at the last pass of the apply step: what is on the layer */
    uint32_t held;           /* the committed count last counted as held back by a call (a skip) */
    uint8_t held_frames;     /* frames that found a change held back since the last pass */
} L;

_Static_assert(APPS_TASK_LIST_MAX <= APPS_LV_LAUNCHER_MAX, "the carousel holds every app of the list");

static atomic_bool s_covering;  /* the LVGL task's: the layer is in front or a card is shown */
/* Launches refused before their app began (apps_task_launch's, launch_id's, the I/O worker's: apps_task_launch_refused): a count
 * of several writers, so internal, as an atomic. The LVGL task ends the launcher's hold when it moves (muse_apps_ui_supervise). */
static atomic_uint s_launch_refusals;
/* Of those, the ones for want of memory (for_memory), counted before the total: the glue tries the pick once more for one. */
static atomic_uint s_launch_memory_refusals;
/* The app_gen of the app last stopped for a launch's room (apps_task_stop_for_room; 0 for none), set by the app task before its end posts
 * its back request: the LVGL task leaves the launcher's hold to the launch then (follow_front), so the watch doesn't show between the
 * launcher and the app, and a refusal of the launch still finds the hold to end, with its card. Internal, as an atomic. */
static atomic_uint s_room_stop_gen;

/* The words a refusal for want of memory begins with: an admission's (APPS_MSG_SHORT_*, apps_pkg.h), or a block the floor or the heap
 * refused while the app was loaded or made (the store's and apps_rt_new's "out of memory: ..."). */
#define SHORT_OF_MEMORY "the gadget is short of memory "
#define OUT_OF_MEMORY "out of memory"

/* Whether why, a launch's refusal in the words it was logged with, is for want of memory: the refusal a launch can meet because of what
 * the launcher holds (its icons). No other refusal is. */
static bool for_memory(const char *why) {
    return why != NULL &&
           (strncmp(why, SHORT_OF_MEMORY, strlen(SHORT_OF_MEMORY)) == 0 || strncmp(why, OUT_OF_MEMORY, strlen(OUT_OF_MEMORY)) == 0);
}

/* ---- Small things ---- */

/* How much of s, which is longer than n bytes, to keep so as to cut at most n bytes on a character boundary. */
static size_t utf8_cut(const char *s, size_t n) {
    for (int i = 0; i < 3 && n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80; i++) {
        n--;
    }
    return n;
}

/* text (NULL: "") into out, cap bytes with the NUL, cut on a character boundary. NULL out or no room: nothing. */
static void put_text(char *out, size_t cap, const char *text) {
    if (out == NULL || cap == 0) {
        return;
    }
    text = text != NULL ? text : "";
    size_t n = strlen(text);
    if (n >= cap) {
        n = utf8_cut(text, cap - 1);
    }
    memcpy(out, text, n);
    out[n] = '\0';
}

/* text's first line, cut to fit out. */
static void first_line(const char *text, char *out, size_t cap) {
    text = text != NULL ? text : "";
    size_t n = strcspn(text, "\n");
    if (n >= cap) {
        n = utf8_cut(text, cap - 1);
    }
    memcpy(out, text, n);
    out[n] = '\0';
}

/* item joins out's "; "-separated list (cap bytes), whole or not at all. */
static void add_warning(char *out, size_t cap, const char *item) {
    if (item == NULL || item[0] == '\0') {
        return;
    }
    size_t used = strlen(out), len = strlen(item), sep = used > 0 ? 2 : 0;
    if (used + sep + len >= cap) {
        return;
    }
    memcpy(out + used, "; ", sep);
    memcpy(out + used + sep, item, len + 1);
}

/* s, which the app supplied, as a message shows it (apps_ui.h): valid UTF-8 as it is, a control byte or anything else
 * as '?', and cut at SHOWN_MAX bytes (a character is never split) with "..." after the cut. */
static void shown(char out[SHOWN_MAX + 4], const char *s) {
    const unsigned char *p = (const unsigned char *)s, *end = p + strlen(s);
    size_t used = 0;
    while (p < end) {
        size_t n = 1;
        bool keep = *p >= 0x20 && *p != 0x7F;
        if (*p >= 0x80) {
            int k = apps_json_utf8_len(p, end);
            keep = k > 0;
            n = keep ? (size_t)k : 1;
        }
        size_t take = keep ? n : 1;
        if (used + take > SHOWN_MAX) {
            memcpy(out + used, "...", 3);
            used += 3;
            break;
        }
        if (keep) {
            memcpy(out + used, p, n);
        } else {
            out[used] = '?';
        }
        used += take;
        p += n;
    }
    out[used] = '\0';
}

static uint32_t kb(size_t bytes) {
    return (uint32_t)((bytes + 1023) / 1024);
}

static uint32_t now32(void) {
    return (uint32_t)apps_port_mono_ms();
}

/* What was recorded to be logged, printed by the app task outside any call (its wall clock must not run for the console, which
 * another task's long reply can hold): the alarms' (what the esp_timer task did, and the calls that changed the table), then the
 * apps' echo. */
static void drain_logs(void) {
    apps_alarm_log_drain();
    apps_port_log_drain();
}

/* The LVGL task has run reset n, or a later one. */
static bool reset_ran(uint32_t n) {
    return (int32_t)(atomic_load(&s_rec->reset_done) - n) >= 0;
}

static void free_pkg(apps_pkg_t *pkg) {
    if (pkg != NULL) {
        apps_pkg_free(pkg, apps_port_free);
        apps_port_free(pkg);
    }
}

static bool rec_take(int ms) {
    return xSemaphoreTake(s_rec_lock, pdMS_TO_TICKS(ms)) == pdTRUE;
}

static void rec_give(void) {
    xSemaphoreGive(s_rec_lock);
}

static bool names_take(int ms) {
    return xSemaphoreTake(s_names_lock, pdMS_TO_TICKS(ms)) == pdTRUE;
}

static void names_give(void) {
    xSemaphoreGive(s_names_lock);
}

/* Held only for flags and copies into a caller's buffers, never across a wait for another task. */
static void req_take(void) {
    xSemaphoreTake(s_req_lock, portMAX_DELAY);
}

static void req_give(void) {
    xSemaphoreGive(s_req_lock);
}

/* ---- Requests: both sides ---- */

static req_t *new_req(uint8_t op, size_t extra) {
    req_t *r = heap_caps_calloc(1, sizeof *r + extra, CAPS_PSRAM);
    if (r != NULL) {
        r->op = op;
        r->holders = 2;
    }
    return r;
}

static void free_req(req_t *r) {
    free_pkg(r->pkg);
    apps_port_free(r->reply);
    heap_caps_free(r);
}

/* A holder lets go of r; the last frees it. */
static void release(req_t *r) {
    req_take();
    bool last = --r->holders == 0;
    req_give();
    if (last) {
        free_req(r);
    }
}

/* Its caller still waits for it. */
static bool wanted(req_t *r) {
    req_take();
    bool still = !r->abandoned;
    req_give();
    return still;
}

/* ---- The record ---- */

#if CONFIG_MUSE_BENCH
/* The bench's apply summary (perf plan Task 2): the calls of the app's that have ended since boot, counted here alone (call_finish)
 * and read by the LVGL task (muse_apps_ui_tick). */
static EXT_RAM_BSS_ATTR volatile uint32_t s_calls_ended;
/* Fix round 1 (ruling P15): the kind of the call that runs, told to apps_lv at its end for the slow frame's ended= (apps_lv.h,
 * APPS_LV_CALL_*): a timer's or a widget event's when the call is begun as one (call_kind), any other otherwise (other is zero, so the
 * first call since boot is one too). The app task's. */
static EXT_RAM_BSS_ATTR uint8_t s_call_kind;
_Static_assert(APPS_LV_CALL_OTHER == 0, "a call begun as no kind is an other, from boot on");
/* The bench's '>apply poll on|off' (muse_apps_bench_poll): held off, the call-end poll doesn't run and frame_tick's pass alone applies.
 * The console's task alone writes it, the LVGL task reads it. */
static EXT_RAM_BSS_ATTR atomic_bool s_poll_held;

static void call_kind(uint8_t kind) {
    s_call_kind = kind;
}

/* apps_ui_dump, with the time it holds the UI lock handed to apps_lv before the lock is let go, for the summary's dump_hold. */
static size_t dump_timed(const apps_ui_t *ui, char *out, size_t cap, int *dropped) {
    if (ui == NULL) {
        return apps_ui_dump(ui, out, cap, dropped);
    }
    apps_port_ui_lock();
    int64_t t0 = esp_timer_get_time();
    size_t len = apps_ui_dump_held(ui, out, cap, dropped);
    apps_lv_bench_dump_hold((uint32_t)(esp_timer_get_time() - t0));
    apps_port_ui_unlock();
    return len;
}
#else
static inline void call_kind(uint8_t kind) {
    (void)kind;
}
#endif

/* The current app's status from its runtime, into st: the record's (its lock held) or a caller's copy (the request's
 * lock held). What the launch set (who the app is, its limit, its warnings) stays. */
static void fill_status(apps_status_t *st) {
    apps_vm_t *vm = apps_rt_vm(T.rt);
    apps_ui_t *ui = apps_rt_ui(T.rt);
    st->state = T.abandoned ? APPS_STATE_HUNG : apps_rt_state(T.rt);
    put_text(st->last_error, sizeof st->last_error, apps_rt_last_error(T.rt));
    apps_rt_log_tail(T.rt, INT_MAX, st->log_tail, sizeof st->log_tail);
    int dropped = 0;
#if CONFIG_MUSE_BENCH
    dump_timed(ui, st->ui_dump, sizeof st->ui_dump, &dropped);
#else
    apps_ui_dump(ui, st->ui_dump, sizeof st->ui_dump, &dropped);
#endif
    st->ui_truncated = dropped;
    st->instructions = apps_vm_instructions(vm);
    st->mem_kb = kb(apps_vm_mem_used(vm));
    st->peak_kb = kb(apps_vm_mem_peak(vm));
    st->worst_dispatch_ms = T.worst_ms;
    st->cpu_pct = T.cpu_pct;
    st->stack_free = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
    st->widgets = apps_ui_count(ui);
    st->front = apps_lv_front();
    st->dropped_events = atomic_load(&s_rec->dropped) - s_rec->dropped_base;
}

/* After a run settles, when an app ends, and at most once a second while it runs. */
static void refresh_record(void) {
    if (T.rt == NULL) {
        return;
    }
    if (rec_take(LOCK_MS)) {
        fill_status(&s_rec->st);
        s_rec->heap_bytes = apps_vm_mem_used(apps_rt_vm(T.rt));
        rec_give();
    }
    T.dirty = false;
    T.refresh_at = apps_port_mono_ms() + REFRESH_MS;
}

/* The app task answers r: if its caller still waits, it gets ok, err, the status and a message's reply (which the app
 * task frees otherwise); then the app task lets go. */
static void complete_with(req_t *r, bool ok, const char *err, char *reply) {
    if (r == NULL) {
        apps_port_free(reply);
        return;
    }
    req_take();
    bool waits = !r->abandoned;
    if (waits) {
        r->ok = ok;
        r->reply = reply;
        put_text(r->err, r->err_len, err);
        if (r->st != NULL) {
            memcpy(r->st, &s_rec->st, sizeof *r->st);
            if (T.rt != NULL && T.dirty) {
                fill_status(r->st);  /* the record is older than what has happened since */
            }
            r->st->front = apps_lv_front();
        }
    }
    r->finished = true;
    bool last = --r->holders == 0;
    req_give();
    if (!waits) {
        apps_port_free(reply);
    }
    if (last) {
        free_req(r);
    }
}

static void complete(req_t *r, bool ok, const char *err) {
    complete_with(r, ok, err, NULL);
}

/* The app task's word on the app that runs, for the launcher and the store (apps_task_running). */
static void set_running(bool running) {
    if (names_take(LOCK_MS)) {
        s_rec->names.running = running;
        names_give();
    }
}

/* The crash card, for the LVGL task to show once reset `after` has run, so that the reset can't take it down. */
static void post_card(const char *line, uint32_t after) {
    if (names_take(LOCK_MS)) {
        s_rec->names.card = true;
        s_rec->names.card_after = after;
        const char *name = s_rec->st.name[0] != '\0' ? s_rec->st.name : s_rec->st.id;
        put_text(s_rec->names.card_name, sizeof s_rec->names.card_name, name);
        put_text(s_rec->names.card_line, sizeof s_rec->names.card_line, line);
        names_give();
    }
}

/* ---- The table, the reset and the package ---- */

/* waiting asks the LVGL task to wake the app task after a reset. It is set before the app task looks at reset_done, so
 * a reset that runs between the look and the store can't go unnoticed until the loop's next round. */
static void update_waiting(void) {
    atomic_store(&s_rec->waiting, T.publish || T.parked != NULL ? 1u : 0u);
}

/* The current app's table is published once no reset is outstanding: no pass meets it before the last app's objects are
 * gone (apps_lv_reset would take its objects down with them). */
static void try_publish(void) {
    if (!T.publish || T.rt == NULL) {
        return;
    }
    atomic_store(&s_rec->waiting, 1);
    if (reset_ran(atomic_load(&s_rec->reset_req))) {
        apps_port_ui_lock();
        apps_lv_set_ui(apps_rt_ui(T.rt));
        apps_port_ui_unlock();
        atomic_store(&s_rec->published, 1);
        T.publish = false;
        T.was_published = true;
    }
    update_waiting();
}

static void unpublish(void) {
    T.publish = false;
    apps_port_ui_lock();
    apps_lv_set_ui(NULL);
    apps_port_ui_unlock();
    atomic_store(&s_rec->published, 0);
    update_waiting();
}

static uint32_t ask_reset(void) {
    uint32_t n = atomic_load(&s_rec->reset_req) + 1;
    atomic_store(&s_rec->reset_req, n);
    return n;
}

static bool wait_reset(uint32_t n) {
    int64_t until = apps_port_mono_ms() + APPS_TASK_RESET_MS;
    while (!reset_ran(n)) {
        if (apps_port_mono_ms() >= until) {
            ESP_LOGW(TAG, "the screen didn't take the app down within %d ms: its package waits for that",
                     APPS_TASK_RESET_MS);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    return true;
}

static void free_images(void *const *images, int n) {
    for (int i = 0; i < n; i++) {
        apps_port_free(images[i]);
    }
}

/* Image objects draw from the package's bytes and from the runtime's images (apps_rt_images_take) until the reset has run: free them
 * then, never before. */
static void release_pkg(apps_pkg_t *pkg, void *const *images, int n_images, uint32_t reset) {
    if (pkg == NULL && n_images == 0) {
        return;
    }
    atomic_store(&s_rec->waiting, 1);
    if (reset_ran(reset)) {
        free_pkg(pkg);
        free_images(images, n_images);
    } else {
        parked_t *p = heap_caps_malloc(sizeof *p, CAPS_PSRAM);
        if (p != NULL) {
            p->pkg = pkg;
            memcpy(p->images, images, (size_t)n_images * sizeof images[0]);
            p->n_images = n_images;
            p->reset = reset;
            p->next = T.parked;
            T.parked = p;
        } else {
            /* Kept for good: never freed early. */
            ESP_LOGE(TAG, "no memory to park %s's package: it is kept", pkg != NULL ? pkg->manifest.id : "an app");
        }
    }
    update_waiting();
}

static void free_parked(void) {
    for (parked_t **link = &T.parked; *link != NULL;) {
        parked_t *p = *link;
        if (reset_ran(p->reset)) {
            *link = p->next;
            free_pkg(p->pkg);
            free_images(p->images, p->n_images);
            heap_caps_free(p);
        } else {
            link = &p->next;
        }
    }
    update_waiting();
}

/* A front or back request is one word, so the LVGL task reads it whole: a count (only a change matters), the low bits
 * of the asking app's app_gen (the LVGL task drops a request of an app that has ended since), and front. */
#define FRONT_GEN_BITS 16
#define FRONT_GEN_MASK ((1u << FRONT_GEN_BITS) - 1u)

static uint32_t front_word(uint32_t count, uint32_t gen, bool front) {
    return (count << (FRONT_GEN_BITS + 1)) | ((gen & FRONT_GEN_MASK) << 1) | (front ? 1u : 0u);
}

/* Every front and back of the current app goes through here (C11): the LVGL task carries it out, holding a front back
 * during a voice turn and until the app's table is published. */
static void request_front(bool front) {
    uint32_t count = (atomic_load(&s_rec->front_req) >> (FRONT_GEN_BITS + 1)) + 1;
    atomic_store(&s_rec->front_req, front_word(count, T.gen, front));
}

/* ---- An app's end ---- */

typedef enum { END_STOPPED, END_REPLACED, END_EXITED, END_CRASHED, END_HUNG } end_t;
static const char *const END_NAMES[] = {"stopped", "replaced", "exited", "crashed", "hung"};

static void finish_run(void);

/* What the app's end means to the system's alarms (apps_alarm.h), the app being the one in the record. An app that its alarm launched
 * and that crashed (or hung) in start() or in the alarm() it was launched for loses every alarm it has (P1): it would arm its next in
 * start() before it raised, and the alarm would launch it again, for ever. Then the end is told, with how, so that a ring ends with the
 * app that was told it unless a firing with sound still waits. The window of the first closes with the app (and at the end of the
 * first delivery round after the run, whichever comes first). */
static void end_alarms(end_t how) {
    const char *id = s_rec->st.id;
    if (T.run_alarm && (how == END_CRASHED || how == END_HUNG)) {
        apps_alarm_cancel_app(id, how == END_HUNG ? "hung when its alarm launched it" : "crashed when its alarm launched it");
    }
    T.run_alarm = false;
    char why[24];
    snprintf(why, sizeof why, "app %s", END_NAMES[how]);
    apps_alarm_app_ended(id, why);
}

/* The time of the app's calls is counted by its runtime, in the windows of the duty cycle (whole seconds of apps_port_mono_ms:
 * apps_rt.h), where the same booking decides what is hot: cpu_pct is the share of the last whole window that its calls took. The
 * loop asks every round, at least once a second (C22), so an idle app's cpu_pct falls to 0 (and the windows that have ended are
 * closed, so the duty cycle's warning and kill come on time); the record takes a change at once. */
static void roll_window(void) {
    if (T.rt == NULL || T.abandoned) {
        return;
    }
    uint8_t pct = apps_rt_cpu_pct(T.rt, apps_port_mono_ms());
    if (pct != T.cpu_pct) {
        T.cpu_pct = pct;
        if (rec_take(LOCK_MS)) {
            s_rec->st.cpu_pct = pct;
            rec_give();
        }
    }
}

static void call_begin(void) {
    T.call_began = apps_port_mono_ms();
    T.call_stolen = apps_rt_stolen_ms();
    atomic_store(&s_rec->call_stolen, T.call_stolen);
    atomic_store(&s_rec->call_started, (uint32_t)T.call_began);
    atomic_store(&s_rec->in_call, 1);
}

/* The call is over: the counters (its time is the runtime's to book). A snapshot's drawing that held the core meanwhile isn't the
 * call's time (apps_rt_steal_ms), for the worst call as for the duty cycle. */
static void call_finish(void) {
    atomic_store(&s_rec->in_call, 0);
    atomic_store(&s_rec->committed, atomic_load(&s_rec->committed) + 1);  /* the app task's alone: a plain load and store */
#if CONFIG_MUSE_BENCH
    s_calls_ended++;
    apps_lv_bench_call_ended(s_call_kind);
    s_call_kind = APPS_LV_CALL_OTHER;
#endif
    int64_t took = apps_port_mono_ms() - T.call_began - (int64_t)(uint32_t)(apps_rt_stolen_ms() - T.call_stolen);
    if (took < 0) {
        took = 0;
    }
    if (took > (int64_t)T.worst_ms) {
        T.worst_ms = took > UINT32_MAX ? UINT32_MAX : (uint32_t)took;
    }
    T.dirty = true;
    drain_logs();  /* the call's echo, and the alarms' lines, now that its wall clock has stopped */
}

/* The hung app is gone: the task goes back to its priority and serves calls again. */
static void recover(void) {
    vTaskPrioritySet(NULL, APPS_TASK_PRIORITY);
    atomic_store(&s_rec->hung, 0);
}

/*
 * The current app ends, in the rulings' order (apps_task.h). stop() runs first for an app asked to end: its last word,
 * before anything is taken from it. Then:
 * 1. the pending run is answered (with its settle's result, or the crash, or the hang);
 * 2. the table is unpublished, so no pass reads it from here on;
 * 4. the record takes the crash record, the log, the dump and the counters;
 * 5. the runtime is freed, and its table with it (its runtime images taken from it first);
 * 3. the LVGL task takes the app's objects down (apps_lv_reset), and the app task waits for it, bounded;
 * 6. the package's bytes and the runtime images, which image objects drew from, go once that reset has run, parked until it
 *    does;
 * 7. a crash card, which the LVGL task shows once that reset has run.
 * The ruling allows 4 and 5 before 3, never 6 or 7. Only an app whose table was published can have objects up: any
 * other skips 3, its package goes at once in 6, and its card waits for the reset that is outstanding, if one is. A new
 * run (END_REPLACED) decides the layer's place; any other end puts it behind.
 */
static void end_app(end_t how) {
    atomic_store(&s_vm_gen, 0);  /* its requests still waiting for the network worker are skipped there, and its results dropped here */
    if (T.rt == NULL && T.pkg == NULL) {
        if (how == END_HUNG) {
            recover();
        }
        return;
    }
    if (how != END_CRASHED && how != END_HUNG && how != END_EXITED && T.pending != NULL) {
        finish_run();  /* the run settles before its app ends */
    }
    if (how <= END_EXITED && T.rt != NULL && !T.abandoned && apps_rt_state(T.rt) == APPS_STATE_RUNNING) {
        call_begin();
        apps_rt_stop(T.rt);
        call_finish();
        if (atomic_load(&s_rec->hung)) {
            T.abandoned = true;  /* stop() hung, and has come back since */
            how = END_HUNG;
        }
    }
    char line[FIRST_LINE_MAX] = "";
    if (how == END_CRASHED) {
        first_line(apps_rt_last_error(T.rt), line, sizeof line);
    }
    if (T.pending != NULL) {
        char err[WHAT_MAX + FIRST_LINE_MAX + 2];
        snprintf(err, sizeof err, "%s: %s", T.what, line);
        /* An app that called sys.exit() before its run settled (at main.lua's top level, in start(), or in the settle's first
         * moments) didn't give a running app: the run says so, and an alarm's launch of it is given up on like any that didn't run. */
        complete(T.pending, false, how == END_HUNG ? MSG_HUNG : how == END_EXITED ? MSG_EXITED : err);
        T.pending = NULL;
    }
    unpublish();
    refresh_record();
    if (rec_take(LOCK_MS)) {
        s_rec->loaded = false;
        rec_give();
    }
    ESP_LOGI(TAG, "stop %s: %s, peak %u KB, stack %u free", s_rec->st.id, END_NAMES[how], (unsigned)s_rec->st.peak_kb,
             (unsigned)s_rec->st.stack_free);
    end_alarms(how);
    apps_marker_clean_stop(apps_store_marker());  /* it ended without a reset */
    set_running(false);  /* the launcher lists it still while the store has it */
    /* Objects of a published table may draw the runtime's images until the reset, as they do the package: they go with it, after
     * the reset. An unpublished table's never had objects, and apps_rt_free frees them. */
    void *images[APPS_RT_IMAGES_MAX];
    int n_images = T.was_published ? apps_rt_images_take(T.rt, images) : 0;
    /* Its sounds end, however it ended (a crash or a hang ran no stop()): the mixer plays a clip from the package's bytes, which go
     * below, and lets go of them only once this returns (apps_port.h). */
    if (T.rt != NULL) {
        apps_port_sound_end_owner(apps_rt_gen(T.rt));
    }
    apps_rt_free(T.rt);  /* saves the store if a change is left in it (stop() has saved it when the app stopped) */
    T.rt = NULL;
    apps_values_flush(s_rec->st.id);  /* its last save is written now, even over the write budget (apps_values.h) */
    T.exit_asked = T.keep_awake = false;
    uint32_t reset;
    if (T.was_published) {
        reset = ask_reset();
        (void)wait_reset(reset);
        release_pkg(T.pkg, images, n_images, reset);
    } else {
        reset = atomic_load(&s_rec->reset_req);  /* the outstanding one, if any: a card mustn't come before it */
        free_pkg(T.pkg);
    }
    T.pkg = NULL;
    if (how == END_CRASHED) {
        post_card(line, reset);
    }
    if (how != END_REPLACED) {
        request_front(false);
    }
    if (how == END_HUNG) {
        recover();
    }
}

/* The supervisor marked a call hung and it has come back (or it was over by the time the mark was seen): nothing of the
 * app runs again. */
static void abandon(void) {
    T.abandoned = true;
    end_app(END_HUNG);
}

/* The warnings the runtime adds to a RUNNING app after the run began (the duty cycle's: they can come with a call or with a
 * pass of the timers, which makes none), into the record's. The warnings main.lua's table gave are the run's (run_locked). */
static void merge_warnings(void) {
    if (T.rt == NULL || T.warned == NO_WARNED || apps_rt_state(T.rt) != APPS_STATE_RUNNING) {
        return;
    }
    const char *all = apps_rt_warnings(T.rt);
    size_t have = strlen(all);
    if (have > T.warned && rec_take(LOCK_MS)) {
        const char *fresh = all + T.warned;
        add_warning(s_rec->st.warnings, sizeof s_rec->st.warnings, strncmp(fresh, "; ", 2) == 0 ? fresh + 2 : fresh);
        rec_give();
        T.warned = have;
    }
}

/* After a call into the app: whether it is still there. A hang the supervisor saw abandons it, a crash contains it. */
static bool call_end(void) {
    call_finish();
    if (atomic_load(&s_rec->hung)) {
        abandon();
        return false;
    }
    merge_warnings();
    if (T.rt != NULL && apps_rt_state(T.rt) == APPS_STATE_CRASHED) {
        end_app(END_CRASHED);
        return false;
    }
    if (T.exit_asked && T.rt != NULL) {
        end_app(END_EXITED);  /* sys.exit(): the callback has run to its end, and nothing else of the app runs after it */
        return false;
    }
    return true;
}

/* ---- A run ---- */

/* The blocks of a package that its app's end frees (N3: apps_task_footprint): its files (one byte for an empty one), manifest.json's
 * bytes, its messages and the apps_pkg_t. */
static size_t pkg_bytes(const apps_pkg_t *pkg) {
    size_t n = sizeof *pkg + pkg->manifest_len;
    if (pkg->manifest.messages_json != NULL) {
        n += strlen(pkg->manifest.messages_json) + 1;
    }
    for (int i = 0; i < pkg->count && i < APPS_MAX_FILES; i++) {
        n += pkg->files[i].len > 0 ? pkg->files[i].len : 1;
    }
    return n;
}

static void begin_app(apps_pkg_t *pkg) {
    const apps_manifest_t *m = &pkg->manifest;
    T.pkg = pkg;
    T.rt = NULL;
    T.shown = T.abandoned = T.publish = T.was_published = T.dirty = false;
    T.warned = NO_WARNED;
    T.worst_ms = 0;
    T.cpu_pct = 0;
    T.exit_asked = T.keep_awake = false;
    T.poke_at = 0;
    T.gen++;
    atomic_store(&s_rec->app_gen, T.gen);
    atomic_store(&s_vm_gen, T.gen);
    if (rec_take(LOCK_MS)) {
        memset(&s_rec->st, 0, sizeof s_rec->st);
        put_text(s_rec->st.id, sizeof s_rec->st.id, m->id);
        put_text(s_rec->st.name, sizeof s_rec->st.name, m->name);
        put_text(s_rec->st.version, sizeof s_rec->st.version, m->version);
        put_text(s_rec->st.warnings, sizeof s_rec->st.warnings, m->warnings);
        s_rec->st.limit_kb = m->memory_kb;
        s_rec->st.state = APPS_STATE_STOPPED;
        s_rec->loaded = true;
        s_rec->heap_bytes = 0;
        s_rec->pkg_bytes = pkg_bytes(pkg);
        s_rec->dropped_base = atomic_load(&s_rec->dropped);
        rec_give();
    }
    if (names_take(LOCK_MS)) {
        s_rec->names.running = false;  /* running once it is up */
        s_rec->names.card = false;  /* an earlier app's crash card not shown yet would come up over this one */
        put_text(s_rec->names.id, sizeof s_rec->names.id, m->id);
        put_text(s_rec->names.name, sizeof s_rec->names.name, m->name[0] != '\0' ? m->name : m->id);
        s_rec->names.gen = T.gen;
        names_give();
    }
    apps_marker_launch(apps_store_marker(), m->id);  /* a reset from here to its end counts toward its quarantine, if it is a crash */
    ESP_LOGI(TAG, "launch %s (%u KB)", m->id, (unsigned)m->memory_kb);
}

/* main.lua gave no app (it doesn't compile, or there is no room for it): nothing ran to keep, nothing was published,
 * so nothing points into the package and it goes at once. */
static void no_app(const char *err) {
    if (rec_take(LOCK_MS)) {
        s_rec->st.state = APPS_STATE_STOPPED;
        put_text(s_rec->st.last_error, sizeof s_rec->st.last_error, err);
        s_rec->loaded = false;
        rec_give();
    }
    ESP_LOGW(TAG, "launch %s: no app: %s", T.pkg->manifest.id, err);
    apps_marker_clean_stop(apps_store_marker());
    free_pkg(T.pkg);
    T.pkg = NULL;
    set_running(false);  /* the store keeps it: another launch may find the room */
    complete(T.pending, false, err);
    T.pending = NULL;
    request_front(false);
}

/* A pass of the apply step that has laid the app's widgets out: the first pass to end may have begun before the app's
 * last change, the second can't have. False when none came within APPS_TASK_LAYOUT_MS (the screen sleeps) or there is
 * no table to lay out. */
static bool wait_layout(void) {
    if (!atomic_load(&s_rec->published)) {
        return false;
    }
    apps_lv_stats_t stats;
    apps_lv_stats(&stats);
    uint32_t want = stats.applies + 2;
    int64_t until = apps_port_mono_ms() + APPS_TASK_LAYOUT_MS;
    for (;;) {
        apps_lv_stats(&stats);
        if ((int32_t)(stats.applies - want) >= 0) {
            return true;
        }
        if (apps_port_mono_ms() >= until) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

/* Run step 7: each visible widget past the round edge (Task 11's rule, written back by the apply step under the UI
 * lock) is a warning. The text is the app task's own field, read without the lock. */
static void add_overflow_warnings(char *out, size_t cap) {
    apps_ui_t *ui = apps_rt_ui(T.rt);
    struct {
        uint8_t slot;
        int16_t px;
    } over[APPS_UI_SLOTS];
    int n = 0;
    apps_port_ui_lock();
    for (int slot = 0; slot < APPS_UI_SLOTS; slot++) {
        const apps_widget_t *w = apps_ui_slot(ui, slot);
        if (w != NULL && w->alive && !w->hidden && w->rw > 0 && w->overflow > 0) {
            over[n].slot = (uint8_t)slot;
            over[n].px = w->overflow;
            n++;
        }
    }
    apps_port_ui_unlock();
    for (int i = 0; i < n; i++) {
        const apps_widget_t *w = apps_ui_slot(ui, over[i].slot);
        const char *kind = (size_t)w->kind < ARRAY_LEN(KINDS) ? KINDS[w->kind] : "widget";
        char text[SHOWN_MAX + 4], item[SHOWN_MAX + 96];
        shown(text, w->text != NULL && w->text[0] != '\0' ? w->text : kind);
        snprintf(item, sizeof item, "%s#%d '%s' extends %d px past the round edge", kind, over[i].slot, text,
                 over[i].px);
        add_warning(out, cap, item);
    }
}

/* The pending run has settled. */
static void finish_run(void) {
    req_t *r = T.pending;
    T.pending = NULL;
    if (r == NULL) {
        return;
    }
    char warnings[sizeof s_rec->st.warnings];
    memcpy(warnings, s_rec->st.warnings, sizeof warnings);
    if (wait_layout()) {
        add_overflow_warnings(warnings, sizeof warnings);
    } else {
        add_warning(warnings, sizeof warnings, MSG_ASLEEP);
    }
    if (rec_take(LOCK_MS)) {
        memcpy(s_rec->st.warnings, warnings, sizeof warnings);
        rec_give();
    }
    refresh_record();
    bool ok = T.rt != NULL && apps_rt_state(T.rt) == APPS_STATE_RUNNING;
    complete(r, ok, ok ? NULL : "the app isn't running");
}

/* A launch by id in front (the launcher's pick: muse_apps_launch's job) that its run refused before the app began, for want of memory
 * (the admission, or a block the floor refused while the app was made): told to the glue before no_app's back request, so that it tries
 * the pick once more, without the launcher's icons. */
static void pick_refused(const req_t *r, bool front, bool alarm, const char *err) {
    if (r != NULL && r->by_id && front && !alarm && for_memory(err)) {
        apps_task_launch_refused(err);
    }
}

/*
 * A run, on the app task: apps_task_run's, with r waiting for the settle, and (Task 13 on) a launch's and the alarm
 * path's, with r NULL. It owns pkg. The current app ends first; the new one's table is published after start() once no
 * reset is outstanding; then the layer goes in front or behind. alarm: the app is launched for its alarms, whose delivery round
 * (the one that follows this event) is the window in which its crash costs it its alarms (end_alarms).
 */
static void run_locked(apps_pkg_t *pkg, bool front, req_t *r, int settle_ms, bool alarm) {
    end_app(END_REPLACED);
    if (r != NULL && !wanted(r)) {
        /* Its caller gave up while the old app ended (its stop() hung, or the waits ran long): the run is dropped, as from
         * the queue, and the layer goes behind with nothing on it. */
        free_pkg(pkg);
        complete(r, false, NULL);
        request_front(false);
        return;
    }
    begin_app(pkg);
    T.run_alarm = alarm;
    T.pending = r;
    snprintf(T.what, sizeof T.what, "crashed loading %s", pkg->manifest.main);
    char err[512];
    /* C1: admitted once the app it replaces has gone (end_app freed its heap and, the reset having run, its files): free PSRAM
     * must hold the heap and APPS_RAM_RESERVE, the files being in PSRAM already (apps_pkg.h). An update of the app that runs
     * is admitted here, after its old copy, so its heap isn't counted twice. */
    if (!apps_room(apps_port_psram_free(), pkg->manifest.id, 0, pkg->manifest.memory_kb, err, sizeof err)) {
        pick_refused(r, front, alarm, err);
        no_app(err);
        return;
    }
    call_begin();
    T.rt = apps_rt_new(pkg, err, sizeof err);
    if (!call_end()) {
        return;  /* hung, or crashed at main.lua's top level (Task 8's F2): handled as in start() */
    }
    if (T.rt == NULL) {
        pick_refused(r, front, alarm, err);
        no_app(err);
        return;
    }
    put_text(T.what, sizeof T.what, "crashed in start()");
    /* An app launched in front starts shown (the guide's words): start() may sound, as show() may after it. T.shown stays false until
     * the LVGL task fronts the layer and its SHOW runs show() (handle). Nothing runs here: the runtime isn't started. */
    if (front) {
        apps_rt_show(T.rt, true);
    }
    call_begin();
    (void)apps_rt_start(T.rt);
    if (!call_end()) {
        return;
    }
    put_text(T.what, sizeof T.what, "crashed");
    if (rec_take(LOCK_MS)) {
        add_warning(s_rec->st.warnings, sizeof s_rec->st.warnings, apps_rt_warnings(T.rt));
        rec_give();
    }
    T.warned = strlen(apps_rt_warnings(T.rt));  /* later ones are merge_warnings' */
    T.publish = true;
    try_publish();
    set_running(true);  /* up: the launcher lists it first if it must, and the store never drops it */
    request_front(front);
    refresh_record();
    T.settle_until = apps_port_mono_ms() + settle_ms;  /* its events run for settle_ms from here (the loop's rounds) */
}

/* ---- The app task's loop ---- */

static bool app_runs(uint32_t gen) {
    return T.rt != NULL && !T.abandoned && gen == T.gen && apps_rt_state(T.rt) == APPS_STATE_RUNNING;
}

/* A launch of the app id: the app that runs is fronted here (front); any other goes to the I/O worker (muse_apps_launch),
 * whose job runs the store's copy through apps_task_run_by_id. True when it is done or queued; false for a launch the worker
 * refused, which is logged there, once. The launcher's pick and the alarms' share it. */
static bool launch_id(const char *id, bool front) {
    if (app_runs(T.gen) && strcmp(T.pkg->manifest.id, id) == 0) {
        if (front) {
            request_front(true);
        }
        return true;
    }
    return muse_apps_launch(id, front);
}

/* The launcher's pick, or any apps_task_launch. A refused one ends the launcher's hold. */
static void launch(const req_t *r) {
    if (!launch_id(r->id, r->front)) {
        apps_task_launch_refused(NULL);  /* the worker refused the job, and said why */
    }
}

static void on_run(req_t *r) {
    if (r->op == REQ_LAUNCH) {
        launch(r);
        release(r);
        return;
    }
    apps_pkg_t *pkg = r->pkg;
    r->pkg = NULL;  /* the app task's now */
    if (!wanted(r)) {
        free_pkg(pkg);  /* its caller gave up before it began */
        complete(r, false, NULL);
        return;
    }
    if (r->alarm_upto != 0 && !apps_alarm_wanted(pkg->manifest.id, r->alarm_upto)) {
        /* The alarms it was launched for were told, cancelled or given up on while it waited for the worker (or the worker loaded it):
         * nothing is replaced for them, and no app comes to the front. */
        free_pkg(pkg);
        complete(r, false, APPS_TASK_ALARM_GONE);
        return;
    }
    if (r->by_id && app_runs(T.gen) && strcmp(T.pkg->manifest.id, pkg->manifest.id) == 0) {
        /* A launch by id of the app that runs by now (F10): fronted (or left where it is), not started again. */
        free_pkg(pkg);
        if (r->front) {
            request_front(true);
        }
        complete(r, true, NULL);
        return;
    }
    run_locked(pkg, r->front, r, r->settle_ms, r->alarm_upto != 0);
}

static void on_compile(req_t *r) {
    char err[512] = "";
    bool ok = wanted(r) && apps_rt_compile(r->code, r->n_code, r->memory_kb, err, sizeof err);
    complete(r, ok, ok ? NULL : err);
}

/* message(event, data) to the app that runs, if it is r's: its reply, or why not. A handler that was killed or ran out
 * of memory crashed the app, which ends as on any crash; its own error leaves it running. */
static void on_message(req_t *r) {
    if (!wanted(r)) {
        complete(r, false, NULL);
        return;
    }
    char err[APPS_ERROR_MAX] = "";
    if (!app_runs(T.gen) || strcmp(T.pkg->manifest.id, r->id) != 0) {
        snprintf(err, sizeof err, "%s isn't running", r->id);
        complete(r, false, err);
        return;
    }
    call_begin();
    char *reply = apps_rt_message(T.rt, r->event, r->data, r->data_len, err, sizeof err);
    bool alive = call_end();
    if (reply != NULL && alive && r->front) {
        request_front(true);  /* after the voice turn, if one is on: the LVGL task decides */
    }
    complete_with(r, reply != NULL, reply != NULL ? NULL : err, reply);
}

static void on_alarm_launch(uint8_t outcome, uint32_t upto);

/* The app that runs goes in front (show) or behind, and hears show() or hide() when that changes. An app launched in front is shown
 * from start() on, before its first SHOW (run_locked): a HIDE that comes first puts it behind, its sounds and all, and runs hide().
 * False when the app ended in the call (call_end). */
static bool set_shown(bool show) {
    if (T.shown == show && apps_rt_is_shown(T.rt) == show) {
        return true;
    }
    T.shown = show;
    call_begin();
    apps_rt_show(T.rt, show);
    return call_end();
}

static void handle(const apps_event_t *ev) {
    switch (ev->type) {
    case APPS_EV_TOUCH:
        if (app_runs(ev->app_gen)) {
            call_kind(APPS_LV_CALL_EVENT);
            call_begin();
            apps_rt_touch(T.rt, ev->slot, ev->gen, ev->code);
            (void)call_end();
        }
        break;
    case APPS_EV_SHOW:
    case APPS_EV_HIDE:
        if (app_runs(ev->app_gen)) {
            (void)set_shown(ev->type == APPS_EV_SHOW);
        }
        break;
    case APPS_EV_CLOSE:
        /* The user left the app: it hears hide(), then, unless it asked to stay loaded behind (the background permission), it ends as
         * a stop ends it (stop() runs, its objects and memory go), so the next launch has its room. */
        if (app_runs(ev->app_gen) && set_shown(false) && !apps_rt_permits(T.rt, APPS_PERM_BACKGROUND)) {
            ESP_LOGI(TAG, "close %s: the user left it, and it hasn't the background permission", T.pkg->manifest.id);
            end_app(END_STOPPED);
        }
        break;
    case APPS_EV_RUN:
        on_run(ev->req);
        break;
    case APPS_EV_STOP: {
        req_t *r = ev->req;
        if (r->for_room) {
            if (!wanted(r)) {
                complete(r, false, NULL);  /* its launch gave up waiting and went on without the room: the app stays */
                break;
            }
            atomic_store(&s_room_stop_gen, T.gen);
        }
        end_app(END_STOPPED);
        complete(r, true, NULL);
        break;
    }
    case APPS_EV_COMPILE:
        on_compile(ev->req);
        break;
    case APPS_EV_MESSAGE:
        on_message(ev->req);
        break;
    case APPS_EV_ALARM_LAUNCH:
        on_alarm_launch(ev->code, ev->app_gen);
        break;
    default:
        break;  /* WAKE: the round's housekeeping is the work. ALARM too: deliver_alarms, every round, is the delivery. VM_DONE and
                 * ASK_DONE too: housekeeping took the results (take_vm_results, take_ask_results). */
    }
}

/* ---- Alarms ---- */

/* The alarm f is told to the app that runs (it checked): the alarm leaves its slot, the layer is asked to the front (after the
 * voice turn, if one is on), and alarm(name) is called, which is a call of the app like any other. A crash in it ends the app as
 * any crash does, and end_app tells the alarms (a ring ends with the app that was told it). */
static void tell_alarm(const apps_alarm_fired_t *f) {
    if (!apps_alarm_take(f, true)) {
        return;  /* cancelled, replaced or given up on since it was copied: nothing to tell */
    }
    apps_values_alarm_touched(f->app, f->name);  /* its record follows: dropped, unless the name is armed again */
    request_front(true);
    call_begin();
    (void)apps_rt_alarm(T.rt, f->name);
    (void)call_end();
}

/* Whether gen is later than upto (both are firings' gens, which wrap: compared as a difference). */
static bool gen_after(uint32_t gen, uint32_t upto) {
    return (int32_t)(gen - upto) > 0;
}

static void alarm_launch_clear(void) {
    T.alarm_app[0] = '\0';
    T.alarm_upto = 0;
    T.alarm_queued = false;
}

typedef enum { DROP_MISSING, DROP_FAILED, DROP_REFUSED, DROP_BACKSTOP } drop_t;

/* The firings of app that a launch was asked for (gens up to upto) are given up on: taken and not delivered, one log line each,
 * and a ring they started ends if nothing else could stop it (apps_alarm_take). A firing later than the launch's is not its own. */
static void drop_alarms(const char *app, uint32_t upto, drop_t why) {
    apps_alarm_fired_t due[APPS_ALARMS_MAX];
    int n = apps_alarm_fired(due, APPS_ALARMS_MAX);
    for (int i = 0; i < n; i++) {
        if (strcmp(due[i].app, app) != 0 || gen_after(due[i].gen, upto) || !apps_alarm_take(&due[i], false)) {
            continue;
        }
        apps_values_alarm_touched(app, due[i].name);
        switch (why) {
        case DROP_MISSING:
            ESP_LOGW(TAG, "alarm %s for missing app %s", due[i].name, app);
            break;
        case DROP_FAILED:
            ESP_LOGW(TAG, "alarm %s: %s did not start: dropped", due[i].name, app);
            break;
        case DROP_REFUSED:
            ESP_LOGW(TAG, "alarm %s: %s did not start within %d ms: dropped", due[i].name, app, APPS_TASK_ALARM_REFUSED_MS);
            break;
        case DROP_BACKSTOP:
            ESP_LOGW(TAG, "alarm %s: %s did not start within %d ms: dropped", due[i].name, app, APPS_TASK_ALARM_BACKSTOP_MS);
            break;
        }
    }
}

/* The worker's report on the launch with identity upto (APPS_EV_ALARM_LAUNCH). One for a launch that isn't the one in flight (it was
 * given up on, or its alarms went, and another began) says nothing to this task. */
static void on_alarm_launch(uint8_t outcome, uint32_t upto) {
    if (T.alarm_app[0] == '\0' || T.alarm_upto != upto) {
        return;
    }
    char app[APPS_ID_MAX + 1];
    snprintf(app, sizeof app, "%s", T.alarm_app);
    alarm_launch_clear();
    if (outcome == APPS_ALARM_LAUNCH_MISSING) {
        drop_alarms(app, upto, DROP_MISSING);
    } else if (outcome == APPS_ALARM_LAUNCH_FAILED) {
        drop_alarms(app, upto, DROP_FAILED);
    }  /* started: the app runs, and the next delivery tells it (it may have, already) */
}

/* A launch for the alarms of due[first]'s app begins: its identity is the latest firing of that app in the copy. */
static void begin_launch(const apps_alarm_fired_t *due, int n, int first, int64_t now) {
    put_text(T.alarm_app, sizeof T.alarm_app, due[first].app);
    T.alarm_upto = due[first].gen;
    for (int j = first + 1; j < n; j++) {
        if (strcmp(due[j].app, T.alarm_app) == 0 && gen_after(due[j].gen, T.alarm_upto)) {
            T.alarm_upto = due[j].gen;
        }
    }
    T.alarm_since = now;
    T.alarm_retry = 0;
    T.alarm_queued = false;
}

/* One look at the firings, earliest first. Those of the app that runs are told. For the others a launch is asked for, one app at a
 * time (the first firing whose app doesn't run begins it; the other apps wait their turn, all of them in their slots): the I/O worker
 * loads the app and runs it in front (muse_apps_launch_alarm), and its report ends the wait. A launch the worker refused is asked
 * for again ALARM_RETRY_MS after, and given up on after APPS_TASK_ALARM_REFUSED_MS; one it took is waited for until the backstop.
 * True when the table should be looked at again: telling a firing ended the app (what that cancelled is not asked for), or a launch
 * was given up (the next firing begins its own). */
static bool deliver_pass(void) {
    apps_alarm_fired_t due[APPS_ALARMS_MAX];
    int n = apps_alarm_fired(due, APPS_ALARMS_MAX);
    int64_t now = apps_port_mono_ms();
    bool waiting = false;  /* a firing of the app being launched for is still in its slot */
    for (int i = 0; i < n; i++) {
        if (app_runs(T.gen) && strcmp(T.pkg->manifest.id, due[i].app) == 0) {
            uint32_t gen = T.gen;
            tell_alarm(&due[i]);
            if (!app_runs(gen)) {
                return true;
            }
            continue;
        }
        if (T.alarm_app[0] != '\0' && strcmp(T.alarm_app, due[i].app) != 0) {
            continue;  /* another app's launch goes first */
        }
        if (T.alarm_app[0] == '\0') {
            begin_launch(due, n, i, now);
        }
        waiting = true;
        if (T.alarm_queued) {
            if (now - T.alarm_queued_at > APPS_TASK_ALARM_BACKSTOP_MS) {
                drop_alarms(T.alarm_app, T.alarm_upto, DROP_BACKSTOP);
                alarm_launch_clear();
                return true;
            }
        } else if (now - T.alarm_since > APPS_TASK_ALARM_REFUSED_MS) {
            drop_alarms(T.alarm_app, T.alarm_upto, DROP_REFUSED);
            alarm_launch_clear();
            return true;
        } else if (now >= T.alarm_retry) {  /* the first time at once, and again no sooner than ALARM_RETRY_MS after a refusal */
            T.alarm_queued = muse_apps_launch_alarm(T.alarm_app, T.alarm_upto);
            T.alarm_queued_at = now;
            T.alarm_retry = now + ALARM_RETRY_MS;
        }
    }
    if (!waiting) {
        alarm_launch_clear();
    }
    return false;
}

/*
 * Every round: the fired alarms (apps_alarm_fired, which copies and changes nothing, after a lock-free look at the pending word)
 * are looked at as deliver_pass says, at most ALARM_PASSES times. The flag that the esp_timer task's post sets is cleared first,
 * before the table is read, so a firing that comes after the look posts again, and one that came before it is seen by the look.
 */
static void deliver_alarms(void) {
    atomic_store(&s_alarm_posted, false);
    for (int pass = 0; pass < ALARM_PASSES; pass++) {
        if (!apps_alarm_pending()) {
            alarm_launch_clear();
            return;
        }
        if (!deliver_pass()) {
            return;
        }
    }
}

/* The esp_timer task's (apps_alarm_set_fired_cb): an alarm fired. It posts, with no wait and no payload, to bring the loop round
 * at once, and only one is on its way at a time (a flood of firings is one post: the loop's next look finds them all). It leaves the
 * queue's last REQ_ROOM slots to requests, as a touch does; a post that doesn't go in loses nothing, as the alarm stays in its slot
 * for the round that comes within a second, and the next firing may post again. */
static void on_alarm_fired(const char *app, const char *name) {
    (void)app;
    (void)name;
    if (atomic_exchange(&s_alarm_posted, true)) {
        return;
    }
    apps_event_t ev = {.type = APPS_EV_ALARM};
    if (!(uxQueueSpacesAvailable(s_queue) > REQ_ROOM && xQueueSend(s_queue, &ev, 0) == pdTRUE)) {
        atomic_store(&s_alarm_posted, false);
    }
}

/* The network worker has results (apps_net.h): APPS_EV_VM_DONE, posted as an alarm's is: once while the loop hasn't taken them, never
 * into the last REQ_ROOM slots, and never waiting. A post that doesn't go in loses nothing: the results wait on the worker's list for
 * the round that comes within a second. */
static void vm_done(void) {
    if (atomic_exchange(&s_vm_posted, true)) {
        return;
    }
    apps_event_t ev = {.type = APPS_EV_VM_DONE};
    if (!(uxQueueSpacesAvailable(s_queue) > REQ_ROOM && xQueueSend(s_queue, &ev, 0) == pdTRUE)) {
        atomic_store(&s_vm_posted, false);
    }
}

/* The network worker asks before it runs a request: whether its app is still the one that runs. */
static bool vm_alive(uint32_t app_gen) {
    return app_gen != 0 && atomic_load(&s_vm_gen) == app_gen;
}

/* A muse.ask turn has ended (apps_ask.h, on the chat task, or at once on this one when it couldn't go): APPS_EV_ASK_DONE, posted as
 * VM_DONE is: once while the loop hasn't taken the results, never into the last REQ_ROOM slots, and never waiting. A post that doesn't
 * go in loses nothing: the result waits on the module's list for the round that comes within a second. */
static void ask_done(void) {
    if (atomic_exchange(&s_ask_posted, true)) {
        return;
    }
    apps_event_t ev = {.type = APPS_EV_ASK_DONE};
    if (!(uxQueueSpacesAvailable(s_queue) > REQ_ROOM && xQueueSend(s_queue, &ev, 0) == pdTRUE)) {
        atomic_store(&s_ask_posted, false);
    }
}

/* An ask's one line (its outcome, never its text or its reply's), on this task, under the apps' tag. */
static void ask_log(const char *line) {
    ESP_LOGI(TAG, "%s", line);
}

bool apps_task_vm_submit(struct apps_vm_job *job) {
    job->app_gen = T.gen;
    if (apps_net_submit(job)) {
        return true;
    }
    snprintf(job->err, sizeof job->err, "%s", APPS_VM_MSG_NO_MEMORY);
    return false;
}

/* A notice of the store about app (APPS_VALUES_FULL, APPS_VALUES_SLOWER), once per streak: in the gadget's log, and in the app's
 * log too if it runs. */
static void say_for_app(const char *app, const char *what) {
    ESP_LOGW(TAG, "%s: %s", app, what);
    if (T.rt != NULL && !T.abandoned && strcmp(s_rec->st.id, app) == 0) {
        apps_rt_note(T.rt, what);
    }
}

/* Every round of the loop, whatever woke it. */
/* I2: whether the boot's mount may go: once the Link has said it registered or won't come up (muse_apps_link_registered,
 * muse_apps_link_offline), or APPS_BOOT_DEADLINE_MS after boot, whichever comes first. One line says when, and why. */
static bool boot_open(int64_t now) {
    if (T.boot_open) {
        return true;
    }
    int word = atomic_load(&s_boot_word);
    if (word == BOOT_WAITING && now < APPS_BOOT_DEADLINE_MS) {
        return false;
    }
    T.boot_open = true;
    ESP_LOGI(TAG, "boot: the apps start at %lld ms: %s", (long long)now,
             word == BOOT_REGISTERED ? "the Link has registered" : word == BOOT_OFFLINE ? "the Link won't come up" : "the deadline");
    return true;
}

/* The network worker's results (apps_net.h): each goes to the app it was for, if that app still runs; one whose app has ended is freed
 * and never runs (Review Focus 1). Every round, whatever woke it, so a post that found the queue full loses nothing. */
static void take_vm_results(void) {
    atomic_store(&s_vm_posted, false);  /* before the take: a result after it posts again */
    int64_t now = apps_port_mono_ms();
    for (apps_vm_job_t *job = apps_net_take(); job != NULL;) {
        apps_vm_job_t *next = job->next;
        if (app_runs(job->app_gen)) {
            apps_vmio_take(T.rt, job, now);
        } else {
            apps_vm_job_free(job);  /* its app has ended */
        }
        job = next;
    }
}

/* The muse module's results (apps_ask.h): each goes to the app that runs, which keeps it only while its ask waits for it; any other (an
 * app that has ended, an ask that timed out) is freed and never runs (Review Focus 1). Every round, so a lost post loses nothing. */
static void take_ask_results(void) {
    atomic_store(&s_ask_posted, false);  /* before the take: a result after it posts again */
    for (apps_ask_result_t *r = apps_ask_results(); r != NULL;) {
        apps_ask_result_t *next = r->next;
        apps_ask_take(app_runs(T.gen) ? T.rt : NULL, r);
        r = next;
    }
}

static void housekeeping(void) {
    if (atomic_load(&s_rec->hung)) {
        abandon();  /* marked when its call had already come back */
    }
    roll_window();
    free_parked();
    take_vm_results();
    take_ask_results();
    try_publish();
    if (T.pending != NULL && apps_port_mono_ms() >= T.settle_until) {
        finish_run();
    }
    if (T.rt != NULL && T.dirty && apps_port_mono_ms() >= T.refresh_at) {
        refresh_record();
    }
    if (T.keep_awake && T.rt != NULL && !T.abandoned && apps_port_mono_ms() >= T.poke_at && apps_lv_front()) {
        muse_state_poke();  /* sys.keep_awake(true): the screen isn't let go dark for idling while the app is in front */
        T.poke_at = apps_port_mono_ms() + KEEP_AWAKE_POKE_MS;
    }
    char ids[APPS_ALARMS_MAX][APPS_ID_MAX + 1];
    int cancelled = apps_alarm_take_cancelled(ids, APPS_ALARMS_MAX);
    for (int i = 0; i < cancelled; i++) {
        apps_values_alarm_touched(ids[i], NULL);  /* the budget's, a crash's or a remove's cancel of all its alarms: their records go */
    }
    int64_t now = apps_port_mono_ms();
    apps_values_tick(now);  /* the saves that wait, with or without an app, the alarms' records and their re-arm (apps_values.h) */
    if (boot_open(now)) {
        apps_store_tick(now);  /* the mount, until the worker has taken it; the launcher's order, once the write budget has room */
    }
    muse_apps_console_tick(now);  /* a stage the console was sent and that waits for no commit any more goes */
    char id[APPS_ID_MAX + 1];
    while (apps_values_take_failure(id, sizeof id)) {
        say_for_app(id, APPS_VALUES_FULL);
    }
    while (apps_values_take_slowdown(id, sizeof id)) {
        say_for_app(id, APPS_VALUES_SLOWER);
    }
    drain_logs();
}

/* How long the loop waits for an event: until the pending run settles or the app's earliest timer is due, and never more
 * than RECEIVE_MS (C22), which is also how long it waits while the screen is dark and no timer can run. A timer that is due
 * already still waits a millisecond, which wait_ticks makes a tick: a task that came straight back would never let the idle task
 * run. 0 only for a run whose settle is over. */
static int receive_ms(void) {
    int64_t now = apps_port_mono_ms();
    int64_t wait = RECEIVE_MS;
    if (T.pending != NULL) {
        int64_t left = T.settle_until - now;
        wait = left <= 0 ? 0 : left < RECEIVE_MS ? left : RECEIVE_MS;
    }
    if (T.rt != NULL && !T.abandoned) {
        int64_t due = apps_rt_next_deadline(T.rt);
        int64_t vm_due = apps_vmio_next_deadline(T.rt);  /* a callback that waits, a poll, a command's time */
        due = vm_due < due ? vm_due : due;
        int64_t ask_due = apps_ask_next_deadline(T.rt);  /* an ask's callback that waits, or its time (P19) */
        due = ask_due < due ? ask_due : due;
        if (due != INT64_MAX) {
            int64_t until = due - now < 1 ? 1 : due - now;
            wait = until < wait ? until : wait;
        }
    }
    return (int)wait;
}

/* ms in ticks, rounded up, and at least one for a wait above 0. pdMS_TO_TICKS rounds down, so where a tick is longer than a
 * millisecond (ESP-IDF's default is 100 Hz: 10 ms; the board's is 1000) a wait of 1 to 9 ms would be no wait at all, and the loop
 * would go straight round for those milliseconds, a task at priority 2 that never lets the idle task run. 0 is a settle that
 * is over. */
static TickType_t wait_ticks(int ms) {
    return ms <= 0 ? 0 : (TickType_t)(((uint64_t)ms * configTICK_RATE_HZ + 999u) / 1000u);
}

/* The timer that is due runs, as a call of the app like any other: bracketed for the supervisor and the status, and an
 * error in it ends the app as an error in a handler does (the card, the record). One a round, so that a touch or a stop
 * waits behind one callback and not behind all of them; the next one that is due comes a tick later (receive_ms). Every round
 * asks, which also closes the duty cycle's second (apps_rt_has_work), so its warning and its kill come on time. */
static void run_timers(void) {
    if (T.rt == NULL || T.abandoned) {
        return;
    }
    int64_t now = apps_port_mono_ms();
    apps_rt_store_tick(T.rt, now);  /* a save of the store that is due: no call of the app, so no bracket (the port only queues it) */
    apps_rt_image_collect(T.rt);    /* freed images the screen has let go of give their bytes back: no call of the app either */
    if (apps_rt_has_work(T.rt, now)) {
        call_kind(APPS_LV_CALL_TIMER);
        call_begin();
        (void)apps_rt_run_one_timer(T.rt, now);
        (void)call_end();
    } else {
        merge_warnings();  /* a pass that made no call can still have warned */
    }
}

/* The vm module's round (P12): its deadlines and its next request, with "in front and lit" (the app shown, the screen not dark: the
 * watches and the heartbeat pause otherwise), then one callback that waits, a call of the app like any other. */
static void run_vm(void) {
    if (T.rt == NULL || T.abandoned || apps_rt_state(T.rt) != APPS_STATE_RUNNING) {
        return;
    }
    apps_vmio_tick(T.rt, apps_port_mono_ms(), T.shown && !apps_port_dark());
    if (apps_vmio_has_work(T.rt)) {
        call_begin();
        (void)apps_vmio_run_one(T.rt);
        (void)call_end();
    }
}

/* The muse module's round (P19): an ask whose time has run out is let go of, then one callback that waits, a call of the app like any
 * other, behind or in front, lit or dark. */
static void run_ask(void) {
    if (T.rt == NULL || T.abandoned || apps_rt_state(T.rt) != APPS_STATE_RUNNING) {
        return;
    }
    apps_ask_tick(T.rt, apps_port_mono_ms());
    if (apps_ask_has_work(T.rt)) {
        call_begin();
        (void)apps_ask_run_one(T.rt);
        (void)call_end();
    }
}

static void apps_task(void *arg) {
    (void)arg;
    apps_io_register_op_task();  /* the store's loads and saves are ops of the I/O worker, and only this task submits them (apps_io.h) */
    int64_t now = apps_port_mono_ms();
    if (boot_open(now)) {
        apps_store_tick(now);  /* the boot's mount job (asked again by housekeeping while the worker refuses it) */
    }
    ESP_LOGI(TAG, "up: stack %u in PSRAM", (unsigned)APPS_TASK_STACK);
    for (;;) {
        apps_event_t ev;
        bool got = xQueueReceive(s_queue, &ev, wait_ticks(receive_ms())) == pdTRUE;
        housekeeping();
        if (got) {
            handle(&ev);
        }
        deliver_alarms();
        T.run_alarm = false;  /* the delivery round that followed a run for alarms is over: a crash from here on is only a crash */
        run_timers();
        run_vm();
        run_ask();
    }
}

/* ---- The LVGL task ---- */

static void post_from_lvgl(uint8_t type, uint32_t app_gen) {
    apps_event_t ev = {.type = type, .app_gen = app_gen};
    if (xQueueSend(s_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "the app task's queue is full: %s is lost",
                 type == APPS_EV_SHOW ? "show()" : type == APPS_EV_CLOSE ? "the close (the app stays loaded behind)" : "hide()");
    }
}

/* The layer is in front or a card is shown: muse_apps_covering's flag, set at each change this file makes and at every
 * frame (a card's own tap closes it between frames). */
static bool update_covering(void) {
    bool covering = apps_lv_front() || apps_lv_cards_shown();
    atomic_store(&s_covering, covering);
    return covering;
}

/* A touch on a widget, from apps_lv's callback: posted with no wait, and counted when there is no room. It leaves the
 * last REQ_ROOM slots to requests, so a stop gets in however fast the taps come. */
static void on_widget_event(uint16_t slot, uint16_t gen, uint8_t event) {
    if (!atomic_load(&s_up)) {
        return;
    }
    /* A reset is outstanding: the objects on screen are an app's that has ended (a new app's come only after the reset), and
     * one of them can carry the slot and gen of a widget of the app that runs now, whose app_gen this would stamp (M2). The
     * reset is this task's own, so nothing touched before it runs is the new app's. */
    if (atomic_load(&s_rec->reset_req) != atomic_load(&s_rec->reset_done)) {
        return;
    }
    event = apps_touch_tag(slot, event);  /* Muse's own touch (app.control tap or drag) is tagged as such */
    apps_event_t ev = {
        .type = APPS_EV_TOUCH, .code = event, .slot = slot, .gen = gen, .app_gen = atomic_load(&s_rec->app_gen),
    };
    if (uxQueueSpacesAvailable(s_queue) <= REQ_ROOM || xQueueSend(s_queue, &ev, 0) != pdTRUE) {
        atomic_store(&s_rec->dropped, atomic_load(&s_rec->dropped) + 1);
    }
}

/* The user leaves the app: a right swipe from the left edge on the layer (apps_lv.h's Swipes), inside LVGL's gesture event, or the
 * knob's step right (muse_apps_ui_send_back). The layer goes behind at once, and the app task ends the app unless it has the
 * background permission (APPS_EV_CLOSE): nothing is torn down here, and nothing waits for the app task, which may be waiting for this
 * task (Task 11's ruling). */
static void on_close(void) {
    if (!atomic_load(&s_up)) {
        return;
    }
    apps_touch_closed();  /* a touch of Muse's that plays was the swipe: it is cut at its next read */
    apps_lv_set_front(false);
    post_from_lvgl(APPS_EV_CLOSE, atomic_load(&s_rec->app_gen));
    update_covering();
}

/* The launcher's pick, inside the row's tap: apps_lv holds the launcher until this launch's first frame, or its refusal. */
static void on_pick(const char *id) {
    L.retried = L.refusal_card = false;
    L.hold_refusals = atomic_load(&s_launch_refusals);
    L.hold_memory_refusals = atomic_load(&s_launch_memory_refusals);  /* after: what the total counts, this counts already */
    put_text(L.hold_id, sizeof L.hold_id, id);
    apps_task_launch(id, true);
}

/* The launcher's hold ends, and the launcher closes: the launch failed, or something else is to show (a crash card). */
static void end_hold(void) {
    if (apps_lv_launcher_holding()) {
        apps_lv_hide_cards();
    }
}

/* The name the launcher shows for id (its row's), else the id. */
static void row_name(const char *id, char *name, size_t cap) {
    for (int i = 0; i < APPS_TASK_LIST_MAX; i++) {
        if (s_rec->rows[i].id[0] != '\0' && strcmp(s_rec->rows[i].id, id) == 0) {
            put_text(name, cap, s_rec->rows[i].name[0] != '\0' ? s_rec->rows[i].name : id);
            return;
        }
    }
    put_text(name, cap, id);
}

/* A refusal since the launcher's pick ends its hold: at every frame, and before a back request does (which a refusal of the run comes
 * before). One for want of memory closes the launcher, which frees its icons, and asks for the launch once more (I1: what the launcher
 * holds never refuses a pick); the clock shows meanwhile. That launch holds nothing: a second refusal is said as the first was, and no
 * third try follows. A refusal that ends the pick for good (any other, or that second one) is said on a card, in its own words, so a
 * tap that launches nothing never looks like nothing happened. */
static void follow_refusals(void) {
    uint32_t refusals = atomic_load(&s_launch_refusals);
    if (refusals == L.hold_refusals) {
        return;
    }
    uint32_t memory = atomic_load(&s_launch_memory_refusals);  /* after the total: it counts each of those already */
    bool held = apps_lv_launcher_holding();
    bool again = held && memory != L.hold_memory_refusals;
    bool retry = L.retried && apps_port_mono_ms() - L.retried_ms < REFUSAL_CARD_MS;
    L.hold_refusals = refusals;
    L.hold_memory_refusals = memory;
    L.retried = false;
    /* The refusal's words, taken whatever follows, so that words a later refusal couldn't write (the lock busy) are never these. */
    char why[FIRST_LINE_MAX] = "";
    if (names_take(NAMES_LOCK_MS)) {
        put_text(why, sizeof why, s_rec->names.refused);
        s_rec->names.refused[0] = '\0';
        names_give();
    }
    end_hold();
    if (again) {
        ESP_LOGI(TAG, "launcher: %s was short of memory beside the launcher's icons: launching it again without them", L.hold_id);
        L.retried = true;
        L.retried_ms = apps_port_mono_ms();
        apps_task_launch(L.hold_id, true);
    } else if (held || retry) {
        L.refusal_card = true;
        row_name(L.hold_id, L.refusal_name, sizeof L.refusal_name);
        put_text(L.refusal_why, sizeof L.refusal_why, why);
    }
}

/* Fronts L's app: show() goes to that app alone. */
static void front_now(void) {
    /* Opening an app closes the launcher (C12), and a card would cover it. A launcher that holds for the launch stays over the layer
     * until the app's first frame is on it (muse_apps_ui_tick), so the clock doesn't show between them. */
    if (!apps_lv_launcher_holding()) {
        apps_lv_hide_cards();
    }
    L.retried = L.refusal_card = false;  /* the pick (or another app) came up: nothing to say about a refusal */
    if (!apps_lv_front()) {
        apps_lv_set_front(true);
    }
    post_from_lvgl(APPS_EV_SHOW, L.gen);
}

bool muse_apps_ui_has_page(void) {
    return atomic_load(&s_up) && atomic_load(&s_rec->published) && !atomic_load(&s_rec->hung) &&
           atomic_load(&s_rec->app_gen) == L.gen;  /* read after published: that table is L's app's */
}

bool muse_apps_ui_bring_front(void) {
    if (L.in_turn || apps_lv_front() || apps_lv_cards_shown() || !muse_apps_ui_has_page()) {
        return false;
    }
    L.want_front = false;
    front_now();
    update_covering();
    return true;
}

bool muse_apps_ui_send_back(void) {
    if (!atomic_load(&s_up) || !apps_lv_front() || apps_lv_cards_shown()) {
        return false;
    }
    on_close();
    return true;
}

/* The screen was dark and is lit: the timers that came due while it slept are overdue, and the app task's loop, which waits a
 * second for an event while the screen is dark (no timer can run, so no deadline shortens its wait), is told at once, with a
 * no-op event. Without it the loop notices the wake at its next round, up to that second, and an app in front shows its
 * frame from before the sleep (a clock, its old minute) all that time. Posted with no wait, as everything the LVGL task
 * posts: with the queue full the app task is awake anyway. Seen at a frame, whichever way the screen is: update_sleep clears
 * the flag later in the frame than the supervisor runs, so it is the next frame's that sees the edge.
 * While the screen is dark the launcher isn't left open (the final review's I1): its icons are PSRAM that an alarm's launch, which no one
 * is there to try again, or one Muse asks for, would be admitted against. So at every dark frame, the edge's first, a launcher that shows
 * closes, which frees them, and the screen wakes to the watch, as update_sleep has it. Not one that holds for a pick: its hold ends it (the
 * app's first frame, a refusal, the bound), and its retry for memory needs it holding. */
static void note_wake(void) {
    bool dark = apps_port_dark();
    if (L.dark && !dark) {
        apps_event_t ev = {.type = APPS_EV_WAKE};
        (void)xQueueSend(s_queue, &ev, 0);
    }
    L.dark = dark;
    if (dark && apps_lv_launcher_shown() && !apps_lv_launcher_holding()) {
        apps_lv_close_launcher();
    }
}

/* The supervisor: a call that has run for more than APPS_TASK_HUNG_MS is hung, less the time a snapshot's drawing took from the
 * core meanwhile (apps_rt_steal_ms), as for the worst call and the duty cycle. */
static void watch_for_hang(void) {
    if (atomic_load(&s_rec->hung) || !atomic_load(&s_rec->in_call)) {
        return;
    }
    /* Read after in_call, the stolen total before the start: this call's, or a later one's start, which can only make it shorter. */
    uint32_t stolen_at = atomic_load(&s_rec->call_stolen);
    uint32_t started = atomic_load(&s_rec->call_started);
    uint32_t ran = (uint32_t)(now32() - started), drawn = apps_rt_stolen_ms() - stolen_at;
    if (ran <= drawn || ran - drawn <= APPS_TASK_HUNG_MS) {  /* a drawing that straddled the start is all forgiven */
        return;
    }
    atomic_store(&s_rec->hung, 1);
    apps_lv_set_front(false);
    L.want_front = L.front_before_turn = false;
    vTaskPrioritySet(s_task, APPS_TASK_HUNG_PRIORITY);
    put_text(L.hung_name, sizeof L.hung_name, "The app");
    L.hung_gen = atomic_load(&s_rec->app_gen);  /* the app task, stuck in the call, can't move on from it */
    if (names_take(NAMES_LOCK_MS)) {
        if (s_rec->names.name[0] != '\0') {
            put_text(L.hung_name, sizeof L.hung_name, s_rec->names.name);
        }
        names_give();
    }
    ESP_LOGW(TAG, "%s stopped responding", L.hung_name);
    L.hung_card = true;
}

static void run_reset(void) {
    uint32_t asked = atomic_load(&s_rec->reset_req);
    if (asked == atomic_load(&s_rec->reset_done)) {
        return;
    }
    apps_lv_reset();
    atomic_store(&s_rec->reset_done, asked);
    if (atomic_load(&s_rec->waiting)) {
        apps_event_t ev = {.type = APPS_EV_WAKE};
        (void)xQueueSend(s_queue, &ev, 0);  /* with the queue full the app task is awake anyway */
    }
}

/* The app task's last request, when it is new: a back is carried out at once, a front is noted for carry_out_front. What
 * L knew of an app goes when another has begun, and a request of an app that has ended since is dropped. */
static void follow_front(void) {
    uint32_t asked = atomic_load(&s_rec->front_req);
    uint32_t gen = atomic_load(&s_rec->app_gen);  /* read after: the asking app's, or a later one's */
    if (gen != L.gen) {
        L.gen = gen;
        L.want_front = L.front_before_turn = false;
    }
    if (asked == L.front_seen) {
        return;
    }
    L.front_seen = asked;
    if (((asked >> 1) & FRONT_GEN_MASK) != (gen & FRONT_GEN_MASK)) {
        return;
    }
    if ((asked & 1u) == 0) {
        if (apps_lv_front()) {
            apps_lv_set_front(false);
        }
        L.want_front = L.front_before_turn = false;
        follow_refusals();  /* a refusal for memory said before this back: the pick is tried again */
        if (gen != atomic_load(&s_room_stop_gen)) {
            end_hold();  /* no app to show (main.lua gave none, or the app ended): the launcher holds for nothing */
        }  /* else the app was stopped for a launch's room: the launch ends the hold (its first frame, its refusal, the bound) */
    } else if (!atomic_load(&s_rec->hung)) {
        L.want_front = true;  /* a hung app stays behind */
    }
}

/* Out of a voice turn, after follow_front has seen the frame's requests: a turn's end fronts the app again if it was in
 * front when the turn began, and a front the app asked for is carried out once its table is published. */
static void carry_out_front(void) {
    if (L.turn_ended) {
        L.turn_ended = false;
        L.want_front = L.want_front || L.front_before_turn;
        L.front_before_turn = false;
    }
    if (L.want_front && atomic_load(&s_rec->published) && !atomic_load(&s_rec->hung) &&
        atomic_load(&s_rec->app_gen) == L.gen) {  /* read after published: that table is L's app's */
        L.want_front = false;
        front_now();
    }
}

/*
 * The launcher's apps, into s_rec->rows (the names lock held): every app of the store's list, most recent first, with the app
 * that runs first when the list doesn't have it (the store never drops it, but a run that didn't come from the store, as on the
 * host, isn't in it; it has no icon then), so the launcher can always bring it back. A full list then leaves its oldest out.
 */
static int launcher_rows(void) {
    const int n = s_rec->names.list_n;
    const apps_listed_t *list = s_rec->names.list;
    bool listed = !s_rec->names.running;
    for (int i = 0; i < n && !listed; i++) {
        listed = strcmp(list[i].id, s_rec->names.id) == 0;
    }
    int rows = 0;
    if (!listed) {
        put_text(s_rec->rows[0].id, sizeof s_rec->rows[0].id, s_rec->names.id);
        put_text(s_rec->rows[0].name, sizeof s_rec->rows[0].name, s_rec->names.name);
        s_rec->rows[0].icon[0] = '\0';
        rows = 1;
    }
    for (int i = 0; i < n && rows < APPS_TASK_LIST_MAX; i++) {
        s_rec->rows[rows++] = list[i];
    }
    return rows;
}

/* The cards the app task and other tasks asked for: never during a voice turn. */
static void show_cards(void) {
    if (L.refusal_card) {
        L.refusal_card = false;
        apps_lv_show_refusal(L.refusal_name, L.refusal_why);
    }
    if (L.hung_card) {
        L.hung_card = false;
        if (L.hung_gen == L.gen) {  /* an app that began since drops it, as it does a crash card */
            end_hold();
            L.retried = false;  /* the pick began and hung: this card says so */
            apps_lv_show_crash(L.hung_name, NULL);
        }
    }
    bool card = false;
    int rows = 0;
    char name[25] = "", line[FIRST_LINE_MAX] = "";
    if (!names_take(NAMES_LOCK_MS)) {
        return;  /* next frame, which finds what this one would have (the list's change too: it is taken below) */
    }
    /* The store's list changed while the launcher shows (the mount's end, an install): it is shown again, with the new rows. Not
     * while it holds for a launch, which changes the list itself (the app is the most recent): it closes soon, as it is. */
    bool changed = atomic_exchange(&s_list_changed, false);
    bool launcher = atomic_load(&s_launcher_wanted) || (changed && apps_lv_launcher_shown() && !apps_lv_launcher_holding());
    if (s_rec->names.card && reset_ran(s_rec->names.card_after)) {
        card = true;
        s_rec->names.card = false;
        put_text(name, sizeof name, s_rec->names.card_name);
        put_text(line, sizeof line, s_rec->names.card_line);
    }
    if (launcher) {
        rows = apps_store_mode() == APPS_STORAGE_NONE ? APPS_LV_LOADING : launcher_rows();
        put_text(L.running, sizeof L.running, s_rec->names.running ? s_rec->names.id : "");  /* its dot */
    }
    names_give();
    if (card) {
        end_hold();  /* the card replaces it, in this frame */
        L.retried = false;  /* the pick began and failed: the crash card says so */
        apps_lv_show_crash(name, line);
    }
    if (launcher) {
        atomic_store(&s_launcher_wanted, false);
        for (int i = 0; i < rows; i++) {  /* in L, not on the LVGL task's stack: 32 of them */
            L.launcher[i] = (apps_lv_app_t){s_rec->rows[i].id, s_rec->rows[i].name, s_rec->rows[i].icon};
        }
        apps_lv_show_launcher(L.launcher, rows, L.running[0] != '\0' ? L.running : NULL, on_pick);  /* it copies them */
    }
}

static void poll_step(void);

void muse_apps_ui_build(lv_obj_t *screen) {
    apps_lv_build(screen);
    apps_lv_set_event_cb(on_widget_event);
    apps_lv_set_close_cb(on_close);
    apps_lv_set_poll_cb(poll_step);  /* the call-end poll runs the apply step (perf plan Task 4, ruling P12) */
}

void muse_apps_ui_pairing(void (*pairing)(bool on)) {
    apps_lv_set_pairing_cb(pairing);
}

void muse_apps_ui_supervise(void) {
    if (!atomic_load(&s_up)) {
        return;
    }
    if (apps_port_dark()) {
        apps_lv_poll(false);  /* the tick, which turns it on, doesn't run while the screen is dark */
    }
    watch_for_hang();
    run_reset();
    follow_refusals();
    follow_front();
    if (!L.in_turn) {
        carry_out_front();
        show_cards();
    }
    apps_lv_launcher_poll();  /* the launcher's icons that came: nothing unless it shows */
    note_wake();
    update_covering();
    apps_snapshot_take_pending();  /* app.control snapshot's request, on the first lit frame (it looks at the dark itself) */
    apps_touch_supervise();        /* app.control tap and drag's: handed on at the first lit frame, answered once settled */
}

/*
 * The apply step (perf plan Task 4, PF1 a, ruling P12), on the LVGL task: the app's changes are applied when its call ends. The poll
 * (apps_lv_set_poll_cb, every APPS_APPLY_POLL_MS while the app's table is published on the layer in front of a lit screen) runs it
 * with frame false, and asks for a pass only when a call has ended since the last one (s_rec->committed moved); frame_tick's tick runs
 * it with frame true, the backstop for what changes outside a call (the table published, a runtime image, a reset), with a pass at
 * every frame out of a call. No pass while the app is hung, nor while a call runs (its widgets may be half changed): a call that ended
 * before it is held back, a skip counted once (apps_lv_apply's in_callback), and if calls keep running back to back the frame that
 * finds it held for the HELD_FRAMES_MAX + 1st time applies it anyway, mid-call. committed is read before in_call, and call_finish
 * clears in_call before it counts, so a call seen ended is seen out of its call. Only scheduling keeps a call from starting between
 * that in_call read and the pass: the app task runs on LVGL's core (APPS_TASK_CORE is MUSE_UI_CORE on the 1.75C) at a lower priority
 * (APPS_TASK_PRIORITY under MUSE_UI_PRIORITY), so it can't run until this step returns. An app task pinned to the other core could
 * start a call mid-pass, and the pass would read a half-changed table.
 */
#define HELD_FRAMES_MAX 3

static void apply_step(bool frame) {
    if (!atomic_load(&s_up) || atomic_load(&s_rec->hung) || (!frame && apps_port_dark())) {
        return;
    }
    uint32_t committed = atomic_load(&s_rec->committed);
    bool waiting = committed != L.applied;  /* a call has ended since the last pass */
    bool forced = false;                    /* the pass below is a held change's, mid-call */
    if (!frame && !waiting) {
        return;
    }
    if (atomic_load(&s_rec->published) && atomic_load(&s_rec->in_call)) {
        if (!waiting) {
            return;  /* nothing held: the call's own end brings the pass */
        }
        if (committed != L.held) {
            L.held = committed;
            (void)apps_lv_apply(true);  /* a skip: the ended call's changes wait for this one */
        }
        if (!frame || ++L.held_frames <= HELD_FRAMES_MAX) {
            return;
        }
        forced = true;
    }
    if (apps_lv_apply(false)) {
#if CONFIG_MUSE_BENCH
        if (forced) {
            apps_lv_bench_forced();
        }
#else
        (void)forced;
#endif
        L.applied = committed;
        L.held_frames = 0;
        /* The app's first frame: a pass ran on its table with the layer in front (a skipped one isn't: the layer may be bare). The
         * launcher that held over it closes now, before LVGL draws this frame. */
        if (apps_lv_front()) {
            end_hold();
        }
    }
}

static void poll_step(void) {
#if CONFIG_MUSE_BENCH
    if (atomic_load(&s_poll_held)) {
        return;  /* the bench's '>apply poll off': the tick turns it off at the next frame */
    }
#endif
    apply_step(false);
}

#if CONFIG_MUSE_BENCH
void muse_apps_bench_poll(bool on) {
    atomic_store(&s_poll_held, !on);
}
#endif

bool muse_apps_ui_tick(void) {
    if (!atomic_load(&s_up)) {
        return false;
    }
    apply_step(true);
    /* The poll runs while it can find something: the app's table published on the layer in front, the app not hung (the screen is lit:
     * frame_tick doesn't tick while it's dark, and the supervisor turns the poll off then). */
    bool poll = atomic_load(&s_rec->published) && apps_lv_front() && !atomic_load(&s_rec->hung);
#if CONFIG_MUSE_BENCH
    poll = poll && !atomic_load(&s_poll_held);  /* the bench's '>apply poll off' */
#endif
    apps_lv_poll(poll);
#if CONFIG_MUSE_BENCH
    apps_lv_bench_tick(s_calls_ended);  /* the apply summary, once a second while an app is in front */
#endif
    return update_covering();
}

void muse_apps_ui_turn(bool in_turn) {
    if (!atomic_load(&s_up) || in_turn == L.in_turn) {
        return;
    }
    L.in_turn = in_turn;
    if (in_turn) {
        L.turn_ended = false;
        bool front = apps_lv_front();
        /* The app was in front only if its table was up: after a new run the layer stays in front, with nothing of the
         * new app on it, until the app's own request decides. */
        L.front_before_turn = front && atomic_load(&s_rec->published);
        apps_lv_hide_cards();
        if (front) {
            apps_lv_set_front(false);
            post_from_lvgl(APPS_EV_HIDE, atomic_load(&s_rec->app_gen));
        }
    } else {
        L.turn_ended = true;  /* muse_apps_ui_supervise decides, once it has seen the frame's requests */
    }
    update_covering();
}

void muse_apps_open_launcher(void) {
    atomic_store(&s_launcher_wanted, true);
}

bool muse_apps_front(void) {
    return apps_lv_front();
}

bool muse_apps_covering(void) {
    return atomic_load(&s_covering);
}

/* ---- app.control tap and drag (apps_touch.h) ---- */

bool apps_task_touch_alive(uint32_t gen) {
    return atomic_load(&s_up) && gen != 0 && atomic_load(&s_rec->app_gen) == gen && atomic_load(&s_rec->published) != 0 &&
           atomic_load(&s_rec->reset_req) == atomic_load(&s_rec->reset_done) && atomic_load(&s_rec->hung) == 0;
}

apps_touch_target_t apps_task_touch_target(const char *id, uint32_t *gen) {
    if (!atomic_load(&s_up) || id == NULL || gen == NULL) {
        return APPS_TOUCH_TARGET_GONE;
    }
    if (!names_take(NAMES_LOCK_MS)) {
        return APPS_TOUCH_TARGET_BUSY;  /* the LVGL task never waits longer */
    }
    const bool runs = s_rec->names.running && strcmp(s_rec->names.id, id) == 0;
    const uint32_t g = s_rec->names.gen;
    names_give();
    if (!runs) {
        return APPS_TOUCH_TARGET_GONE;
    }
    if (atomic_load(&s_rec->hung) != 0) {
        return APPS_TOUCH_TARGET_HUNG;
    }
    if (!apps_task_touch_alive(g)) {
        return APPS_TOUCH_TARGET_GONE;  /* its table isn't on the layer yet, or a reset is outstanding */
    }
    *gen = g;
    return APPS_TOUCH_TARGET_OK;
}

/* ---- The callers ---- */

/* Why a call can't be made now, or NULL. A caller that waits can't be the app task, which would wait for itself. */
static const char *refusal(bool waits) {
    if (!atomic_load(&s_up)) {
        return MSG_DOWN;
    }
    if (waits && xTaskGetCurrentTaskHandle() == s_task) {
        return MSG_SELF;
    }
    if (atomic_load(&s_rec->hung)) {
        return MSG_HUNG;
    }
    return NULL;
}

/* Posts r, waiting for room in the queue until `until` (apps_port_mono_ms), and no longer once the app hangs: NULL once
 * it is in the queue, otherwise why not. Touches leave REQ_ROOM slots to requests. */
static const char *post_req(uint8_t type, req_t *r, int64_t until) {
    apps_event_t ev = {.type = type, .req = r};
    for (;;) {
        if (xQueueSend(s_queue, &ev, pdMS_TO_TICKS(POLL_MS)) == pdTRUE) {
            return NULL;
        }
        if (atomic_load(&s_rec->hung)) {
            return MSG_HUNG;
        }
        if (apps_port_mono_ms() >= until) {
            return MSG_BUSY;
        }
    }
}

/* Waits for r's answer until `until`, the end of the caller's bound of ms, and not at all once the app hangs. True when
 * it came (it is in the caller's buffers). Otherwise r is abandoned, so the app task writes nothing more to them, and
 * err says why. */
static bool await(req_t *r, int64_t until, int ms, char *err, size_t err_len) {
    for (;;) {
        bool hung = atomic_load(&s_rec->hung) != 0;
        bool late = apps_port_mono_ms() >= until;
        req_take();
        bool finished = r->finished;
        if (!finished && (hung || late)) {
            r->abandoned = true;
        }
        req_give();
        if (finished) {
            return true;
        }
        if (hung) {
            put_text(err, err_len, MSG_HUNG);
            return false;
        }
        if (late) {
            char text[64];
            snprintf(text, sizeof text, APPS_TASK_MSG_NO_ANSWER " %d ms", ms);
            put_text(err, err_len, text);
            return false;
        }
        apps_io_assist();  /* a job of the I/O worker that waits here runs the ops the app task may be waiting for (the app's store) */
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

static bool run_request(apps_pkg_t *pkg, bool front, bool by_id, uint32_t alarm_upto, int settle_ms, int extra_ms, apps_status_t *st,
                        char *err, size_t err_len) {
    put_text(err, err_len, "");
    if (pkg == NULL) {
        put_text(err, err_len, "no package to run");
        return false;
    }
    const char *why = refusal(true);
    req_t *r = why == NULL ? new_req(REQ_RUN, 0) : NULL;
    if (why == NULL && r == NULL) {
        why = "out of memory: no room for the request";
    }
    if (why != NULL) {
        free_pkg(pkg);
        put_text(err, err_len, why);
        if (st != NULL) {
            apps_task_status(st);
        }
        return false;
    }
    r->pkg = pkg;
    r->front = front;
    r->by_id = by_id;
    r->alarm_upto = alarm_upto;
    r->settle_ms = settle_ms < 0 ? 0 : settle_ms > SETTLE_MAX_MS ? SETTLE_MAX_MS : settle_ms;
    r->st = st;
    r->err = err;
    r->err_len = err_len;
    int wait_ms = r->settle_ms + extra_ms;
    int64_t until = apps_port_mono_ms() + wait_ms;
    const char *busy = post_req(APPS_EV_RUN, r, until);
    if (busy != NULL) {
        free_req(r);
        put_text(err, err_len, busy);
        if (st != NULL) {
            apps_task_status(st);
        }
        return false;
    }
    bool answered = await(r, until, wait_ms, err, err_len);
    bool ok = answered && r->ok;
    if (!answered && st != NULL) {
        apps_task_status(st);
    }
    release(r);
    return ok;
}

bool apps_task_run(apps_pkg_t *pkg, bool front, int settle_ms, apps_status_t *st, char *err, size_t err_len) {
    return run_request(pkg, front, false, 0, settle_ms, APPS_TASK_RUN_EXTRA_MS, st, err, err_len);
}

bool apps_task_run_by_id(apps_pkg_t *pkg, bool front, int settle_ms, apps_status_t *st, char *err, size_t err_len) {
    return run_request(pkg, front, true, 0, settle_ms, APPS_TASK_RUN_EXTRA_MS, st, err, err_len);
}

bool apps_task_run_for_alarm(apps_pkg_t *pkg, uint32_t upto, apps_status_t *st, char *err, size_t err_len) {
    return run_request(pkg, true, true, upto, 0, APPS_TASK_RUN_EXTRA_MS, st, err, err_len);
}

bool apps_task_run_for_send(apps_pkg_t *pkg, int bound_ms, char *err, size_t err_len) {
    int extra_ms = bound_ms < 1 ? 1 : bound_ms > APPS_TASK_SEND_LAUNCH_MS ? APPS_TASK_SEND_LAUNCH_MS : bound_ms;
    return run_request(pkg, false, true, 0, 0, extra_ms, NULL, err, err_len);
}

void apps_task_alarm_launch_result(uint32_t upto, apps_alarm_launch_t outcome) {
    if (!atomic_load(&s_up) || upto == 0 || xTaskGetCurrentTaskHandle() == s_task) {
        return;
    }
    apps_event_t ev = {.type = APPS_EV_ALARM_LAUNCH, .code = (uint8_t)outcome, .app_gen = upto};
    int64_t until = apps_port_mono_ms() + APPS_TASK_WAIT_MS;
    while (xQueueSend(s_queue, &ev, pdMS_TO_TICKS(POLL_MS)) != pdTRUE) {
        if (atomic_load(&s_rec->hung) || apps_port_mono_ms() >= until) {
            ESP_LOGW(TAG, "the app task's queue is full: a launch's result is lost (its alarms are given up on later)");
            return;
        }
    }
}

static void add_code(req_t *r, char **at, const apps_blob_t *b) {
    apps_code_t *c = &r->code[r->n_code++];
    size_t n = strlen(b->path) + 1;
    memcpy(*at, b->path, n);
    c->path = *at;
    *at += n;
    if (b->len > 0) {
        memcpy(*at, b->data, b->len);
    }
    c->src = *at;
    c->len = b->len;
    *at += b->len;
}

bool apps_task_compile(const apps_pkg_t *pkg, char *err, size_t err_len) {
    put_text(err, err_len, "");
    if (pkg == NULL) {
        put_text(err, err_len, "no package to compile");
        return false;
    }
    const apps_blob_t *order[APPS_MAX_FILES];
    int n = apps_pkg_compile_order(pkg, order);
    size_t bytes = 0;
    for (int i = 0; i < n; i++) {
        bytes += strlen(order[i]->path) + 1 + order[i]->len;
    }
    if (n == 0 || strcmp(order[0]->path, pkg->manifest.main) != 0) {  /* main is first when the package has it as Lua */
        bool listed = false;
        for (int i = 0; i < pkg->count && i < APPS_MAX_FILES; i++) {
            listed = listed || strcmp(pkg->files[i].path, pkg->manifest.main) == 0;
        }
        char text[APPS_PATH_MAX + 40];
        snprintf(text, sizeof text, listed ? "%s is not a .lua file" : "%s is missing from the package",
                 pkg->manifest.main);
        put_text(err, err_len, text);
        return false;
    }
    const char *why = refusal(true);
    req_t *r = why == NULL ? new_req(REQ_COMPILE, bytes) : NULL;
    if (why == NULL && r == NULL) {
        why = "out of memory: no room to copy the app's code";
    }
    if (why != NULL) {
        put_text(err, err_len, why);
        return false;
    }
    r->memory_kb = pkg->manifest.memory_kb;
    char *at = (char *)(r + 1);
    for (int i = 0; i < n; i++) {
        add_code(r, &at, order[i]);
    }
    r->err = err;
    r->err_len = err_len;
    int64_t until = apps_port_mono_ms() + APPS_TASK_WAIT_MS;
    const char *busy = post_req(APPS_EV_COMPILE, r, until);
    if (busy != NULL) {
        free_req(r);
        put_text(err, err_len, busy);
        return false;
    }
    bool ok = await(r, until, APPS_TASK_WAIT_MS, err, err_len) && r->ok;
    release(r);
    return ok;
}

void apps_task_set_list(const apps_listed_t *apps, int n) {
    if (s_rec == NULL || s_names_lock == NULL) {
        return;  /* the mount's list can come as the task starts, before s_up: the record is there by then */
    }
    n = apps == NULL || n < 0 ? 0 : n > APPS_TASK_LIST_MAX ? APPS_TASK_LIST_MAX : n;
    if (!names_take(LOCK_MS)) {
        ESP_LOGW(TAG, "the launcher's list wasn't updated: the names were busy");
        return;
    }
    for (int i = 0; i < n; i++) {
        put_text(s_rec->names.list[i].id, sizeof s_rec->names.list[i].id, apps[i].id);
        put_text(s_rec->names.list[i].name, sizeof s_rec->names.list[i].name, apps[i].name);
        put_text(s_rec->names.list[i].icon, sizeof s_rec->names.list[i].icon, apps[i].icon);
    }
    s_rec->names.list_n = n;
    names_give();
    atomic_store(&s_list_changed, true);
}

bool apps_task_running(char *id, size_t cap) {
    bool running = false;
    put_text(id, cap, "");
    if (atomic_load(&s_up) && names_take(LOCK_MS)) {
        running = s_rec->names.running;
        if (running) {
            put_text(id, cap, s_rec->names.id);
        }
        names_give();
    }
    return running;
}

bool apps_task_footprint(char *id, size_t cap, size_t *bytes) {
    put_text(id, cap, "");
    *bytes = 0;
    bool loaded = false;
    if (atomic_load(&s_up) && rec_take(STATUS_LOCK_MS)) {
        loaded = s_rec->loaded;
        if (loaded) {
            put_text(id, cap, s_rec->st.id);
            *bytes = s_rec->heap_bytes + s_rec->pkg_bytes;
        }
        rec_give();
    }
    return loaded;
}

void apps_task_launch(const char *id, bool front) {
    if (id == NULL || !apps_id_valid(id)) {
        ESP_LOGW(TAG, "launch: not an app id");
        apps_task_launch_refused("not an app id");
        return;
    }
    const char *why = refusal(false);
    req_t *r = why == NULL ? new_req(REQ_LAUNCH, 0) : NULL;
    if (why != NULL || r == NULL) {
        ESP_LOGW(TAG, "launch %s: %s", id, why != NULL ? why : "out of memory");
        apps_task_launch_refused(why != NULL ? why : "out of memory");
        return;
    }
    r->holders = 1;
    r->front = front;
    put_text(r->id, sizeof r->id, id);
    apps_event_t ev = {.type = APPS_EV_RUN, .req = r};
    if (xQueueSend(s_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "launch %s: %s", id, MSG_BUSY);
        free_req(r);
        apps_task_launch_refused(MSG_BUSY);
    }
}

void apps_task_launch_refused(const char *why) {
    /* Before the counts: the LVGL task reads it once it sees them move. A short wait (the LVGL task calls this too, inside a pick): its
     * holders only copy, and a refusal whose words don't get in is said as one without words ("Try again in a moment"). */
    if (atomic_load(&s_up) && names_take(NAMES_LOCK_MS)) {
        put_text(s_rec->names.refused, sizeof s_rec->names.refused, why != NULL ? why : "");
        names_give();
    }
    if (for_memory(why)) {
        atomic_fetch_add(&s_launch_memory_refusals, 1);
    }
    atomic_fetch_add(&s_launch_refusals, 1);
}

/* apps_task_stop, and apps_task_stop_for_room's (for_room: see APPS_EV_STOP). */
static bool stop_current(bool for_room, char *err, size_t err_len) {
    char why[128] = "";
    const char *refused = refusal(true);
    req_t *r = refused == NULL ? new_req(REQ_STOP, 0) : NULL;
    bool ok = false;
    if (refused != NULL || r == NULL) {
        put_text(why, sizeof why, refused != NULL ? refused : "out of memory: no room for the request");
    } else {
        r->for_room = for_room;
        r->err = why;  /* the caller's own buffer, which outlives its wait */
        r->err_len = sizeof why;
        int64_t until = apps_port_mono_ms() + APPS_TASK_WAIT_MS;
        const char *busy = post_req(APPS_EV_STOP, r, until);
        if (busy != NULL) {
            free_req(r);
            put_text(why, sizeof why, busy);
        } else {
            ok = await(r, until, APPS_TASK_WAIT_MS, why, sizeof why) && r->ok;
            release(r);
        }
    }
    if (!ok) {
        ESP_LOGW(TAG, "stop: %s", why);
    }
    put_text(err, err_len, why);
    return ok;
}

bool apps_task_stop(char *err, size_t err_len) {
    return stop_current(false, err, err_len);
}

bool apps_task_stop_for_room(const char *id, size_t bytes, unsigned memory_kb) {
    char other[APPS_ID_MAX + 1];
    size_t frees = 0;
    if (id == NULL || !apps_task_footprint(other, sizeof other, &frees) || strcmp(other, id) == 0) {
        return false;
    }
    size_t free_now = apps_port_psram_free();
    size_t after = frees > SIZE_MAX - free_now ? SIZE_MAX : free_now + frees;
    if (apps_room_beside(free_now, id, bytes, memory_kb, other, frees, NULL, 0) || !apps_room(after, id, bytes, memory_kb, NULL, 0)) {
        return false;  /* it fits beside the other, or even the other's end wouldn't make room: the admission says which */
    }
    ESP_LOGI(TAG, "launch %s: stopping %s first: %s fits only once it has ended (%u KB free, %u KB once it ends)", id, other, id,
             (unsigned)(free_now / 1024), (unsigned)(after / 1024));
    char why[128];
    return stop_current(true, why, sizeof why);  /* a failure logs why */
}

char *apps_task_message(const char *id, const char *event, const char *data_json, bool show, int timeout_ms, char *err,
                        size_t err_len) {
    put_text(err, err_len, "");
    if (id == NULL || !apps_id_valid(id)) {
        put_text(err, err_len, "not an app id");
        return NULL;
    }
    event = event != NULL ? event : "";
    size_t event_len = strlen(event), data_len = data_json != NULL ? strlen(data_json) : 0;
    int wait_ms = timeout_ms > 0 ? timeout_ms : APPS_TASK_WAIT_MS;
    const char *why = refusal(true);
    req_t *r = why == NULL ? new_req(REQ_MESSAGE, event_len + 1 + data_len + 1) : NULL;
    if (why == NULL && r == NULL) {
        why = "out of memory: no room for the request";
    }
    if (why != NULL) {
        put_text(err, err_len, why);
        return NULL;
    }
    put_text(r->id, sizeof r->id, id);
    char *at = (char *)(r + 1);
    memcpy(at, event, event_len + 1);
    r->event = at;
    at += event_len + 1;
    if (data_len > 0) {
        memcpy(at, data_json, data_len);
    }
    at[data_len] = '\0';
    r->data = at;
    r->data_len = data_len;
    r->front = show;
    r->err = err;
    r->err_len = err_len;
    int64_t until = apps_port_mono_ms() + wait_ms;
    const char *busy = post_req(APPS_EV_MESSAGE, r, until);
    if (busy != NULL) {
        free_req(r);
        put_text(err, err_len, busy);
        return NULL;
    }
    char *reply = NULL;
    if (await(r, until, wait_ms, err, err_len) && r->ok) {
        reply = r->reply;  /* finished: the app task writes nothing more */
        r->reply = NULL;
    }
    release(r);
    return reply;
}

void apps_task_status(apps_status_t *st) {
    if (st == NULL) {
        return;
    }
    if (!atomic_load(&s_up)) {
        memset(st, 0, sizeof *st);
        return;
    }
    if (rec_take(STATUS_LOCK_MS)) {
        memcpy(st, &s_rec->st, sizeof *st);
        if (s_rec->loaded) {
            /* Read under the lock, as its base is: dropped only grows, so the difference can't wrap. */
            st->dropped_events = atomic_load(&s_rec->dropped) - s_rec->dropped_base;
        }
        rec_give();
    } else {
        memset(st, 0, sizeof *st);  /* the record was busy for that long: what is read without it */
    }
    st->front = apps_lv_front();
    if (atomic_load(&s_rec->hung)) {
        st->state = APPS_STATE_HUNG;
    }
}

void apps_task_brief(char *id, size_t cap, apps_state_t *state, uint32_t *mem_kb, uint32_t *peak_kb) {
    put_text(id, cap, "");
    *state = APPS_STATE_STOPPED;
    *mem_kb = *peak_kb = 0;
    if (!atomic_load(&s_up) || !rec_take(STATUS_LOCK_MS)) {
        return;
    }
    if (s_rec->loaded) {
        put_text(id, cap, s_rec->st.id);
        *mem_kb = s_rec->st.mem_kb;  /* an app that has ended has freed its heap */
    }
    *state = s_rec->st.state;
    *peak_kb = s_rec->st.peak_kb;
    rec_give();
    if (atomic_load(&s_rec->hung)) {
        *state = APPS_STATE_HUNG;
    }
}

void muse_apps_brief(char *resident, size_t cap, const char **state, unsigned *lua_kb) {
    apps_state_t st;
    uint32_t mem_kb, peak_kb;
    apps_task_brief(resident, cap, &st, &mem_kb, &peak_kb);
    *state = apps_state_name(st);
    *lua_kb = (unsigned)mem_kb;
}

void apps_task_show(void) {
    request_front(true);  /* the one door of every front: the LVGL task holds it back during a voice turn (C11) */
}

void apps_task_keep_awake(bool on) {
    if (on && !T.keep_awake) {
        T.poke_at = 0;  /* the first poke at once, at the next round: only for a change from off to on, so that the rate is the loop's */
    }
    T.keep_awake = on;
}

void apps_task_call_restart(void) {
    if (s_rec != NULL && atomic_load(&s_rec->in_call)) {
        T.call_began = apps_port_mono_ms();  /* the call's time, for the supervisor and for the status's worst call, begins here */
        T.call_stolen = apps_rt_stolen_ms();
        atomic_store(&s_rec->call_stolen, T.call_stolen);
        atomic_store(&s_rec->call_started, (uint32_t)T.call_began);
    }
}

void apps_task_exit(void) {
    T.exit_asked = true;
}

/* The Link's first word on the boot's mount, kept; the app task, if it is up, is woken to act on it at once. */
static void boot_word(int word) {
    int waiting = BOOT_WAITING;
    if (atomic_compare_exchange_strong(&s_boot_word, &waiting, word) && atomic_load(&s_up)) {
        apps_event_t ev = {.type = APPS_EV_WAKE};
        (void)xQueueSend(s_queue, &ev, 0);  /* with the queue full the app task is awake anyway */
    }
}

void muse_apps_link_registered(void) {
    boot_word(BOOT_REGISTERED);
}

void muse_apps_link_offline(void) {
    boot_word(BOOT_OFFLINE);
}

bool muse_apps_starting(void) {
    return atomic_load(&s_up) && apps_store_mode() == APPS_STORAGE_NONE;
}

bool apps_task_current(void) {
    return s_task != NULL && xTaskGetCurrentTaskHandle() == s_task;
}

esp_err_t muse_apps_start(void) {
    static bool console_added;
    if (s_task != NULL) {
        return ESP_OK;
    }
    apps_port_init();
    s_rec_lock = xSemaphoreCreateMutexStatic(&s_rec_lock_buf);
    s_req_lock = xSemaphoreCreateMutexStatic(&s_req_lock_buf);
    s_names_lock = xSemaphoreCreateMutexStatic(&s_names_lock_buf);
    apps_io_init();
    apps_io_set_first(apps_store_mount_once);  /* the worker mounts the store before its first job or op (apps_store.h) */
    apps_values_init();  /* the lock of the write budget and of the failures' notices, before the worker or this task runs */
    apps_net_init(vm_done, vm_alive);  /* the network worker's hooks: it is made by the first vm request */
    apps_ask_setup(ask_done, ask_log);  /* the muse module's: before any app runs */
    if (!console_added) {
        /* Even if the task can't be made below: the console then says that Muse apps aren't running. */
        muse_input_add_console_hook(muse_apps_console);
        console_added = true;
    }
    s_rec = heap_caps_calloc(1, sizeof *s_rec, CAPS_PSRAM);
    s_queue = xQueueCreateWithCaps(APPS_QUEUE_LEN, sizeof(apps_event_t), MALLOC_CAP_SPIRAM);
    if (s_rec != NULL && s_queue != NULL &&
        xTaskCreatePinnedToCoreWithCaps(apps_task, "muse_apps", APPS_TASK_STACK, NULL, APPS_TASK_PRIORITY, &s_task,
                                        APPS_TASK_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        atomic_store(&s_up, true);
        apps_alarm_set_fired_cb(on_alarm_fired);  /* no alarm can be armed before an app runs */
        return ESP_OK;
    }
    ESP_LOGE(TAG, "no memory for the app task");
    if (s_queue != NULL) {
        vQueueDeleteWithCaps(s_queue);
    }
    heap_caps_free(s_rec);
    s_queue = NULL;
    s_rec = NULL;
    s_task = NULL;
    return ESP_ERR_NO_MEM;
}
