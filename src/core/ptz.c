/*
 * PTZ: head pan and tilt. Motors are hal_ptz.h, only the logic is here.
 *
 * The HAL is called by the single PTZ thread, so it has no locking of its own.
 *
 * Position is in steps from the mechanical end stop: pan 0 — left, tilt 0 — bottom. No limit switches: at start there is homing —
 * a move into the end stop with a margin (steps are counted even while the motor stands at the stop), then a move out to home. The position
 * is kept in /tmp/vrec.ptz.pos: after a vrec restart (the motor driver was not reset) there is no homing.
 * Before each move the file is marked "moving": the process died during a move (kill -9, OOM, watchdog 5.23) — the position
 * is unknown, homing at start. The last position where an axis stopped is also written to the SD card (pc.last): after
 * homing (reboot, death during a move) the head goes there. Home after homing: the "boot" preset slot, otherwise
 * the last position from the SD card, otherwise the middle.
 * This is the only homing, at start: there is no "home" command. The motors cause interference on MIPI, frames are lost during a move. On V851SE
 * at 25 fps capture after homing did not recover until a restart (2 out of 2, at 15 fps — 0 out of 2, 2026-11-18), so
 * there 25 fps waits for homing to end (ptz_homing); on ST426 it recovers by itself as soon as the motor stops (2026-12-26).
 *
 * Backlash (pc.pan_backlash, pc.tilt_backlash, 0 — ignore): after a change of direction the motor first takes up the slack while the head stands still.
 * The position here is the head position, and the HAL counter is the motor's: counter = pos − gap, where gap is how many steps in "+"
 * the motor will go idle. ax_start adds the extra steps. The reference is approaching from the left and from below, as after
 * homing; at the end stop pos equals the backlash.
 *
 * Command: a line in /tmp/vrec.ptz (write to a temporary file and rename), the thread checks the file every 20 ms:
 *   goto <pan> <tilt>      absolute position in steps, -1 — do not touch the axis
 *   step <dpan> <dtilt>    relative to the target
 *   move <pan> <tilt>      -1 / 0 / 1: move to the edge until stop comes (0 — do not touch the axis)
 *   stop                   stop both axes
 * State is JSON in /tmp/vrec.ptz.json on every change and every 200 ms during a move.
 *
 * Presets are kept by the HTTP API in the file pc.presets (lines "<slot> <pan> <tilt> <zoom> <name>" and "boot <slot>").
 * Here it is read only after homing: if there is "boot N" and slot N, go there instead of the middle.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/ipcam.h"
#include "hal/hal_ptz.h"

#ifndef PTZ_TEST
#define PTZ_CMD "/tmp/vrec.ptz"
#define PTZ_JSON "/tmp/vrec.ptz.json"
#define PTZ_POS "/tmp/vrec.ptz.pos"
#else                                   /* tests/ptz_test.c: files are in the current directory */
#define PTZ_CMD "ptz.cmd"
#define PTZ_JSON "ptz.json"
#define PTZ_POS "ptz.pos"
#endif
#define POLL_US 20000
#define HOME_EXTRA_PCT 15               /* margin of the move into the end stop during homing */
#define MARGIN 3                        /* software limit — stop this many steps short of the end stop */

enum { PAN, TILT };
static const char *const ax_name[2] = { "pan", "tilt" };

static struct ptz_cfg pc;
struct axis {
    int max;                            /* full travel between end stops, steps */
    int pos;                            /* position while the axis is still; during a move — start of the move */
    int target;
    int busy, n, plus;                  /* a head move of n steps is in progress, plus — in the "+" direction */
    int done;                           /* motor steps done including backlash (during a move — by the HAL counter) */
    int play;                           /* backlash, steps */
    int gap;                            /* not yet taken up in "+": 0 — approached from "−", play — from "+"; during a move — as at its start */
    int slack;                          /* idle steps at the start of this move */
};
static struct {
    struct axis ax[2];
    const char *state;                  /* off, homing, moving, idle, error */
    int homed, homing;                  /* homing: 1 — into the end stop, 2 — moving out to home */
    int lost;                           /* driver failure during a move: do not trust the position until homing (vrec restart) */
    char error[120];
} st = { .state = "off" };
static pthread_mutex_t st_mtx = PTHREAD_MUTEX_INITIALIZER;     /* st: written by the PTZ thread (which also prints the JSON itself), read by ptz_moving, ptz_homing, ptz_pos */
static pthread_t th;
static int th_on;
static volatile int quit;

static int clampi(int v, int a, int b) { return v < a ? a : v > b ? b : v; }

/* ---------- motors ---------- */

/* Wrapper for HAL calls: an error accumulates in hw_err and is checked at the end of the pass; hw_ops — whether there were any calls. */
static int hw_err, hw_ops;
static int hw(int rc)
{
    hw_ops++;
    if (rc < 0)
        hw_err = errno ? errno : EIO;
    return rc;
}

/* Motor steps done in the current move of axis i. */
static int ax_done(const struct axis *a, int i)
{
    int c, d;

    if (hw(hal_ptz_pos(i, &c)) < 0)
        return a->done;
    d = c - (a->pos - a->gap);
    if (!a->plus)
        d = -d;
    return d < 0 ? 0 : d > a->n + a->slack ? a->n + a->slack : d;
}

/* How many of done motor steps the head has travelled. */
static int ax_head(const struct axis *a, int done)
{
    return done > a->slack ? done - a->slack : 0;
}

/* ---------- axes ---------- */

static int lo(int i) { return st.ax[i].play + MARGIN; }    /* the end stop is at pos = play */
static int hi(int i) { return st.ax[i].max - MARGIN; }

/* Start of a move — wake the OSD thread (ptz_wait): masks with @ must get the margin at once, not a poll later (osd.c). */
static pthread_mutex_t ev_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ev_cv;
static pthread_once_t ev_once = PTHREAD_ONCE_INIT;
static unsigned ev_seq;

static void ev_init(void)               /* monotonic clock: setting the clock back does not stretch the OSD thread's sleep */
{
    pthread_condattr_t a;

    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&ev_cv, &a);
    pthread_condattr_destroy(&a);
}

static void move_event(void)
{
    pthread_once(&ev_once, ev_init);
    pthread_mutex_lock(&ev_mtx);
    ev_seq++;
    pthread_cond_broadcast(&ev_cv);
    pthread_mutex_unlock(&ev_mtx);
}

/* Snapshot for ptz_now: the PTZ thread holds st_mtx for the whole pass (driver calls, at the end of homing — reading from the SD card), while ptz_now is called
 * by the OSD thread and the /tmp/vrec.json writer under g_smtx — they cannot wait for a pass. The snapshot is stored at the end of a pass
 * (now_pub, under st_mtx) and lags st by no more than a pass. */
static pthread_mutex_t now_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct { int r, pan, tilt; double still_t; } now_snap = { -1, 0, 0, 0 };   /* still_t — when the head stopped */
static int ev_pend;                     /* ax_start in this pass: move_event after now_pub. PTZ thread only. */

static int ax_now(int i);

static void now_pub(void)
{
    int r = st.homing ? -2 : !st.homed || st.lost ? -1 :   /* an error with the head still does not spoil the position */
        (st.ax[PAN].busy ? 1 : 0) | (st.ax[TILT].busy ? 2 : 0);

    pthread_mutex_lock(&now_mtx);
    if (r == 0 && now_snap.r != 0)      /* stopped in this pass: end of a move or homing; the position became known */
        now_snap.still_t = now_sec();
    now_snap.r = r;
    now_snap.pan = ax_now(PAN);
    now_snap.tilt = ax_now(TILT);
    pthread_mutex_unlock(&now_mtx);
    if (ev_pend) {
        ev_pend = 0;
        move_event();
    }
}

int ptz_wait(unsigned *seq, long us)
{
    struct timespec ts;
    int woke;

    pthread_once(&ev_once, ev_init);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += us / 1000000;
    ts.tv_nsec += (us % 1000000) * 1000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&ev_mtx);
    while (*seq == ev_seq && pthread_cond_timedwait(&ev_cv, &ev_mtx, &ts) == 0)
        ;
    woke = *seq != ev_seq;
    *seq = ev_seq;
    pthread_mutex_unlock(&ev_mtx);
    return woke;
}

/* Start a head move of delta steps (without limits — the caller checks them). Under st_mtx. */
static void ax_start(int i, int delta)
{
    struct axis *a = &st.ax[i];

    ev_pend = 1;                        /* wake after now_pub: the woken OSD thread will see the move in the snapshot */
    a->busy = 1;
    a->n = abs(delta);
    a->plus = delta > 0;
    a->done = 0;
    a->slack = a->plus ? a->gap : a->play - a->gap;
    hw(hal_ptz_move(i, a->plus ? delta + a->slack : delta - a->slack));
}

/* Move finished or interrupted: position = start ± done. */
static void ax_finish(int i, int done)
{
    struct axis *a = &st.ax[i];

    a->pos += a->plus ? ax_head(a, done) : -ax_head(a, done);
    a->gap = clampi(a->plus ? a->gap - done : a->gap + done, 0, a->play);
    a->busy = 0;
    a->done = 0;
}

static int ax_now(int i)
{
    const struct axis *a = &st.ax[i];

    return a->busy ? a->pos + (a->plus ? 1 : -1) * ax_head(a, a->done) : a->pos;
}

/* Stop an axis during a move. Under st_mtx. */
static void ax_stop(int i)
{
    struct axis *a = &st.ax[i];

    if (!a->busy)
        return;
    hw(hal_ptz_stop(i));
    ax_finish(i, ax_done(a, i));
    a->target = a->pos;
}

/* ---------- state ---------- */

static int file_put(const char *path, const char *text, int do_sync)
{
    char tmp[160];
    int fd, n = strlen(text), rc = -1;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
        return -1;
    if (write(fd, text, n) == n && (!do_sync || fsync(fd) == 0))
        rc = 0;
    if (close(fd))
        rc = -1;
    if (rc == 0 && rename(tmp, path) == 0)
        return 0;
    unlink(tmp);
    return -1;
}

/* An axis stopped: position to /tmp (for a vrec restart) and to the SD card (for homing), if it changed. The SD card — with fsync,
 * which can take over a second: pos_save (under st_mtx) only prepares the line, last_flush writes it — already without the lock,
 * otherwise a pass (and commands, ptz_moving, ptz_pos) would wait for the card. Both only from the PTZ thread. */
static int last_saved[2] = { -1, -1 }, last_pend[2];
static char last_buf[64];
static void pos_save(void)
{
    char buf[64];

    if (st.lost) {                      /* the position is in doubt: vrec restart does homing; do not write to the SD card */
        file_put(PTZ_POS, "lost\n", 0);
        return;
    }
    snprintf(buf, sizeof(buf), "%d %d %d %d\n", st.ax[PAN].pos, st.ax[TILT].pos, st.ax[PAN].max, st.ax[TILT].max);
    if (st.ax[PAN].play || st.ax[TILT].play) {  /* from which side it was approached: without this the position is unknown after a restart */
        char b[96];

        snprintf(b, sizeof(b), "%.*s %d %d %d %d\n", (int)strcspn(buf, "\n"), buf, st.ax[PAN].gap, st.ax[TILT].gap,
                 st.ax[PAN].play, st.ax[TILT].play);
        file_put(PTZ_POS, b, 0);
    } else {
        file_put(PTZ_POS, buf, 0);
    }
    if (pc.last && (st.ax[PAN].pos != last_saved[PAN] || st.ax[TILT].pos != last_saved[TILT])) {
        memcpy(last_buf, buf, sizeof(last_buf));
        last_pend[PAN] = st.ax[PAN].pos;
        last_pend[TILT] = st.ax[TILT].pos;
    }
}

static void last_flush(void)
{
    if (!last_buf[0] || st.lost)        /* lost: the position is in doubt — do not write to the SD card (without st_mtx: only
                                         * this thread writes st.lost) */
        return;
    if (file_put(pc.last, last_buf, 1) == 0) {
        last_saved[PAN] = last_pend[PAN];
        last_saved[TILT] = last_pend[TILT];
    } else {
        msg("ptz: cannot write %s: %s", pc.last, strerror(errno));
    }
    last_buf[0] = '\0';
}

/* A move started: the position in /tmp becomes correct only when the axis stops. */
static void pos_moving(void)
{
    file_put(PTZ_POS, "moving\n", 0);
}

/* Last position from the SD card: 0 — it exists and the axis travel is the same. */
static int last_load(int *p, int *t)
{
    int a, b, mp, mt, rc = -1;
    FILE *f;

    if (!pc.last || !(f = fopen(pc.last, "r")))
        return -1;
    if (fscanf(f, "%d %d %d %d", &a, &b, &mp, &mt) == 4 && mp == st.ax[PAN].max && mt == st.ax[TILT].max) {
        *p = a;
        *t = b;
        last_saved[PAN] = a;
        last_saved[TILT] = b;
        rc = 0;
    }
    fclose(f);
    return rc;
}

/* The saved position is valid if the driver was not reset and the axis travel and backlash are the same. */
static int pos_load(void)
{
    int p, t, mp, mt, n, gp = 0, gt = 0, pp = 0, pt = 0;
    FILE *f = fopen(PTZ_POS, "r");

    if (!f)
        return -1;
    n = fscanf(f, "%d %d %d %d %d %d %d %d", &p, &t, &mp, &mt, &gp, &gt, &pp, &pt);
    fclose(f);
    if ((n != 4 && n != 8) || mp != st.ax[PAN].max || mt != st.ax[TILT].max || pp != st.ax[PAN].play ||
        pt != st.ax[TILT].play)
        return -1;
    st.ax[PAN].gap = clampi(gp, 0, pp);
    st.ax[TILT].gap = clampi(gt, 0, pt);
    st.ax[PAN].pos = st.ax[PAN].target = clampi(p, 0, mp);
    st.ax[TILT].pos = st.ax[TILT].target = clampi(t, 0, mt);
    return 0;
}

static void ax_json(struct json *j, int i, int range_deg)
{
    const struct axis *a = &st.ax[i];
    int now = clampi(ax_now(i), 0, a->max);     /* during homing the counting includes a margin */

    json_obj(j, ax_name[i]);
    json_int(j, "pos", now);
    json_int(j, "target", a->target);
    json_int(j, "max", a->max);
    json_int(j, "min_soft", lo(i));
    json_int(j, "max_soft", hi(i));
    json_bool(j, "moving", a->busy);
    json_num(j, "deg", a->max ? (double)now * range_deg / a->max : 0.0, 1);
    json_int(j, "range_deg", range_deg);
    json_end(j);
}

/* 0 — the file is in place; -1 — not written (errno), the previous state is on disk. */
static int json_write(void)
{
    FILE *f = fopen(PTZ_JSON ".tmp", "w");
    struct json j;

    if (!f)
        return -1;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_int(&j, "pid", getpid());
    json_num(&j, "updated", now_sec(), 2);
    json_str_kv(&j, "state", st.state);
    json_bool(&j, "homed", st.homed);
    json_int(&j, "period", pc.period);
    ax_json(&j, PAN, pc.pan_deg);
    ax_json(&j, TILT, pc.tilt_deg);
    json_str_kv(&j, "error", st.error);
    json_bool(&j, "lost", st.lost);
    json_end(&j);
    fputc('\n', f);
    return file_commit(f, PTZ_JSON ".tmp", PTZ_JSON);
}

/* "boot" slot from the presets file: 0 — present, position in *p, *t. */
static int preset_boot(int *p, int *t)
{
    char line[160];
    int boot = 0, n, a, b, rc = -1;
    FILE *f;

    if (!pc.presets || !(f = fopen(pc.presets, "r")))
        return -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "boot %d", &n) == 1)
            boot = n;
    rewind(f);
    while (boot > 0 && fgets(line, sizeof(line), f))
        if (sscanf(line, "%d %d %d", &n, &a, &b) == 3 && n == boot) {
            *p = a;
            *t = b;
            rc = 0;
        }
    fclose(f);
    if (rc == 0)
        msg("ptz: boot preset %d: pan %d, tilt %d", boot, *p, *t);
    return rc;
}

/* ---------- commands ---------- */

/* Driver failure in the first homing phase (into the stops): a move start or stop could have been lost — the axis may not have reached the stop, while the counter
 * would be zeroed as if it were at the stop. The phase is repeated in full (up to HOME_RETRY times): a single glitch (a head at the stop produces interference)
 * does not lose the position; a failure on the last one too — lost. PTZ thread only. */
#define HOME_RETRY 2
static int home_err, home_try;

static void home_begin(void)
{
    int i;

    st.homed = 0;
    st.homing = 1;
    st.lost = 0;
    st.state = "homing";
    pos_moving();                       /* if killed during homing — homing again at start */
    msg("ptz: homing: to the end stops (pan %d, tilt %d steps + %d %%)", st.ax[PAN].max, st.ax[TILT].max,
        HOME_EXTRA_PCT);
    for (i = 0; i < 2; i++) {
        ax_stop(i);
        int n = st.ax[i].max * (100 + HOME_EXTRA_PCT) / 100;    /* certainly farther than any place: down to 0 — into the stop */

        st.ax[i].gap = st.ax[i].play;   /* backlash is within the same margin */
        st.ax[i].pos = n + st.ax[i].gap;
        hw(hal_ptz_set_pos(i, n));
        ax_start(i, -n);
    }
}

static void set_target(int i, int t)
{
    st.ax[i].target = clampi(t, lo(i), hi(i));
}

/* Parsing of a command line. Under st_mtx. */
static void command(char *line)
{
    char op[8] = "";
    int a = 0, b = 0, n, i;

    n = sscanf(line, "%7s %d %d", op, &a, &b);
    if (n < 1)
        return;
    if (st.homing) {
        msg("ptz: '%s' ignored: homing", line);
        return;
    }
    if (!strcmp(op, "stop")) {
        for (i = 0; i < 2; i++)
            ax_stop(i);
    } else if (!strcmp(op, "goto") && n == 3) {
        if (st.lost) {                  /* the target is relative to a counter that cannot be trusted: the head would go to the wrong place */
            msg("ptz: '%s' ignored: head position lost (motor driver error during a move), restart vrec to home", line);
            return;
        }
        if (a >= 0)
            set_target(PAN, a);
        if (b >= 0)
            set_target(TILT, b);
    } else if (!strcmp(op, "step") && n == 3) {
        set_target(PAN, st.ax[PAN].target + a);
        set_target(TILT, st.ax[TILT].target + b);
    } else if (!strcmp(op, "move") && n == 3) {
        int d[2] = { a, b };

        for (i = 0; i < 2; i++)
            if (d[i])
                set_target(i, d[i] > 0 ? hi(i) : lo(i));
    } else {
        msg("ptz: bad command '%s'", line);
        return;
    }
    /* the new target is on the other side of the move — stop, the next cycle will start again */
    for (i = 0; i < 2; i++) {
        struct axis *x = &st.ax[i];

        if (x->busy && (x->plus ? x->target < x->pos + x->n : x->target > x->pos - x->n)) {
            int t = x->target;

            ax_stop(i);
            x->target = t;
        }
    }
}

static int cmd_read(char *buf, size_t sz)
{
    FILE *f = fopen(PTZ_CMD, "r");

    if (!f)
        return 0;
    if (!fgets(buf, sz, f))
        buf[0] = '\0';
    fclose(f);
    unlink(PTZ_CMD);
    buf[strcspn(buf, "\r\n")] = '\0';
    return buf[0] != '\0';
}

/* ---------- thread ---------- */

static void *ptz_thread(void *arg)
{
    char line[64];
    double last_json = 0, probe_t = 0;
    int busy0, probe_fail, hw_quiet = 0;
    double hw_log = 0;
    int i, changed = 1, fresh;
    double wr_log = 0;
    const struct hal_ptz_cfg hc = { pc.pan_steps, pc.tilt_steps, pc.period };

    (void)arg;
    pthread_mutex_lock(&st_mtx);
    if (hal_ptz_init(&hc)) {
        snprintf(st.error, sizeof(st.error), "motors: %s", strerror(errno));
        st.state = "error";
        msg("ptz: %s, PTZ off", st.error);
        json_write();
        pthread_mutex_unlock(&st_mtx);
        return NULL;
    }
    fresh = hal_ptz_needs_homing();
    unlink(PTZ_CMD);
    if (!fresh && pos_load() == 0) {
        int p, t;

        for (i = 0; i < 2; i++)
            hw(hal_ptz_set_pos(i, st.ax[i].pos - st.ax[i].gap));
        st.homed = 1;
        st.state = "idle";
        msg("ptz: position from %s: pan %d, tilt %d, no homing", PTZ_POS, st.ax[PAN].pos, st.ax[TILT].pos);
        last_load(&p, &t);                              /* what is already on the SD card — do not rewrite needlessly */
        pos_save();
    } else {
        msg("ptz: position unknown (%s), homing", fresh ? "motor driver just started" : "no valid " PTZ_POS);
        home_begin();
    }
    now_pub();
    pthread_mutex_unlock(&st_mtx);

    while (!quit) {
        pthread_mutex_lock(&st_mtx);
        hw_err = hw_ops = 0;
        busy0 = st.ax[PAN].busy || st.ax[TILT].busy;
        if (cmd_read(line, sizeof(line))) {
            command(line);
            changed = 1;
        }
        for (i = 0; i < 2; i++) {
            struct axis *a = &st.ax[i];

            if (!a->busy)
                continue;
            if (hw(hal_ptz_moving(i))) {    /* also on error: the axis is considered moving, the position — below */
                a->done = ax_done(a, i);
                continue;
            }
            ax_finish(i, ax_done(a, i));
            changed = 1;
        }
        /* The error persists and the head is still — there is no exchange, and the error would not clear until the next move. Poll the driver once
         * a second, and if a move is waiting — on every pass: if it succeeds, the error is cleared below. A move under an error starts
         * only after a successful check in the same pass: otherwise a failure with the head still would pass for a failure during a move
         * (st.lost); while the driver does not answer, the command waits. */
        probe_fail = 0;
        if (st.error[0] && !st.ax[PAN].busy && !st.ax[TILT].busy) {
            int wait = st.homing != 1 && (st.ax[PAN].pos != st.ax[PAN].target || st.ax[TILT].pos != st.ax[TILT].target);

            if (wait || now_sec() - probe_t >= 1.0) {
                probe_t = now_sec();
                probe_fail = hw(hal_ptz_moving(PAN)) < 0;
            } else {
                probe_fail = 1;         /* there was no check: do not start a move (there is none anyway — wait 0) */
            }
        }
        if (st.homing == 1 && !st.ax[PAN].busy && !st.ax[TILT].busy && home_err && home_try < HOME_RETRY) {
            home_try++;
            home_err = 0;
            msg("ptz: motor driver error during homing to the end stops, repeating (%d of %d)", home_try, HOME_RETRY);
            home_begin();
            changed = 1;
        } else if (st.homing == 1 && !st.ax[PAN].busy && !st.ax[TILT].busy) {
            if (home_err) {             /* the last retry failed too: do not trust the stops */
                home_err = 0;
                st.lost = 1;
                last_buf[0] = '\0';
                pos_save();
                msg("ptz: motor driver error during homing to the end stops after %d repeats: head position is not trusted "
                    "until homing (restart vrec)", HOME_RETRY);
                changed = 1;
            }
            for (i = 0; i < 2; i++) {                           /* both axes at the stop, the slack is taken up in "−" */
                st.ax[i].pos = st.ax[i].gap = st.ax[i].play;
                hw(hal_ptz_set_pos(i, 0));
            }
            {
                int p = pc.home_pan < 0 ? st.ax[PAN].max / 2 : pc.home_pan;
                int t = pc.home_tilt < 0 ? st.ax[TILT].max * 64 / 100 : pc.home_tilt;

                if (preset_boot(&p, &t) && last_load(&p, &t) == 0)
                    msg("ptz: last position from %s: pan %d, tilt %d", pc.last, p, t);
                set_target(PAN, p);
                set_target(TILT, t);
            }
            st.homing = 2;
            msg("ptz: homing: at the end stops, going to pan %d, tilt %d", st.ax[PAN].target, st.ax[TILT].target);
        }
        if (st.homing != 1 && !probe_fail)
            for (i = 0; i < 2; i++)
                if (!st.ax[i].busy && st.ax[i].pos != st.ax[i].target) {
                    if (!st.ax[PAN].busy && !st.ax[TILT].busy)
                        pos_moving();
                    ax_start(i, st.ax[i].target - st.ax[i].pos);
                }
        if (st.ax[PAN].busy || st.ax[TILT].busy) {
            if (!st.homing)
                st.state = "moving";
        } else if (strcmp(st.state, "idle") &&
                   !(st.homing && (st.ax[PAN].pos != st.ax[PAN].target || st.ax[TILT].pos != st.ax[TILT].target))) {
            /* homing is over only when the target is reached: the second phase might not have started (driver error, no check in this
             * pass) — it will start in the next one, this is still homing */
            if (st.homing)
                msg("ptz: homing done: pan %d, tilt %d", st.ax[PAN].pos, st.ax[TILT].pos);
            st.homing = 0;
            st.homed = 1;
            st.state = "idle";
            pos_save();
            changed = 1;
        }
        /* Exchange failure while an axis was moving (or being started or stopped) — during homing too: the steps done or
         * a "stop" could have been lost — do not trust the position until the next homing (the first homing phase is repeated, above). Masks with @ cover the whole frame (osd.c),
         * zones with a preset and shift do not work (ptz_pos), the position file says "lost": a vrec restart will do homing (we do not make more than
         * HOME_RETRY retries into the stops: with a broken driver the head would bang into the stops endlessly). A failure with the head still
         * does not affect the position. */
        if (hw_err && st.homing == 1) {
            home_err = 1;               /* first phase: retried at its end (above), not lost */
        } else if (hw_err && !st.lost && (st.homing || busy0 || st.ax[PAN].busy || st.ax[TILT].busy)) {
            st.lost = 1;
            last_buf[0] = '\0';            /* an axis may have stopped in this same pass: do not put its position on the SD card */
            pos_save();
            msg("ptz: motor driver error during a move: head position is not trusted until homing (restart vrec)");
            changed = 1;
        }
        /* The field holds the current error; the log gets appearance, change and recovery, but no more than once in 10 s (failures
         * from interference come in bursts): a count between messages. The current state is always in vrec.ptz.json. */
        if (hw_err) {
            char e[sizeof(st.error)];

            snprintf(e, sizeof(e), "motors: %s", strerror(hw_err));
            if (strcmp(e, st.error)) {
                snprintf(st.error, sizeof(st.error), "%s", e);
                if (msg_due(&hw_log, 10)) {
                    msg("ptz: %s%s", st.error, hw_quiet ? " (more errors and recoveries since the last message)" : "");
                    hw_quiet = 0;
                } else {
                    hw_quiet++;
                }
                changed = 1;
            }
        } else if (hw_ops && st.error[0]) {    /* the exchange works again: an old failure does not hang around until restart */
            if (msg_due(&hw_log, 10)) {
                msg("ptz: motors work again (was: %s)%s", st.error,
                    hw_quiet ? " (more errors and recoveries since the last message)" : "");
                hw_quiet = 0;
            } else {
                hw_quiet++;
            }
            st.error[0] = '\0';
            changed = 1;
        }
        if (hw_quiet && msg_due(&hw_log, 10)) {   /* changes without a message — add the current state */
            if (st.error[0])
                msg("ptz: %s (%d driver changes since the last message)", st.error, hw_quiet);
            else
                msg("ptz: motors work (%d driver changes since the last message)", hw_quiet);
            hw_quiet = 0;
        }
        if (changed || ((st.ax[PAN].busy || st.ax[TILT].busy) && now_sec() - last_json >= 0.2)) {
            if (json_write() == 0) {
                changed = 0;
            } else if (msg_due(&wr_log, 10)) {      /* changed stays: the next pass will write again */
                msg("ptz: cannot write %s (through .tmp): %s", PTZ_JSON, strerror(errno));
            }
            last_json = now_sec();
        }
        now_pub();
        pthread_mutex_unlock(&st_mtx);
        last_flush();                   /* SD card — without locks */
        usleep(POLL_US);
    }

    /* exit: stop the motors, save the position */
    pthread_mutex_lock(&st_mtx);
    busy0 = st.ax[PAN].busy || st.ax[TILT].busy;
    hw_err = 0;
    for (i = 0; i < 2; i++)
        ax_stop(i);
    if (hw_err && busy0 && !st.lost) {     /* failure while stopping during a move: the steps done could have been lost — same as during a move */
        st.lost = 1;
        last_buf[0] = '\0';
        msg("ptz: motor driver error while stopping a move: head position is not trusted, next start homes");
    }
    hal_ptz_deinit();
    if (st.homing)
        unlink(PTZ_POS);                /* homing not finished — position unknown */
    else
        pos_save();
    st.state = "off";
    json_write();
    now_pub();
    pthread_mutex_unlock(&st_mtx);
    last_flush();
    return NULL;
}

/* Whether a move or homing is in progress: the motion detector (illumination, 5.30) does not judge the frame at this time. */
int ptz_moving(void)
{
    int m;

    pthread_mutex_lock(&st_mtx);
    m = st.homing || st.ax[0].busy || st.ax[1].busy;
    pthread_mutex_unlock(&st_mtx);
    return m;
}

int ptz_homing(void)
{
    int h;

    pthread_mutex_lock(&st_mtx);
    h = st.homing;
    pthread_mutex_unlock(&st_mtx);
    return h;
}

/* The head stands at a known position (zones with a preset, zones.c). Driver failure during a move (st.lost) — position unknown;
 * a failure with the head still (st.error) does not spoil the position. */
int ptz_pos(int *pan, int *tilt)
{
    int ok;

    pthread_mutex_lock(&st_mtx);
    ok = th_on && st.homed && !st.homing && !st.lost && !st.ax[0].busy && !st.ax[1].busy;
    *pan = st.ax[PAN].pos;
    *tilt = st.ax[TILT].pos;
    pthread_mutex_unlock(&st_mtx);
    return ok;
}

/* Head position, also during a move (privacy masks following the scene, osd.c): -2 — homing, -1 — unknown (no PTZ, there was no
 * homing, or a failure during a move — st.lost: the step counter cannot be trusted), 0 — still, otherwise bits of the moving axes. A driver error
 * with the head still (st.error) does not spoil the position: a move will not start after a failed check, and a failure
 * during a move gives st.lost at once. Bits
 * of moving axes: 1 — pan, 2 — tilt; pan, tilt — steps now (during a move — by the HAL counter, every POLL_US). */
int ptz_now(int *pan, int *tilt)
{
    int r;

    pthread_mutex_lock(&now_mtx);       /* the pass snapshot (now_pub), not st: do not wait for a PTZ thread pass */
    r = th_on ? now_snap.r : -1;
    *pan = now_snap.pan;
    *tilt = now_snap.tilt;
    pthread_mutex_unlock(&now_mtx);
    return r;
}

/* Frame for anchoring a mask (npu.c, editor frame): since what time (now_sec) the head has been still; -1 — moving. Position
 * unknown (no PTZ, homing, lost) — 0: a mask cannot be anchored anyway, the frame is only for viewing. */
double ptz_still_since(void)
{
    double t;

    pthread_mutex_lock(&now_mtx);
    t = !th_on || now_snap.r < 0 ? 0 : now_snap.r > 0 ? -1 : now_snap.still_t;
    pthread_mutex_unlock(&now_mtx);
    return t;
}

int ptz_start(const struct ptz_cfg *c)
{
    pc = *c;
    st.ax[PAN].max = pc.pan_steps;
    st.ax[TILT].max = pc.tilt_steps;
    st.ax[PAN].play = pc.pan_backlash;
    st.ax[TILT].play = pc.tilt_backlash;
    quit = 0;
    if (pthread_create(&th, NULL, ptz_thread, NULL)) {
        msg("ptz: pthread_create failed");
        return -1;
    }
    th_on = 1;
    return 0;
}

void ptz_stop(void)
{
    if (!th_on)
        return;
    quit = 1;
    pthread_join(th, NULL);
    th_on = 0;
}
