/*
 * npu.c — object detection: a thread that runs pipeline frames through the neural accelerator and decides what to
 * do with what was found. The model, frame input and output parsing are the board's (hal/hal_npu.h), boxes in
 * frame fractions come here.
 *
 * One accelerator, one model for both pipelines: the thread serves them in turn, each no more often than rate times a second.
 * Each has its own state: npu_json(f, src) in /tmp/vrec.json ("npu" — main, "npu_gun" — gun), events
 * vrec_person_event/seen(src), boxes osd_boxes(src) and zones_boxes(src). Log: "detect: N, class score@…" /
 * "detect (gun): …" when objects appear and "detect: gone" after HOLD_SEC without them.
 *
 * Threshold with hysteresis: the network is called with threshold thr − HYST; while there are no people, boxes below thr are dropped (appearance —
 * by thr), while there are, they are held by lower boxes too (near the threshold 0.50 a person's confidence jumps 0.45–0.55, and without
 * hysteresis "person / gone" went several times a minute). Photo on appearance (npu_photo) — only if there were no people
 * for PHOTO_REARM s: a person who vanished for a few seconds does not give a new photo.
 *
 * The appearance frame is last_frame[src]. On request (file snaps[].req, that is what GET /cgi-bin/api/npu/frame does), after
 * the next run the boxes and frame are written and the request is deleted. Frames are NV12, sensor picture only, size in "w", "h".
 *
 * gun can be turned off on the fly (short of memory): npu_drop(1) releases its input before the pipeline stops.
 */
#define LOG_TAG "vrec"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_npu.h"

#define NSRC 2
#define FRAME_STILL 0.5         /* s after the head stops until the frame for the mask editor (like MASK_MOVE_GRACE) */
#define HOLD_SEC 3.0            /* "gone" — this many seconds in a row without people */
#define HYST 0.15f              /* hysteresis: to appear — score >= threshold, to stay — >= threshold − HYST */
#define HYST_MIN 0.20f          /* the lower hold threshold is not below this */
#define HYST_IOU 0.3f           /* a box below the threshold is held if it overlaps this much with a box of the previous run */
#define PHOTO_REARM 30.0        /* photo on appearance — only if there were no people for this many seconds */
#define NO_FRAMES_LOG 10.0      /* no frames — log once in this many seconds */
#define MAX_FAILS 5             /* run failures in a row: beyond this the accelerator is considered not working */

static const char *const src_name[NSRC] = { "main", "gun" };
static const char *const log_tag[NSRC] = { "", " (gun)" };
/* Frame of the last appearance of objects — for checking. */
static const char *const last_frame[NSRC] = { "/tmp/npu_last.nv12", "/tmp/npu_last_gun.nv12" };
/* Frame request (HTTP API, file req): after a run of source k — boxes and frame. still — a frame for the mask editor
 * (npu/frame?still=1): only one taken when the head has already stood for FRAME_STILL s — otherwise it shows the scene of the move (video lags
 * behind the step counter, as with masks in osd.c), while the mask would be tied to the position after the move; if it is not such a frame, the request waits for the next
 * run (the API waits for a frame up to 3 s). Own files: a regular request (live view, zones) at the same time would not hand it a mid-move frame. */
static const struct snap { int k, still; const char *req, *frame, *boxes; } snaps[] = {
    { 0, 0, "/tmp/vrec.npu_snap", "/tmp/npu_frame.nv12", "/tmp/npu_frame.json" },
    { 1, 0, "/tmp/vrec.npu_snap_gun", "/tmp/npu_frame_gun.nv12", "/tmp/npu_frame_gun.json" },
    { 0, 1, "/tmp/vrec.npu_snap_still", "/tmp/npu_frame_still.nv12", "/tmp/npu_frame_still.json" },
};

static struct {
    int rate;
    char model[sizeof(cfg.npu_model)], classes[sizeof(cfg.npu_classes)];
} c;
static unsigned char cls_on[HAL_NPU_MAX_CLASS]; /* npu_classes; not needed for a single-class model */
static int cls_filter;
static pthread_t th;
static int th_on;
static volatile int stop;
static volatile int th_running;         /* the thread is still in the loop: npu_drop waits for its answer */

struct src {
    struct pipe *p;                     /* NULL — we do not search on this pipeline */
    float thr;
    /* NPU thread only */
    int open, present;
    int seen_once;                      /* there have been people already (for PHOTO_REARM) */
    int held_n;                         /* last non-empty boxes — for hysteresis */
    struct hal_npu_box held[HAL_NPU_MAX_BOX];
    double next, no_frames;
    int fails;
    volatile int drop_req, dropped;     /* npu_drop: release the input */
    /* under mtx — for npu_json */
    const char *state;                  /* off, starting, running, error */
    char error[192];
    unsigned long runs, events;         /* events — how many times people appeared */
    double infer_ms, post_ms;           /* average over recent runs (exponential) */
    double last_run, last_seen;         /* time of the last run and the last person, now_sec() */
    int w, h;                           /* run frame */
    int n;
    struct hal_npu_box boxes[HAL_NPU_MAX_BOX];
};

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static struct src S[NSRC] = { { .state = "off" }, { .state = "off" } };
static struct hal_npu_info M;           /* under mtx; classes = 0 — model not loaded */
static char (*labels)[HAL_NPU_LABEL_LEN];   /* class names: we do not call the HAL from another thread */

/* Error of source k; k < 0 — general (model, accelerator): for all that are set. */
static void set_error(int k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_error(int k, const char *fmt, ...)
{
    char e[sizeof(S[0].error)];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(e, sizeof(e), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < NSRC; i++)
        if (i == k || (k < 0 && S[i].p)) {
            S[i].state = "error";
            S[i].n = 0;
            snprintf(S[i].error, sizeof(S[i].error), "%s", e);
        }
    pthread_mutex_unlock(&mtx);
    msg("npu%s: %s", k >= 0 ? log_tag[k] : "", e);
}

static void set_state(int k, const char *state)
{
    pthread_mutex_lock(&mtx);
    S[k].state = state;
    S[k].n = 0;
    pthread_mutex_unlock(&mtx);
}

/* Boxes for JSON: [x0, y0, x1, y1, score, "class"] in frame fractions. */
static void boxes_json(struct json *j, const struct hal_npu_box *b, int n)
{
    json_arr(j, "boxes");
    for (int i = 0; i < n; i++) {
        json_arr(j, NULL);
        json_num(j, NULL, b[i].x0, 3);
        json_num(j, NULL, b[i].y0, 3);
        json_num(j, NULL, b[i].x1, 3);
        json_num(j, NULL, b[i].y1, 3);
        json_num(j, NULL, b[i].score, 2);
        json_str_kv(j, NULL, labels[b[i].cls]);
        json_arr_end(j);
    }
    json_arr_end(j);
}

/* Run frame into a file. Via .tmp and rename: the reader will not see half of it. */
static void save_frame(int k, const char *path)
{
    char tmp[64];
    FILE *f;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (!(f = fopen(tmp, "wb")))
        return;
    if (hal_npu_frame(S[k].p, f)) {
        fclose(f);
        unlink(tmp);
        return;
    }
    file_commit(f, tmp, path);
}

/* Answer to frame request sp: boxes first, then the frame (the API waits for the frame to appear). */
static void snapshot(const struct snap *sp, const struct hal_npu_result *r)
{
    struct json j;
    char tmp[64];
    FILE *f;

    unlink(sp->req);
    snprintf(tmp, sizeof(tmp), "%s.tmp", sp->boxes);
    if (!(f = fopen(tmp, "w")))
        return;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_str_kv(&j, "src", src_name[sp->k]);
    json_num(&j, "time", now_sec(), 2);
    json_num(&j, "thr", S[sp->k].thr, 2);
    json_int(&j, "w", r->w);
    json_int(&j, "h", r->h);
    boxes_json(&j, r->box, r->n);
    json_end(&j);
    fputc('\n', f);
    if (file_commit(f, tmp, sp->boxes) == 0)
        save_frame(sp->k, sp->frame);
}

/* t0 — before the run: the frame was taken no earlier. */
static void snapshots(int k, const struct hal_npu_result *r, double t0)
{
    for (unsigned q = 0; q < sizeof(snaps) / sizeof(snaps[0]); q++) {
        double still;

        if (snaps[q].k != k || access(snaps[q].req, F_OK))
            continue;
        still = snaps[q].still ? ptz_still_since() : 0;
        if (still >= 0 && t0 >= still + FRAME_STILL)
            snapshot(&snaps[q], r);
    }
}

/* Box b overlaps one of the last non-empty boxes (a skipped run does not break the chain). */
static int near_prev(const struct src *s, const struct hal_npu_box *b)
{
    for (int i = 0; i < s->held_n; i++) {
        const struct hal_npu_box *p = &s->held[i];
        float ix = (b->x1 < p->x1 ? b->x1 : p->x1) - (b->x0 > p->x0 ? b->x0 : p->x0);
        float iy = (b->y1 < p->y1 ? b->y1 : p->y1) - (b->y0 > p->y0 ? b->y0 : p->y0);
        float in = ix > 0 && iy > 0 ? ix * iy : 0;
        float un = (b->x1 - b->x0) * (b->y1 - b->y0) + (p->x1 - p->x0) * (p->y1 - p->y0) - in;

        if (un > 0 && in / un >= HYST_IOU)
            return 1;
    }
    return 0;
}

/* Appearance — by the threshold only. A box below the threshold is held if there are people and it is in the same place as a box of the last
 * run with people: a false 0.3–0.5 box elsewhere in the frame does not hold a person. */
static void hysteresis(struct src *s, struct hal_npu_result *r)
{
    int m = 0;

    for (int i = 0; i < r->n; i++)
        if (r->box[i].score >= s->thr || (s->present && near_prev(s, &r->box[i])))
            r->box[m++] = r->box[i];
    r->n = m;
    if (m) {
        memcpy(s->held, r->box, m * sizeof(r->box[0]));
        s->held_n = m;
    }
}

/* Result of a run of source k: state, boxes on video, events, log. */
static void result(int k, const struct hal_npu_result *r)
{
    struct src *s = &S[k];
    float fr[HAL_NPU_MAX_BOX][4];
    double t = now_sec(), quiet = s->seen_once ? t - s->last_seen : 1e9;    /* how long there were no people */
    int n = r->n;

    pthread_mutex_lock(&mtx);
    s->runs++;
    s->infer_ms = s->runs == 1 ? r->infer_ms : s->infer_ms * 0.9 + r->infer_ms * 0.1;
    s->post_ms = s->runs == 1 ? r->post_ms : s->post_ms * 0.9 + r->post_ms * 0.1;
    s->last_run = t;
    s->w = r->w;
    s->h = r->h;
    s->n = n;
    memcpy(s->boxes, r->box, n * sizeof(r->box[0]));
    if (n)
        s->last_seen = t;
    if (n && !s->present)
        s->events++;
    pthread_mutex_unlock(&mtx);

    for (int i = 0; i < n; i++) {
        fr[i][0] = r->box[i].x0;
        fr[i][1] = r->box[i].y0;
        fr[i][2] = r->box[i].x1;
        fr[i][3] = r->box[i].y1;
    }
    osd_boxes(k, (const float (*)[4])fr, n);
    zones_boxes(k, (const float (*)[4])fr, n);
    if (n)
        vrec_person_seen(k);
    if (n && !s->present) {
        char line[240];
        int len = 0;

        s->present = 1;
        save_frame(k, last_frame[k]);
        for (int i = 0; i < n && i < 4; i++)
            len += snprintf(line + len, sizeof(line) - len, " %s %.2f@%.2f,%.2f,%.2f,%.2f", labels[r->box[i].cls],
                            r->box[i].score, fr[i][0], fr[i][1], fr[i][2], fr[i][3]);
        s->seen_once = 1;
        if (quiet < PHOTO_REARM) {
            msg("detect%s: %d,%s (again after %.0f s, no photo)", log_tag[k], n, line, quiet);
        } else {
            msg("detect%s: %d,%s", log_tag[k], n, line);
            vrec_person_event(k);
        }
    } else if (!n && s->present && t - s->last_seen >= HOLD_SEC) {
        s->present = 0;
        msg("detect%s: gone", log_tag[k]);
    }
}

/* npu_classes ("person,car,dog") → cls_on. A single-class model has no filter. 0 — there is at least one class. */
static int classes_parse(int classes)
{
    char buf[sizeof(c.classes)], *t, *save = NULL;
    int any = 0;

    memset(cls_on, 0, sizeof(cls_on));
    cls_filter = classes > 1;
    if (!cls_filter)
        return 0;
    snprintf(buf, sizeof(buf), "%s", c.classes[0] ? c.classes : "person");
    for (t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        int k;

        while (*t == ' ')
            t++;
        for (k = 0; k < classes && strcmp(t, labels[k]); k++)
            ;
        if (k == classes) {
            msg("npu: class '%s' is not in this model (%d classes), ignored", t, classes);
            continue;
        }
        cls_on[k] = 1;
        any = 1;
    }
    return any ? 0 : -1;
}

static int model_up(void)
{
    struct hal_npu_info i;
    double t = now_sec();

    if (hal_npu_init(c.model)) {
        set_error(-1, "model %s: cannot be loaded, see the log", c.model);
        return -1;
    }
    if (hal_npu_info(&i) || i.classes < 1 || i.classes > HAL_NPU_MAX_CLASS) {
        set_error(-1, "model %s: bad number of classes", c.model);
        return -1;
    }
    for (int k = 0; k < i.classes; k++)
        snprintf(labels[k], sizeof(labels[k]), "%s", hal_npu_label(k, (char[HAL_NPU_LABEL_LEN]){ 0 }, HAL_NPU_LABEL_LEN));
    if (classes_parse(i.classes)) {
        set_error(-1, "npu_classes '%s': no class of this model", c.classes);
        return -1;
    }
    pthread_mutex_lock(&mtx);
    M = i;
    pthread_mutex_unlock(&mtx);
    msg("npu: model %s loaded in %.0f ms: %s, input %dx%d, %d classes%s%s", c.model, (now_sec() - t) * 1000, i.kind,
        i.w, i.h, i.classes, cls_filter ? ", used: " : "", cls_filter ? c.classes : "");
    return 0;
}

static void src_close(int k)
{
    struct src *s = &S[k];

    if (s->open)
        hal_npu_close(s->p);
    s->open = 0;
    s->present = 0;
    s->held_n = 0;
    osd_boxes(k, NULL, 0);
}

/* One run of source k. -1 — the accelerator does not work. */
static int src_run(int k)
{
    struct src *s = &S[k];
    struct hal_npu_result r;
    float lo = s->thr - HYST < HYST_MIN ? HYST_MIN : s->thr - HYST;
    double t0 = now_sec();
    int rc = hal_npu_run(s->p, lo < s->thr ? lo : s->thr, cls_filter ? cls_on : NULL, &r);

    if (rc < 0)
        return ++s->fails < MAX_FAILS ? 0 : -1;
    if (rc == 0) {
        if (msg_due(&s->no_frames, NO_FRAMES_LOG))
            msg("npu%s: no frames", log_tag[k]);
        return 0;
    }
    s->fails = 0;
    hysteresis(s, &r);
    snapshots(k, &r, t0);
    result(k, &r);
    hal_npu_release(s->p);
    return 0;
}

static void *npu_thread(void *arg)
{
    double period = 1.0 / c.rate;

    (void)arg;
    if (model_up())
        goto out;
    /* Sources: each on its own — if gun did not come up, main works (and vice versa). */
    for (int k = 0; k < NSRC; k++) {
        struct src *s = &S[k];

        if (!s->p || s->drop_req)
            continue;
        if (hal_npu_open(s->p)) {
            set_error(k, "no input from the %s pipeline, see the log", src_name[k]);
            continue;
        }
        s->open = 1;
        set_state(k, "running");
        msg("npu%s: %d runs/s, threshold %.2f", log_tag[k], c.rate, s->thr);
    }

    while (!stop) {
        double wake = now_sec() + 0.1;      /* no less often: stop and drop_req are checked here */
        int live = 0;

        for (int k = 0; k < NSRC && !stop; k++) {
            struct src *s = &S[k];
            double t = now_sec();

            if (s->drop_req && !s->dropped) {   /* npu_drop: this pipeline is about to be stopped */
                if (s->open) {
                    src_close(k);
                    set_state(k, "off");
                    msg("npu%s: input released", log_tag[k]);
                }
                s->dropped = 1;
            }
            if (!s->open)
                continue;
            live = 1;
            if (t >= s->next) {
                s->next = s->next + period > t ? s->next + period : t + period;
                if (src_run(k)) {
                    set_error(-1, "inference failed %d times in a row", MAX_FAILS);
                    goto out;
                }
            }
            if (s->next < wake)
                wake = s->next;
        }
        if (!live)
            break;
        wake -= now_sec();
        if (wake > 0)
            usleep(wake * 1e6);
    }

out:
    for (int k = 0; k < NSRC; k++)
        src_close(k);
    hal_npu_deinit();
    pthread_mutex_lock(&mtx);
    for (int k = 0; k < NSRC; k++) {
        S[k].n = 0;
        if (strcmp(S[k].state, "error"))
            S[k].state = "off";
    }
    pthread_mutex_unlock(&mtx);
    th_running = 0;                         /* inputs are closed: npu_drop does not wait any more */
    return NULL;
}

int npu_start(const struct npu_cfg *cf)
{
    if (th_on)
        return 0;
    if (!labels && !(labels = calloc(HAL_NPU_MAX_CLASS, sizeof(*labels)))) {
        msg("npu: no memory");
        return -1;
    }
    c.rate = cf->rate > 0 ? cf->rate : 1;
    snprintf(c.model, sizeof(c.model), "%s", cf->model);
    snprintf(c.classes, sizeof(c.classes), "%s", cf->classes);
    stop = 0;
    pthread_mutex_lock(&mtx);
    for (int k = 0; k < NSRC; k++) {
        S[k].p = cf->pipe[k];
        S[k].thr = cf->thr_pct[k] / 100.0f;
        S[k].state = S[k].p ? "starting" : "off";
    }
    pthread_mutex_unlock(&mtx);
    th_running = 1;
    if (pthread_create(&th, NULL, npu_thread, NULL)) {
        th_running = 0;
        set_error(-1, "pthread_create failed");
        return -1;
    }
    th_on = 1;
    return 0;
}

void npu_stop(void)
{
    if (!th_on)
        return;
    stop = 1;
    pthread_join(th, NULL);
    th_on = 0;
}

/* Release the input of source src before its pipeline stops (gun is turned off on the fly). Waits for the NPU thread — it
 * checks the request between runs — no longer than 3 s. */
void npu_drop(int src)
{
    if (src < 0 || src >= NSRC)
        return;
    S[src].drop_req = 1;
    for (int i = 0; i < 300 && th_on && th_running && !S[src].dropped; i++)
        usleep(10000);
}

/* Object for /tmp/vrec.json. "persons" — found objects of the npu_classes classes (for a people model, people). */
void npu_json(FILE *f, int src)
{
    const struct src *s = &S[src < 0 || src >= NSRC ? 0 : src];
    struct json j;
    char buf[32];

    pthread_mutex_lock(&mtx);
    json_open(&j, f);
    json_obj(&j, NULL);
    json_str_kv(&j, "state", s->state);
    json_str_kv(&j, "error", s->error);
    json_uint(&j, "runs", s->runs);
    json_num(&j, "infer_ms", s->infer_ms, 1);
    json_num(&j, "post_ms", s->post_ms, 1);
    json_uint(&j, "events", s->events);
    json_num(&j, "last_run", s->last_run, 2);
    json_num(&j, "last_seen", s->last_seen, 2);
    json_str_kv(&j, "model", M.classes ? M.kind : "");
    snprintf(buf, sizeof(buf), "%dx%d", M.w, M.h);
    json_str_kv(&j, "input", buf);
    snprintf(buf, sizeof(buf), "%dx%d", s->w, s->h);
    json_str_kv(&j, "frame", buf);
    json_int(&j, "classes", M.classes);
    json_int(&j, "persons", s->n);
    boxes_json(&j, s->boxes, s->n);
    json_end(&j);
    pthread_mutex_unlock(&mtx);
}
