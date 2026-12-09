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

#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "apps_alarm.h"
#include "apps_install.h"
#include "apps_io.h"
#include "apps_port.h"
#include "apps_store.h"
#include "apps_task.h"
#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "muse_lua_apps.h"
#include "sdkconfig.h"

/*
 * The USB console's ">app.*" lines (muse_lua_apps.h has the commands). muse_input's serial task calls the hook with each
 * whole line it reads, at most 1,023 bytes after the '>' (a longer one never comes here), on a stack of 3,584 bytes:
 * so nothing here keeps an array of more than 128 bytes in a frame, and everything else is on the heap (PSRAM on the
 * gadget). Senders send a file in pieces of at most 768 base64 characters, each after the last one's "@app.ack".
 *
 * Who owns what. The stage (the files put for one id, in PSRAM) is the serial task's, until a commit moves it into its
 * job; the job, on the I/O worker, reads the files out of it (taking each one's bytes), runs the install pipeline and
 * frees what is left. The stage's blocks hold at most STAGE_SLACK bytes beyond what was put, so it is never much more
 * than the 2 MB an app may be, and a stage that has had no put for MUSE_APPS_STAGE_IDLE_MS is freed by the app task's
 * rounds (muse_apps_console_tick): the stage's lock, which the serial task makes before its first stage and holds while
 * it touches one, keeps the two apart. The store is the worker's (apps_store.h), so a launch and the list are jobs too.
 * Stop, status and send wait on the serial task, each bounded by the app task's own waits (APPS_TASK_WAIT_MS). The
 * launch job is also muse_apps_launch's, for any task (the launcher's pick comes through apps_task_launch): that one
 * runs the app where it was asked to, with no settle, by id (apps_task_run_by_id: an app of that id that runs by then
 * is fronted, not started again), and prints nothing. app.launch runs the store's copy afresh, as an install's run.
 *
 * Link's app.install (muse_apps_install, Task 22) is a job of the same worker: the install from the VM (apps_install_from_vm)
 * with the same ops as a commit, under the same hold (one install at a time, from the console or Link), its result handed to
 * the caller's done, which owns it. The session's task only queues it.
 *
 * Replies. Every one is one line: "@app.ack <path> <seq>", "@app {...}" or "@app.err {...}", the JSON made by cJSON
 * (texts travel escaped, tracebacks included) and written with one printf, so that no log line splits it, then
 * pushed out to the host (apps_port_console_flush: a line that ends on a 64-byte USB packet would otherwise wait for
 * the console's next output).
 */

#define STAGE_FILES (APPS_MAX_FILES + 1)  /* manifest.json, in slot 0, and as many files as a package has */
#define MIN_CAP 1024                      /* a staged file's first block */
#define STAGE_SLACK (STAGE_FILES * MIN_CAP)  /* what the stage's blocks may hold beyond the bytes put */
#define ERR_MAX 1024                      /* what apps_task_message says of a failure: a handler's error, a crash */

#define MSG_BAD_PATH "'%s' is not an allowed path (a-z 0-9 _ . / -, no '..', at most 64 characters)"

typedef struct {
    char path[APPS_PATH_MAX + 1];  /* "" for a free slot */
    uint8_t *data;                 /* cap bytes of apps_port_realloc, len of them put */
    size_t len, cap;
    unsigned next;                 /* the seq that comes next */
} staged_t;

typedef struct {
    char id[APPS_ID_MAX + 1];
    staged_t files[STAGE_FILES];
    size_t app_bytes, image_bytes, sound_bytes;  /* what is staged, manifest.json in the app's */
} stage_t;

/* A job for the I/O worker: a commit's (which has the stage) or a launch's. */
typedef struct {
    char id[APPS_ID_MAX + 1];
    bool run;        /* a commit's "run" */
    bool front;      /* a launch's place */
    bool print;      /* a launch the console asked for: it settles, and its result is printed */
    uint32_t alarm_upto;  /* a launch for an app's alarms: its identity (apps_alarm_wanted), and the app task is told what came of it; else 0 */
    stage_t *stage;
    char why[192];   /* a launch's failure, said once (a frame keeps no array over 128 bytes) */
} job_t;

static const char *TAG = "muse_apps";
static stage_t *s_stage;  /* under the stage's lock: the serial task's, and the app task's to free once it is idle */
static int64_t s_stage_at;  /* under the stage's lock: the last put's time */
static StaticSemaphore_t s_stage_lock_buf;
static _Atomic(SemaphoreHandle_t) s_stage_lock;  /* made by the serial task before its first stage */

/* The stage's lock: the serial task's, held while it touches the stage. */
static void stage_take(void) {
    SemaphoreHandle_t lock = atomic_load(&s_stage_lock);
    if (lock == NULL) {
        lock = xSemaphoreCreateMutexStatic(&s_stage_lock_buf);  /* the serial task alone makes it: nothing else can */
        atomic_store(&s_stage_lock, lock);
    }
    xSemaphoreTake(lock, portMAX_DELAY);
}

static void stage_give(void) {
    xSemaphoreGive(atomic_load(&s_stage_lock));
}

/* ---- Replies ---- */

/* Whether op prints in JSON as it is: our own commands do. */
static bool plain(const char *op) {
    for (; *op != '\0'; op++) {
        if (*op < 'a' || *op > 'z') {
            return false;
        }
    }
    return true;
}

/* One reply line: prefix, then item's JSON (an object) with "op" first when op isn't NULL. */
static void print_reply(const char *prefix, const char *op, const cJSON *item) {
    char *text = item != NULL ? cJSON_PrintUnformatted(item) : NULL;
    if (text == NULL) {
        printf("@app.err {\"op\":\"%s\",\"message\":\"out of memory\"}\n", op != NULL && plain(op) ? op : "?");
    } else if (op != NULL) {
        printf("%s{\"op\":\"%s\"%s%s\n", prefix, op, text[1] == '}' ? "" : ",", text + 1);
    } else {
        printf("%s%s\n", prefix, text);
    }
    apps_port_console_flush();
    cJSON_free(text);
}

/* "@app.err {"op":op,["id":id,]["path":path,]"message":...}", the message made from fmt. op, id and path are shown as
 * they are, so callers pass them clean (apps_text_shown). */
static void fail(const char *op, const char *id, const char *path, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void fail(const char *op, const char *id, const char *path, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *message = n >= 0 ? apps_port_ctl_alloc((size_t)n + 1) : NULL;
    if (message != NULL) {
        va_start(ap, fmt);
        vsnprintf(message, (size_t)n + 1, fmt, ap);
        va_end(ap);
    }
    cJSON *r = message != NULL ? cJSON_CreateObject() : NULL;
    bool ok = r != NULL && cJSON_AddStringToObject(r, "op", op) != NULL &&
              (id == NULL || cJSON_AddStringToObject(r, "id", id) != NULL) &&
              (path == NULL || cJSON_AddStringToObject(r, "path", path) != NULL) &&
              cJSON_AddStringToObject(r, "message", message) != NULL;
    print_reply("@app.err ", ok ? NULL : op, ok ? r : NULL);
    cJSON_Delete(r);
    apps_port_free(message);
}

/* A result of apps_install (or a job's own object) as "@app {"op":op,...}". NULL is no memory for it. */
static void print_result(const char *op, const char *id, const cJSON *r) {
    if (r == NULL) {
        fail(op, id, NULL, "out of memory: no room for the result");
        return;
    }
    print_reply("@app ", op, r);
}

/* ---- Words ---- */

typedef struct {
    const char *p;
    size_t n;
} word_t;

/* The next word of *at, spaces before it skipped, and *at moved past it. */
static word_t next_word(const char **at) {
    const char *s = *at;
    while (*s == ' ') {
        s++;
    }
    const char *e = s;
    while (*e != '\0' && *e != ' ') {
        e++;
    }
    *at = e;
    return (word_t){s, (size_t)(e - s)};
}

/* What is left of the line, spaces before it skipped. */
static const char *rest(const char *at) {
    while (*at == ' ') {
        at++;
    }
    return at;
}

static bool is(word_t w, const char *s) {
    return w.n == strlen(s) && memcmp(w.p, s, w.n) == 0;
}

/* w into out (cap bytes with its NUL): false when it doesn't fit. */
static bool copy_word(word_t w, char *out, size_t cap) {
    if (w.n == 0 || w.n >= cap) {
        return false;
    }
    memcpy(out, w.p, w.n);
    out[w.n] = '\0';
    return true;
}

/* An app id from w, or a refusal for op. */
static bool take_id(const char *op, word_t w, const char *path, char *id) {
    if (copy_word(w, id, APPS_ID_MAX + 1) && apps_id_valid(id)) {
        return true;
    }
    char shown[APPS_SHOWN_MAX + 4];
    apps_text_shown(w.p, w.n, APPS_SHOWN_MAX, shown);
    fail(op, strcmp(op, "put") == 0 ? NULL : shown, path, APPS_MSG_BAD_ID, shown);
    return false;
}

/* A seq: a whole number of at most 9 digits. */
static bool take_seq(word_t w, unsigned *seq) {
    if (w.n == 0 || w.n > 9) {
        return false;
    }
    unsigned v = 0;
    for (size_t i = 0; i < w.n; i++) {
        if (w.p[i] < '0' || w.p[i] > '9') {
            return false;
        }
        v = v * 10 + (unsigned)(w.p[i] - '0');
    }
    *seq = v;
    return true;
}

/* ---- Base64 ---- */

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

/* 0 when every character of s[0, n) can be where it is ('=' only as the last one or two), else the position (from 1)
 * of the first that can't. */
static size_t b64_bad_at(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (b64_value(s[i]) >= 0 || (s[i] == '=' && (i + 1 == n || (i + 2 == n && s[n - 1] == '=')))) {
            continue;
        }
        return i + 1;
    }
    return 0;
}

/* The bytes base64 s[0, n) (checked, n a multiple of 4) decodes to. */
static size_t b64_len(const char *s, size_t n) {
    size_t pads = n > 0 && s[n - 1] == '=' ? (n > 1 && s[n - 2] == '=' ? 2 : 1) : 0;
    return n / 4 * 3 - pads;
}

static void b64_decode(const char *s, size_t n, uint8_t *out) {
    for (size_t i = 0; i < n; i += 4) {
        uint32_t v = 0;
        int pads = 0;
        for (int k = 0; k < 4; k++) {
            int d = b64_value(s[i + k]);
            pads += d < 0;
            v = (v << 6) | (uint32_t)(d < 0 ? 0 : d);
        }
        *out++ = (uint8_t)(v >> 16);
        if (pads < 2) {
            *out++ = (uint8_t)(v >> 8);
        }
        if (pads < 1) {
            *out++ = (uint8_t)v;
        }
    }
}

/* ---- The stage ---- */

static void stage_free(stage_t *stage) {
    if (stage == NULL) {
        return;
    }
    for (int i = 0; i < STAGE_FILES; i++) {
        apps_port_free(stage->files[i].data);
    }
    apps_port_free(stage);
}

static bool is_manifest(const char *path) {
    return strcmp(path, "manifest.json") == 0;
}

static staged_t *find_file(stage_t *stage, const char *path) {
    for (int i = 0; i < STAGE_FILES; i++) {
        if (strcmp(stage->files[i].path, path) == 0) {
            return &stage->files[i];
        }
    }
    return NULL;
}

/* A slot for path: manifest.json's own, or the first free one of the rest. NULL when they are all taken. */
static staged_t *new_file(stage_t *stage, const char *path) {
    int i = is_manifest(path) ? 0 : 1;
    for (; i < STAGE_FILES && stage->files[i].path[0] != '\0'; i++) {
        if (i == 0) {
            return NULL;  /* can't be: find_file finds manifest.json first */
        }
    }
    if (i == STAGE_FILES) {
        return NULL;
    }
    staged_t *f = &stage->files[i];
    snprintf(f->path, sizeof f->path, "%s", path);
    return f;
}

/* f's bytes leave the totals. */
static void unaccount(stage_t *stage, const staged_t *f) {
    stage->app_bytes -= f->len;
    if (apps_file_kind(f->path) == APPS_FILE_IMAGE) {
        stage->image_bytes -= f->len;
    }
    if (apps_file_kind(f->path) == APPS_FILE_SOUND) {
        stage->sound_bytes -= f->len;
    }
}

/* f goes from the stage: the next piece of it must be seq 0. */
static void drop_file(stage_t *stage, staged_t *f) {
    unaccount(stage, f);
    apps_port_free(f->data);
    memset(f, 0, sizeof *f);
}

/*
 * The block f grows to for len bytes, at most max: doubling, so a file is copied a few times and not for each piece,
 * but the stage's blocks never hold more than STAGE_SLACK bytes beyond what was put, so the stage stays within the
 * 2 MB an app may be and that slack whatever the files are. The other files' blocks are fitted to their bytes first (a
 * sender sends one file after another, so they are done), and f gets what the slack leaves beyond len.
 */
static size_t grown_cap(stage_t *stage, const staged_t *f, size_t len, size_t max) {
    size_t spare = 0;
    for (int i = 0; i < STAGE_FILES; i++) {
        staged_t *g = &stage->files[i];
        if (g == f || g->cap <= g->len) {
            continue;
        }
        if (g->len == 0) {
            apps_port_free(g->data);
            g->data = NULL;
            g->cap = 0;
            continue;
        }
        uint8_t *fitted = apps_port_realloc(g->data, g->len);  /* smaller: in place */
        if (fitted != NULL) {
            g->data = fitted;
            g->cap = g->len;
        }
        spare += g->cap - g->len;
    }
    size_t room = spare < STAGE_SLACK ? STAGE_SLACK - spare : 0;
    size_t cap = f->cap * 2 > len ? f->cap * 2 : len;
    cap = cap < MIN_CAP ? MIN_CAP : cap > max ? max : cap;
    return cap - len > room ? len + room : cap;
}

/* The source of a commit's job (apps_install.h): a file's bytes leave the stage for the pipeline, fitted to their
 * length. */
static bool stage_read(void *ctx, const char *rel, size_t max, int64_t deadline_us, uint8_t **data, size_t *len,
                       const char **code, char *err, size_t err_len) {
    (void)max;
    (void)deadline_us;  /* the bytes are here already */
    (void)code;         /* a read that fails is read_failed */
    staged_t *f = find_file(ctx, rel);
    if (f == NULL || (f->data == NULL && f->len > 0)) {
        snprintf(err, err_len, "reading %s: it wasn't sent (app.put)", rel);
        return false;
    }
    if (f->data == NULL) {
        f->data = apps_port_realloc(NULL, 1);  /* an empty file is a block of one byte */
        f->cap = 1;
    } else if (f->len > 0 && f->len < f->cap) {
        uint8_t *fitted = apps_port_realloc(f->data, f->len);
        if (fitted != NULL) {
            f->data = fitted;
        }
    }
    if (f->data == NULL) {
        snprintf(err, err_len, "reading %s: out of memory", rel);
        return false;
    }
    *data = f->data;
    *len = f->len;
    f->data = NULL;
    f->cap = 0;
    return true;
}

/* ---- The commands ---- */

static void put_staged(const char *id, const char *path, apps_file_kind_t kind, unsigned seq, const char *b64, size_t n);

static void put(const char *args) {
    const char *at = args;
    word_t id_w = next_word(&at), path_w = next_word(&at), seq_w = next_word(&at);
    const char *b64 = rest(at);
    if (seq_w.n == 0) {
        fail("put", NULL, NULL, "usage: app.put <id> <path> <seq> <base64>");
        return;
    }
    char shown[APPS_SHOWN_MAX + 4], id[APPS_ID_MAX + 1], path[APPS_PATH_MAX + 1];
    apps_text_shown(path_w.p, path_w.n, APPS_SHOWN_MAX, shown);
    if (!take_id("put", id_w, shown, id)) {
        return;
    }
    if (!copy_word(path_w, path, sizeof path) || !apps_path_valid(path)) {
        fail("put", NULL, shown, MSG_BAD_PATH, shown);
        return;
    }
    apps_file_kind_t kind = apps_file_kind(path);
    if (kind == APPS_FILE_BAD) {
        fail("put", NULL, path, "'%s' has an unsupported type (use .lua, .json, .bin or .wav)", path);
        return;
    }
    unsigned seq;
    if (!take_seq(seq_w, &seq)) {
        fail("put", NULL, path, "seq must be a whole number");
        return;
    }
    size_t n = strlen(b64), bad = b64_bad_at(b64, n);
    if (bad > 0) {
        fail("put", NULL, path, "bad base64 at character %u", (unsigned)bad);
        return;
    }
    if (n % 4 != 0) {
        fail("put", NULL, path, "bad base64: %u characters isn't a multiple of 4", (unsigned)n);
        return;
    }
    stage_take();
    put_staged(id, path, kind, seq, b64, n);
    stage_give();
}

/* The stage part of a put (the stage's lock held): the piece goes into the file, or the refusal is said. */
static void put_staged(const char *id, const char *path, apps_file_kind_t kind, unsigned seq, const char *b64, size_t n) {
    s_stage_at = apps_port_mono_ms();
    if (s_stage == NULL || strcmp(s_stage->id, id) != 0) {
        stage_free(s_stage);  /* a new id: the old stage goes */
        s_stage = apps_port_realloc(NULL, sizeof *s_stage);
        if (s_stage == NULL) {
            fail("put", NULL, path, "out of memory: no room to stage the app");
            return;
        }
        memset(s_stage, 0, sizeof *s_stage);
        snprintf(s_stage->id, sizeof s_stage->id, "%s", id);
    }
    staged_t *f = find_file(s_stage, path);
    if (seq == 0 && f != NULL) {
        unaccount(s_stage, f);  /* sent again from the start */
        f->len = 0;
    } else if (seq == 0) {
        f = new_file(s_stage, path);
        if (f == NULL) {
            fail("put", NULL, path, "more than %d files besides manifest.json", APPS_MAX_FILES);
            return;
        }
    } else if (f == NULL || seq != f->next) {
        fail("put", NULL, path, "expected seq %u", f != NULL ? f->next : 0u);
        return;
    }
    /* The limits, as the bytes arrive: a file over one is dropped whole. */
    size_t bytes = b64_len(b64, n), max = is_manifest(path) ? APPS_MANIFEST_MAX : apps_file_max(kind);
    size_t len = f->len + bytes;
    if (len > max) {
        drop_file(s_stage, f);
        fail("put", NULL, path, "%s is larger than %u KB", path, (unsigned)(max / 1024));
        return;
    }
    if (s_stage->app_bytes + bytes > APPS_APP_MAX) {
        drop_file(s_stage, f);
        fail("put", NULL, path, "the app is larger than 2 MB");
        return;
    }
    if (kind == APPS_FILE_IMAGE && s_stage->image_bytes + bytes > APPS_IMAGES_TOTAL_MAX) {
        drop_file(s_stage, f);
        fail("put", NULL, path, "images add up to more than 1.5 MB");
        return;
    }
    if (kind == APPS_FILE_SOUND && s_stage->sound_bytes + bytes > APPS_SOUNDS_TOTAL_MAX) {
        drop_file(s_stage, f);
        fail("put", NULL, path, "sounds add up to more than 1 MB");
        return;
    }
    if (len > f->cap) {
        size_t cap = grown_cap(s_stage, f, len, max);
        uint8_t *grown = apps_port_realloc(f->data, cap);
        if (grown == NULL) {
            drop_file(s_stage, f);
            fail("put", NULL, path, "out of memory: no room for %s", path);
            return;
        }
        f->data = grown;
        f->cap = cap;
    }
    if (bytes > 0) {
        b64_decode(b64, n, f->data + f->len);  /* straight into the stage (an empty piece may have no block yet) */
    }
    f->len = len;
    s_stage->app_bytes += bytes;
    if (kind == APPS_FILE_IMAGE) {
        s_stage->image_bytes += bytes;
    }
    if (kind == APPS_FILE_SOUND) {
        s_stage->sound_bytes += bytes;
    }
    f->next = seq + 1;
    printf("@app.ack %s %u\n", path, seq);
    apps_port_console_flush();
}

static bool install_run(apps_pkg_t *p, int settle_ms, apps_status_t *st, char *err, size_t n) {
    return apps_task_run(p, true, settle_ms, st, err, n);  /* C2: an install with a run fronts the app */
}

/* The store keeps the package (apps_store.h): on the apps partition, or in PSRAM on a gadget without one (or whose partition couldn't be
 * mounted), which results say with the store's hint. A commit's, a launch's and Link's install's. */
static const apps_install_ops_t INSTALL_OPS = {apps_task_compile, apps_store_commit, install_run, apps_store_storage,
                                               apps_store_hint};

static void commit_job(void *arg) {
    job_t *job = arg;
    apps_source_t src = {stage_read, job->stage, "usb"};
    cJSON *r = apps_install_run(job->id, job->run, &src, &INSTALL_OPS);
    stage_free(job->stage);
    apps_install_end();  /* before the result: a commit sent once it is read isn't busy */
    print_result("commit", job->id, r);
    cJSON_Delete(r);
    apps_port_free(job);
}

static void commit_staged(const char *id, bool run);

static void commit(const char *args) {
    const char *at = args;
    word_t id_w = next_word(&at), run_w = next_word(&at), more = next_word(&at);
    if (id_w.n == 0 || (run_w.n > 0 && !is(run_w, "run")) || more.n > 0) {
        fail("commit", NULL, NULL, "usage: app.commit <id> [run]");
        return;
    }
    char id[APPS_ID_MAX + 1];
    if (!take_id("commit", id_w, NULL, id)) {
        return;
    }
    /* One install at a time, first: the same commit sent again while its job runs is busy, though its stage went into
     * that job. */
    if (!apps_install_try_begin()) {
        fail("commit", id, NULL, APPS_INSTALL_BUSY);
        return;
    }
    stage_take();
    commit_staged(id, run_w.n > 0);
    stage_give();
}

/* The stage part of a commit (the stage's lock held): the stage goes into the job, or the refusal is said. */
static void commit_staged(const char *id, bool run) {
    bool staged = false;
    if (s_stage != NULL && strcmp(s_stage->id, id) == 0) {
        for (int i = 0; i < STAGE_FILES; i++) {
            staged = staged || s_stage->files[i].path[0] != '\0';
        }
    }
    if (!staged) {
        apps_install_end();
        fail("commit", id, NULL, "nothing is staged for %s: send its files with app.put first", id);
        return;
    }
    job_t *job = apps_port_ctl_alloc(sizeof *job);
    if (job == NULL) {
        apps_install_end();
        fail("commit", id, NULL, "out of memory: no room for the install");
        return;
    }
    memset(job, 0, sizeof *job);
    snprintf(job->id, sizeof job->id, "%s", id);
    job->run = run;
    job->stage = s_stage;
    s_stage = NULL;  /* the job's from here: a put after this starts a new stage */
    if (!apps_io_submit(commit_job, job)) {
        s_stage = job->stage;  /* kept for another try */
        s_stage_at = apps_port_mono_ms();
        apps_port_free(job);
        apps_install_end();
        fail("commit", id, NULL, APPS_IO_REFUSED);
    }
}

/* The store's copy of job->id, run. The console's (R13.5) runs it through apps_task_run in front, settles and prints its
 * result; anyone else's (muse_apps_launch) runs it by id where it was asked to, with no settle, and says only a failure,
 * in one log line. A launch for an app's alarms (muse_apps_launch_alarm) first asks whether any of the firings it was for still
 * waits (it may have waited behind a long job of this worker): when none does it is skipped, and nothing is loaded or replaced.
 * Otherwise it runs the app in front through apps_task_run_for_alarm, and tells the app task what came of it, whichever way
 * it went (apps_task_alarm_launch_result): the app task never waits for this worker. */
static void launch_job(void *arg) {
    job_t *job = arg;
    if (job->alarm_upto != 0 && !apps_alarm_wanted(job->id, job->alarm_upto)) {
        apps_port_free(job);
        return;
    }
    apps_store_make_room(job->id);  /* the app that is loaded ends first when the launch needs its room */
    apps_pkg_t *pkg = apps_port_realloc(NULL, sizeof *pkg);
    snprintf(job->why, sizeof job->why, "out of memory: no room to load the app");
    if (pkg != NULL && apps_store_load(job->id, pkg, job->why, sizeof job->why)) {
        if (job->print) {
            cJSON *r = apps_install_launch(pkg, &INSTALL_OPS);  /* it takes the copy: the app task frees it */
            print_result("launch", job->id, r);
            cJSON_Delete(r);
        } else if (job->alarm_upto != 0) {
            bool ok = apps_task_run_for_alarm(pkg, job->alarm_upto, NULL, job->why, sizeof job->why);  /* it takes it too */
            if (!ok && strcmp(job->why, APPS_TASK_ALARM_GONE) == 0) {
                apps_port_free(job);  /* its alarms went while it was loaded: nothing ran, and nothing waits to be told */
                return;
            }
            if (!ok) {
                ESP_LOGW(TAG, "launch %s: %s", job->id, job->why);
            }
            apps_task_alarm_launch_result(job->alarm_upto, ok ? APPS_ALARM_LAUNCH_STARTED : APPS_ALARM_LAUNCH_FAILED);
        } else if (!apps_task_run_by_id(pkg, job->front, 0, NULL, job->why, sizeof job->why)) {  /* it takes it too */
            ESP_LOGW(TAG, "launch %s: %s", job->id, job->why);
        }
    } else {
        apps_port_free(pkg);
        if (job->print) {
            fail("launch", job->id, NULL, "%s", job->why);
        } else {
            ESP_LOGW(TAG, "launch %s: %s", job->id, job->why);
        }
        if (!job->print && job->alarm_upto == 0) {
            apps_task_launch_refused(job->why);  /* muse_apps_launch's (the launcher's pick): its hold ends */
        }
        if (job->alarm_upto != 0) {  /* the alarms that fired for it are given up on: the store has no such app, or it can't be loaded now */
            apps_task_alarm_launch_result(job->alarm_upto, apps_store_has(job->id) ? APPS_ALARM_LAUNCH_FAILED : APPS_ALARM_LAUNCH_MISSING);
        }
    }
    apps_port_free(job);
}

/* A launch job for id, or NULL when there is no memory for it. */
static job_t *new_launch(const char *id, bool front, bool print) {
    job_t *job = apps_port_ctl_alloc(sizeof *job);
    if (job != NULL) {
        memset(job, 0, sizeof *job);
        snprintf(job->id, sizeof job->id, "%s", id);
        job->front = front;
        job->print = print;
    }
    return job;
}

static void launch(const char *args) {
    const char *at = args;
    word_t id_w = next_word(&at), more = next_word(&at);
    if (id_w.n == 0 || more.n > 0) {
        fail("launch", NULL, NULL, "usage: app.launch <id>");
        return;
    }
    char id[APPS_ID_MAX + 1];
    if (!take_id("launch", id_w, NULL, id)) {
        return;
    }
    job_t *job = new_launch(id, true, true);
    if (job == NULL) {
        fail("launch", id, NULL, "out of memory: no room for the launch");
    } else if (!apps_io_submit(launch_job, job)) {
        apps_port_free(job);
        fail("launch", id, NULL, APPS_IO_REFUSED);
    }
}

/* Queues the launch of id (by id, nothing printed), for an app's alarms when upto is not 0. */
static bool queue_launch(const char *id, bool front, uint32_t upto) {
    if (id == NULL || !apps_id_valid(id)) {
        ESP_LOGW(TAG, "launch: not an app id");
        return false;
    }
    job_t *job = new_launch(id, front, false);
    if (job == NULL) {
        ESP_LOGW(TAG, "launch %s: out of memory: no room for the launch", id);
        return false;
    }
    job->alarm_upto = upto;
    if (!apps_io_submit(launch_job, job)) {  /* it says why, in one log line */
        apps_port_free(job);
        return false;
    }
    return true;
}

bool muse_apps_launch(const char *id, bool front) {
    return queue_launch(id, front, 0);
}

bool muse_apps_launch_alarm(const char *id, uint32_t upto) {
    return upto != 0 && queue_launch(id, true, upto);
}

/* ---- Link's app.install (Task 22) ---- */

static _Atomic(const muse_apps_vm_ops_t *) s_vm_ops;  /* the VM's files (main/apps_link.c), or NULL */

/* An install from the VM: what the job needs, in PSRAM. */
typedef struct {
    char id[APPS_ID_MAX + 1];
    bool run;
    const muse_apps_vm_ops_t *vm;
    muse_apps_done_cb done;
    void *ctx;
} vm_job_t;

void muse_apps_set_vm_ops(const muse_apps_vm_ops_t *ops) {
    atomic_store(&s_vm_ops, ops);
}

const muse_apps_vm_ops_t *muse_apps_vm_ops(void) {
    return atomic_load(&s_vm_ops);
}

bool muse_apps_id_valid(const char *id, char *err, size_t err_len) {
    const char *text = id != NULL ? id : "";
    if (apps_id_valid(text)) {
        return true;
    }
    char shown[APPS_SHOWN_MAX + 4];
    apps_text_shown(text, strlen(text), APPS_SHOWN_MAX, shown);
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, APPS_MSG_BAD_ID, shown);
    }
    return false;
}

/* The install, then the hold let go, then the result to its caller (so an install it asks for once it has read the result isn't
 * busy). */
static void vm_install_job(void *arg) {
    vm_job_t *job = arg;
    cJSON *r = apps_install_from_vm(job->id, job->run, job->vm, &INSTALL_OPS);
    apps_install_end();
    job->done(job->ctx, r);
    apps_port_free(job);
}

bool muse_apps_install(const char *id, bool run, muse_apps_done_cb done, void *ctx, const char **code, const char **err) {
    const char *unused;
    code = code != NULL ? code : &unused;
    err = err != NULL ? err : &unused;
    const muse_apps_vm_ops_t *vm = atomic_load(&s_vm_ops);
    if (id == NULL || !apps_id_valid(id) || done == NULL) {
        *code = APPS_ERR_INVALID_PARAMS;
        *err = done == NULL ? "no callback for the install's result" : "app id must match ^[a-z][a-z0-9_]{1,23}$";
        return false;
    }
    if (vm == NULL || vm->read == NULL) {
        *code = APPS_ERR_UNAVAILABLE;
        *err = "the gadget can't read files on the VM";
        return false;
    }
    if (!apps_install_try_begin()) {
        *code = APPS_ERR_BUSY;
        *err = APPS_INSTALL_BUSY;
        return false;
    }
    vm_job_t *job = apps_port_ctl_alloc(sizeof *job);
    if (job == NULL) {
        apps_install_end();
        *code = APPS_ERR_OUT_OF_MEMORY;
        *err = "out of memory: no room for the install";
        return false;
    }
    memset(job, 0, sizeof *job);
    snprintf(job->id, sizeof job->id, "%s", id);
    job->run = run;
    job->vm = vm;
    job->done = done;
    job->ctx = ctx;
    if (!apps_io_submit(vm_install_job, job)) {  /* it says why, in one log line */
        apps_port_free(job);
        apps_install_end();
        *code = APPS_ERR_OUT_OF_MEMORY;
        *err = APPS_IO_REFUSED;
        return false;
    }
    return true;
}

static bool no_args(const char *op, const char *args) {
    const char *at = args;
    if (next_word(&at).n == 0) {
        return true;
    }
    fail(op, NULL, NULL, "usage: app.%s", op);
    return false;
}

static void stop(const char *args) {
    if (!no_args("stop", args)) {
        return;
    }
    char err[128];
    if (apps_task_stop(err, sizeof err)) {
        printf("@app {\"op\":\"stop\",\"ok\":true}\n");
        apps_port_console_flush();
    } else {
        fail("stop", NULL, NULL, "%s", err);
    }
}

static void status(const char *args) {
    if (!no_args("status", args)) {
        return;
    }
    apps_status_t *st = apps_port_ctl_alloc(sizeof *st);  /* several KB: never on a stack (X12) */
    if (st == NULL) {
        fail("status", NULL, NULL, "out of memory: no room for the status");
        return;
    }
    apps_task_status(st);
    cJSON *r = apps_install_status(st);
    apps_port_free(st);
    print_result("status", NULL, r);
    cJSON_Delete(r);
}

/* The store's apps, most recent first, each with its manifest's version (apps_store_manifest, D26), and where the store keeps them,
 * with the store's hint when it has one (apps_store_hint: in RAM mode). */
typedef struct {
    char ids[APPS_STORE_APPS_MAX][APPS_ID_MAX + 1];
    char names[APPS_STORE_APPS_MAX][25];
    apps_manifest_t m;
} list_t;

static void list_job(void *arg) {
    (void)arg;
    list_t *l = apps_port_ctl_alloc(sizeof *l);  /* a few KB: never on the worker's stack */
    int n = l != NULL ? apps_store_list(l->ids, l->names, APPS_STORE_APPS_MAX) : 0;
    const char *hint = apps_store_hint();
    cJSON *r = l != NULL ? cJSON_CreateObject() : NULL;
    bool ok = r != NULL && cJSON_AddStringToObject(r, "storage", apps_store_storage()) != NULL &&
              (hint == NULL || cJSON_AddStringToObject(r, "hint", hint) != NULL);
    cJSON *apps = ok ? cJSON_AddArrayToObject(r, "apps") : NULL;
    ok = apps != NULL;
    for (int i = 0; ok && i < n; i++) {
        cJSON *a = cJSON_CreateObject();
        if (a == NULL || !cJSON_AddItemToArray(apps, a)) {
            cJSON_Delete(a);
            ok = false;
            break;
        }
        bool known = apps_store_manifest(l->ids[i], &l->m);
        ok = cJSON_AddStringToObject(a, "id", l->ids[i]) != NULL && cJSON_AddStringToObject(a, "name", l->names[i]) != NULL &&
             cJSON_AddStringToObject(a, "version", known ? l->m.version : "") != NULL;
        apps_manifest_clear(&l->m, apps_port_free);
    }
    print_result("list", NULL, ok ? r : NULL);
    cJSON_Delete(r);
    apps_port_free(l);
}

static void list(const char *args) {
    if (no_args("list", args) && !apps_io_submit(list_job, NULL)) {
        fail("list", NULL, NULL, APPS_IO_REFUSED);
    }
}

static void send(const char *args) {
    const char *at = args;
    word_t id_w = next_word(&at), event_w = next_word(&at);
    const char *data = rest(at);
    if (event_w.n == 0) {
        fail("send", NULL, NULL, "usage: app.send <id> <event> [json]");
        return;
    }
    char id[APPS_ID_MAX + 1];
    if (!take_id("send", id_w, NULL, id)) {
        return;
    }
    char *event = apps_port_ctl_alloc(event_w.n + 1);
    char *err = event != NULL ? apps_port_ctl_alloc(ERR_MAX) : NULL;
    if (err == NULL) {
        apps_port_free(event);
        fail("send", id, NULL, "out of memory: no room for the message");
        return;
    }
    memcpy(event, event_w.p, event_w.n);
    event[event_w.n] = '\0';
    char *reply = apps_task_message(id, event, data[0] != '\0' ? data : NULL, false, APPS_TASK_WAIT_MS, err, ERR_MAX);
    size_t len = reply != NULL ? strlen(reply) : 0;
    if (reply == NULL) {
        fail("send", id, NULL, "%s", err);
    } else if (len > APPS_RESULT_MAX) {
        fail("send", id, NULL, "the reply is %u bytes: the console shows at most %d", (unsigned)len, APPS_RESULT_MAX);
    } else {
        char shown[APPS_SHOWN_MAX + 4];
        apps_text_shown(event_w.p, event_w.n, APPS_SHOWN_MAX, shown);
        cJSON *r = cJSON_CreateObject();
        bool ok = r != NULL && cJSON_AddStringToObject(r, "id", id) != NULL &&
                  cJSON_AddStringToObject(r, "event", shown) != NULL && cJSON_AddRawToObject(r, "reply", reply) != NULL;
        print_result("send", id, ok ? r : NULL);
        cJSON_Delete(r);
    }
    apps_port_free(reply);
    apps_port_free(err);
    apps_port_free(event);
}

/* ---- app.tap and app.drag: Muse's touch, for board tests without a Muse turn (muse_apps_touch) ---- */

/* A coordinate or ms: digits only, at most 6 of them (the touch checks the ranges). */
static bool take_number(word_t w, int *out) {
    if (w.n == 0 || w.n > 6) {
        return false;
    }
    int v = 0;
    for (size_t i = 0; i < w.n; i++) {
        if (w.p[i] < '0' || w.p[i] > '9') {
            return false;
        }
        v = v * 10 + (w.p[i] - '0');
    }
    *out = v;
    return true;
}

/* A touch's context, from the line to its done: which it was, and of what app. */
typedef struct {
    bool drag;
    char id[APPS_ID_MAX + 1];
} touch_ctx_t;

/* "@app.err {"op","id","code","message"}": a touch's failure, with the code app.control would give. */
static void touch_failed(const touch_ctx_t *t, const char *code, const char *message) {
    const char *op = t->drag ? "drag" : "tap";
    cJSON *r = cJSON_CreateObject();
    bool ok = r != NULL && cJSON_AddStringToObject(r, "id", t->id) != NULL && cJSON_AddStringToObject(r, "code", code) != NULL &&
              cJSON_AddStringToObject(r, "message", message) != NULL;
    print_reply("@app.err ", op, ok ? r : NULL);
    cJSON_Delete(r);
}

/* The touch's done, on the I/O worker: its payload as "@app {"op":"tap"|"drag",...}", or its failure. */
static void touch_done(void *ctx, cJSON *r) {
    touch_ctx_t *t = ctx;
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(r, "error");
    if (r == NULL) {
        fail(t->drag ? "drag" : "tap", t->id, NULL, "out of memory: no room for the result");
    } else if (error != NULL) {
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(error, "code"));
        const char *message = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(error, "message"));
        touch_failed(t, code != NULL ? code : "unavailable", message != NULL ? message : "");
    } else {
        print_result(t->drag ? "drag" : "tap", t->id, cJSON_GetObjectItemCaseSensitive(r, "payload"));
    }
    cJSON_Delete(r);
    apps_port_free(t);
}

/* app.tap <id> <x> <y> [ms] and app.drag <id> <x1> <y1> <x2> <y2> <ms>. */
static void touch(const char *args, bool drag) {
    const char *op = drag ? "drag" : "tap";
    const char *at = args;
    word_t id_w = next_word(&at);
    muse_apps_at_t a = {.x2 = -1, .y2 = -1, .ms = MUSE_APPS_TOUCH_TAP_MS};
    bool words = id_w.n > 0 && take_number(next_word(&at), &a.x) && take_number(next_word(&at), &a.y);
    if (words && drag) {
        words = take_number(next_word(&at), &a.x2) && take_number(next_word(&at), &a.y2) && take_number(next_word(&at), &a.ms);
    } else if (words) {
        word_t ms = next_word(&at);
        words = ms.n == 0 || take_number(ms, &a.ms);
    }
    if (!words || next_word(&at).n > 0) {
        fail(op, NULL, NULL, drag ? "usage: app.drag <id> <x1> <y1> <x2> <y2> <ms>" : "usage: app.tap <id> <x> <y> [ms]");
        return;
    }
    char id[APPS_ID_MAX + 1];
    if (!take_id(op, id_w, NULL, id)) {
        return;
    }
    touch_ctx_t *t = apps_port_ctl_alloc(sizeof *t);
    if (t == NULL) {
        fail(op, id, NULL, "out of memory: no room for the touch");
        return;
    }
    t->drag = drag;
    snprintf(t->id, sizeof t->id, "%s", id);
    const char *code = APPS_ERR_OUT_OF_MEMORY, *err = "failed to queue the touch";
    if (!muse_apps_touch(t->id, drag, &a, touch_done, t, &code, &err)) {
        touch_failed(t, code, err);
        apps_port_free(t);
    }
}

void muse_apps_console_tick(int64_t now_ms) {
    SemaphoreHandle_t lock = atomic_load(&s_stage_lock);
    if (lock == NULL || xSemaphoreTake(lock, 0) != pdTRUE) {
        return;  /* no stage was ever made, or the console is at it: next round */
    }
    if (s_stage != NULL && now_ms - s_stage_at >= MUSE_APPS_STAGE_IDLE_MS) {
        ESP_LOGW(TAG, "console: the files put for %s had no commit for %d minutes: freed", s_stage->id,
                 MUSE_APPS_STAGE_IDLE_MS / 60000);
        stage_free(s_stage);
        s_stage = NULL;
    }
    xSemaphoreGive(lock);
}

cJSON *muse_apps_health(void) {
    char id[APPS_ID_MAX + 1];
    apps_state_t state;
    uint32_t mem_kb, peak_kb;
    apps_task_brief(id, sizeof id, &state, &mem_kb, &peak_kb);
    bool resident = id[0] != '\0';  /* loaded: running, or stuck in a call */
    apps_storage_t mode = apps_store_mode();
    cJSON *h = cJSON_CreateObject();
    bool ok = h != NULL &&
              (resident ? cJSON_AddStringToObject(h, "resident", id) != NULL : cJSON_AddNullToObject(h, "resident") != NULL) &&
              cJSON_AddStringToObject(h, "state", apps_state_name(state)) != NULL &&
              cJSON_AddNumberToObject(h, "lua_kb", mem_kb) != NULL && cJSON_AddNumberToObject(h, "peak_kb", peak_kb) != NULL &&
              cJSON_AddStringToObject(h, "storage", apps_storage_name(mode)) != NULL &&
              cJSON_AddNumberToObject(h, "storage_free_kb", apps_store_free_kb()) != NULL;
    if (!ok) {
        cJSON_Delete(h);
        return NULL;
    }
    return h;
}

#if CONFIG_MUSE_BENCH
/* The bench's '>apply poll on|off' (muse_lua_apps.h): true for a line that starts "apply", which it answers. */
static bool bench_command(const char *line) {
    if (strncmp(line, "apply", 5) != 0 || (line[5] != '\0' && line[5] != ' ')) {
        return false;
    }
    bool on = strcmp(line, "apply poll on") == 0, off = strcmp(line, "apply poll off") == 0;
    if (on || off) {
        muse_apps_bench_poll(on);
        printf("@apply poll %s\n", on ? "on" : "off");
    } else {
        printf("@apply.error usage: apply poll on|off\n");
    }
    apps_port_console_flush();
    return true;
}
#endif

bool muse_apps_console(const char *line) {
#if CONFIG_MUSE_BENCH
    if (line != NULL && bench_command(line)) {
        return true;
    }
#endif
    if (line == NULL || strncmp(line, "app.", 4) != 0) {
        return false;
    }
    const char *args = line + 4;
    word_t cmd = {args, strcspn(args, " ")};
    args += cmd.n;
    if (is(cmd, "put")) {
        put(args);
    } else if (is(cmd, "commit")) {
        commit(args);
    } else if (is(cmd, "launch")) {
        launch(args);
    } else if (is(cmd, "stop")) {
        stop(args);
    } else if (is(cmd, "status")) {
        status(args);
    } else if (is(cmd, "list")) {
        list(args);
    } else if (is(cmd, "send")) {
        send(args);
    } else if (is(cmd, "tap")) {
        touch(args, false);
    } else if (is(cmd, "drag")) {
        touch(args, true);
    } else {
        char shown[APPS_SHOWN_MAX + 4];
        apps_text_shown(cmd.p, cmd.n, APPS_SHOWN_MAX, shown);
        fail(shown, NULL, NULL,
             "unknown command app.%s (app.put, app.commit, app.launch, app.stop, app.status, app.list, app.send, app.tap, app.drag)",
             shown);
    }
    return true;
}
