/*
 * photo.c — photo thread: JPEG to the SD card on a timer, a command (SIGHUP, /tmp/vrec.photo) and an event (people, zones);
 * thumbnails of recordings and photos; snapshots over HTTP (/tmp/vrec.snap) without the SD card — PTZ preset thumbnails are made with them too.
 * The frame as JPEG itself comes from the HAL (hal_snap_get).
 */
#define LOG_TAG "vrec"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_video.h"

/* Photo: for /tmp/vrec.json, under g_smtx. */
static struct {
    unsigned long count, errors;
    char last[300], error[160];
} ph;

/* Snapshots over HTTP: for /tmp/vrec.json, under g_smtx. */
static struct {
    unsigned long count, cached, errors;
    int ms;                             /* how long the last snapshot took */
    char error[160];
} snp;

void photo_json(FILE *f)                /* "photo" object for /tmp/vrec.json; called under g_smtx */
{
    struct json j;

    json_open(&j, f);
    json_obj(&j, NULL);
    json_uint(&j, "count", ph.count);
    json_uint(&j, "errors", ph.errors);
    json_int(&j, "interval", cfg.photo_interval);
    json_str_kv(&j, "last", ph.last);
    json_str_kv(&j, "error", ph.error);
    json_end(&j);
}

void snap_json(FILE *f)                 /* "snap" object for /tmp/vrec.json; called under g_smtx */
{
    struct json j;

    json_open(&j, f);
    json_obj(&j, NULL);
    json_uint(&j, "count", snp.count);
    json_uint(&j, "cached", snp.cached);
    json_uint(&j, "errors", snp.errors);
    json_int(&j, "ms", snp.ms);
    json_str_kv(&j, "error", snp.error);
    json_end(&j);
}

#define PHOTO_CMD "/tmp/vrec.photo"
#define PHOTO_RESULT "/tmp/vrec.photo.json"

volatile sig_atomic_t g_photo_cmd;
static volatile int g_person_photo;     /* npu.c: people appeared — take a photo (photo_thread), bit — pipeline */
static volatile int g_zone_photo;       /* zones.c: a zone event started — take a photo, bit — pipeline */
#define EVENT_PHOTO_GAP 10              /* s between event photos */

void vrec_person_event(int src)
{
#if FEAT_NPU && FEAT_GUN
    int on = src ? cfg.gun_npu_photo : cfg.npu_photo;
#elif FEAT_NPU
    int on = cfg.npu_photo;
#else
    int on = 0;
#endif

    if (on)
        __sync_fetch_and_or(&g_person_photo, 1 << (src ? 1 : 0));
}

void vrec_zone_photo(int src)
{
    __sync_fetch_and_or(&g_zone_photo, 1 << (src ? 1 : 0));
}

static pthread_mutex_t g_pmtx = PTHREAD_MUTEX_INITIALIZER;  /* snapshot versus pipeline stop (gun) */
static pthread_t photo_th;
static int photo_th_on;

/* ---------- thumbnails ----------
 * A separate snapshot with a width from THUMB_W into the file <partition>/thumb/photo/YYYYMMDD/<photo name> or
 * <partition>/thumb/video/YYYYMMDD/<segment name>.jpg — the recordings list on the page shows them instead of the full files.
 * For a segment the frame is taken at the moment the file is opened. store.c deletes them together with the recording. */
#define THUMB_W 320
#define THUMB_Q 70

static const char *path_base(const char *p)
{
    const char *b = strrchr(p, '/');

    return b ? b + 1 : p;
}

/* <thumb_dir>/video/<day — first 8 digits of the name>/<segment name without extension>.jpg */
static void video_thumb_path(const char *video, char *out, size_t len)
{
    const char *b = path_base(video), *dot = strrchr(b, '.');

    snprintf(out, len, "%s/video/%.8s/%.*s.jpg", thumb_dir, b, (int)(dot ? dot - b : (long)strlen(b)), b);
}

/* Thumbnail ta → tb: another day means another directory. */
static void thumb_move(const char *ta, const char *tb)
{
    char dir[300], *sl;

    snprintf(dir, sizeof(dir), "%s", tb);
    if ((sl = strrchr(dir, '/'))) {
        *sl = '\0';
        mkdir_p(dir);
    }
    rename(ta, tb);                                 /* there may be no thumbnail (thumbs off, error) */
    parent_rmdir(ta);                               /* the 1970 day directory became empty — remove it */
}

/* Thumbnail of segment from — to segment to (renamed when the clock was set). */
static void video_thumb_move(const char *from, const char *to)
{
    char ta[300], tb[300];

    video_thumb_path(from, ta, sizeof(ta));
    video_thumb_path(to, tb, sizeof(tb));
    thumb_move(ta, tb);
}

/* Snapshot into a file via .new: the reader will not see half of it. sn (may be NULL) — what came out. */
struct snap_out {
    int w, h;
    unsigned bytes;
};

static int shot_save(struct pipe *p, int width, int quality, const char *path, struct snap_out *sn, char *err,
                     size_t elen)
{
    struct hal_snap s;
    char tmp[310];
    FILE *f;
    int e = 0;

    if (!pipe_running(p)) {
        snprintf(err, elen, "%s: pipeline is not running", pipe_name(p));
        return -1;
    }
    if (hal_snap_get(p, width, quality, &s)) {
        snprintf(err, elen, "%s: no JPEG from encoder", pipe_name(p));
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    errno = 0;
    f = fopen(tmp, "wb");
    if (f && fwrite(s.data, 1, s.len, f) != s.len)
        e = errno ? errno : EIO;
    if (sn) {
        sn->w = s.w;
        sn->h = s.h;
        sn->bytes = s.len;
    }
    hal_snap_release(p, &s);                        /* before the file is closed: the encoder must not wait for the SD card */
    if (!f)
        e = errno ? errno : EIO;
    else if (fclose(f) && !e)
        e = errno ? errno : EIO;
    if (!e && rename(tmp, path))
        e = errno;
    if (e) {
        snprintf(err, elen, "write %s: %s", path, strerror(e));
        unlink(tmp);
        errno = e;
        return -1;
    }
    errno = 0;
    return 0;
}

static int thumb_take(struct pipe *p, const char *path, char *err, size_t elen)
{
    char dir[300];
    const char *sl = strrchr(path, '/');

    snprintf(dir, sizeof(dir), "%.*s", sl ? (int)(sl - path) : 0, path);
    if (dir[0] && mkdir_p(dir)) {
        snprintf(err, elen, "mkdir %s: %s", dir, strerror(errno));
        return -1;
    }
    return shot_save(p, THUMB_W, THUMB_Q, path, NULL, err, elen);
}

/* Thumbnail of the video segment. */
static int video_thumb(struct pipe *p, const char *video, char *err, size_t elen)
{
    char path[300];

    if (store_full()) {
        snprintf(err, elen, "recordings partition full");
        return -1;
    }
    video_thumb_path(video, path, sizeof(path));
    return thumb_take(p, path, err, elen);
}

/* Photo name by time t: the day and <photo_dir>/<day>/HHMMSS<suffix>[_N].jpg, N if such a file already exists. The day directory
 * is created here; -1 and errno — it was not created. */
static int photo_path(const char *suffix, time_t t, char *day, size_t dlen, char *path, size_t plen)
{
    char ts[12];
    struct tm tm;
    int n;

    localtime_r(&t, &tm);
    snprintf(day, dlen, "%04d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    snprintf(ts, sizeof(ts), "%02d%02d%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    snprintf(path, plen, "%s/%s", photo_dir, day);
    if (mkdir_p(path))
        return -1;
    snprintf(path, plen, "%s/%s/%s%s.jpg", photo_dir, day, ts, suffix);
    for (n = 2; n < 100 && access(path, F_OK) == 0; n++)
        snprintf(path, plen, "%s/%s/%s%s_%d.jpg", photo_dir, day, ts, suffix, n);
    return 0;
}

/* Photos taken before the clock was set (1970 names): when the clock is set, photo_nosync_fix gives them the real time, as
 * record.c does for segments. Photo thread only. Without a network the clock will never be set — the list is limited, the extra ones stay in 1970. */
#define NOSYNC_MAX 256
static struct {
    char name[32];                      /* <day>/<file> */
    const char *suffix;
    double t;                           /* now_sec() of the snapshot */
} nosync[NOSYNC_MAX];
static int nosync_n;

static void photo_nosync_add(const struct pipe *p, const char *day, const char *path, double t)
{
    if (nosync_n == NOSYNC_MAX) {
        msg("photo: clock is not set, over %d photos: %s and later keep 1970 names", NOSYNC_MAX, path);
        nosync_n++;                     /* say it once */
    }
    if (nosync_n > NOSYNC_MAX)
        return;
    snprintf(nosync[nosync_n].name, sizeof(nosync[0].name), "%s/%s", day, path_base(path));
    nosync[nosync_n].suffix = p->suffix;
    nosync[nosync_n++].t = t;
}

static void photo_nosync_fix(void)
{
    char from[300], to[300], ta[300], tb[300], day[12];
    int n = nosync_n < NOSYNC_MAX ? nosync_n : NOSYNC_MAX;

    for (int i = 0; i < n; i++) {
        time_t t = time(NULL) - (time_t)(now_sec() - nosync[i].t + 0.5);

        snprintf(from, sizeof(from), "%s/%s", photo_dir, nosync[i].name);
        if (access(from, F_OK))                     /* already deleted: for space or by hand */
            continue;
        if (photo_path(nosync[i].suffix, t, day, sizeof(day), to, sizeof(to)) || access(to, F_OK) == 0 ||
            rename(from, to)) {
            msg("photo: %s not renamed to %s: %s", from, to, strerror(errno));
            continue;
        }
        msg("photo %s renamed to %s (clock set)", from, to);
        snprintf(ta, sizeof(ta), "%s/photo/%s", thumb_dir, nosync[i].name);
        snprintf(tb, sizeof(tb), "%s/photo/%s/%s", thumb_dir, day, path_base(to));
        thumb_move(ta, tb);
        parent_rmdir(from);
        store_photo_renamed(from, to);
#if FEAT_MOTION
        zones_photo_renamed(from, to);
#endif
        pthread_mutex_lock(&g_smtx);
        if (!strcmp(ph.last, from))
            snprintf(ph.last, sizeof(ph.last), "%s", to);
        pthread_mutex_unlock(&g_smtx);
    }
    nosync_n = 0;
    status_write(NULL);
}

/* Photo from pipeline p into <photo_dir>/YYYYMMDD/HHMMSS<suffix>.jpg and a thumbnail for it. */
static int photo_take(struct pipe *p, char *path, size_t plen, char *err, size_t elen)
{
    char day[12], tpath[300], terr[160];
    double t0 = now_sec();
    struct snap_out sn;
    time_t t = time(NULL);
    int synced = t > CLOCK_SANE;                    /* by the same t as in the name: the clock may get set right now */

    path[0] = '\0';
    if (!cfg.rec) {
        snprintf(err, elen, "photos need record=1 (they go to the recordings partition)");
        return -1;
    }
    if (store_full()) {
        snprintf(err, elen, "recordings partition full");
        return -1;
    }
    if (photo_path(p->suffix, t, day, sizeof(day), path, plen)) {
        snprintf(err, elen, "mkdir %s: %s", path, strerror(errno));
        store_kick(errno == ENOSPC);
        path[0] = '\0';
        return -1;
    }
    errno = 0;
    if (shot_save(p, 0, cfg.photo_quality, path, &sn, err, elen)) {
        if (errno)                                  /* not written; without errno — the encoder gave no frame */
            store_kick(errno == ENOSPC);
        path[0] = '\0';
        return -1;
    }
    snprintf(tpath, sizeof(tpath), "%s/photo/%s/%s", thumb_dir, day, path_base(path));
    if (thumb_take(p, tpath, terr, sizeof(terr)))   /* without a thumbnail the page shows the photo itself */
        msg("photo: thumbnail: %s", terr);
    if (!synced)
        photo_nosync_add(p, day, path, t0);
    msg("photo %s: %dx%d, %u KiB, %.0f ms", path, sn.w, sn.h, sn.bytes / 1024, (now_sec() - t0) * 1000);
    return 0;
}

/* Segment thumbnails: the encoder thread opened a file — a request to photo_thread (the snapshot there takes ~0.1–0.3 s). */
static pthread_mutex_t g_tmtx = PTHREAD_MUTEX_INITIALIZER;
static char thumb_cur[2][300], thumb_to[2][300];   /* under g_tmtx: the segment whose thumbnail is being taken, and its new name */
/* Under g_tmtx: request queue per pipeline, "" — empty. Two slots: when the clock is set, the encoder thread in one
 * frame closes the 1970 segment (its request gets renamed) and opens the next one — both must wait for the photo thread. */
#define THUMB_REQS 2
static char thumb_req[2][THUMB_REQS][300];
static volatile int g_thumb_want;

void video_thumb_request(const struct pipe *p, const char *video)
{
    char (*q)[300] = thumb_req[p->id ? 1 : 0];
    int k;

    pthread_mutex_lock(&g_tmtx);
    for (k = 0; k < THUMB_REQS && q[k][0]; k++)
        ;
    if (k == THUMB_REQS) {                             /* the photo thread cannot keep up: the oldest request is lost */
        memmove(q[0], q[1], (THUMB_REQS - 1) * sizeof(q[0]));
        k = THUMB_REQS - 1;
    }
    snprintf(q[k], sizeof(q[0]), "%s", video);
    g_thumb_want = 1;
    pthread_mutex_unlock(&g_tmtx);
}

/* record.c: segment from was renamed to to (clock set). If the thumbnail already exists — rename it; if still queued —
 * fix the name in the request; if being taken now — video_thumbs renames it when done. */
void video_thumb_renamed(const struct pipe *p, const char *from, const char *to)
{
    int i = p->id ? 1 : 0, k;

    pthread_mutex_lock(&g_tmtx);
    for (k = 0; k < THUMB_REQS && strcmp(thumb_req[i][k], from); k++)
        ;
    if (k < THUMB_REQS) {
        snprintf(thumb_req[i][k], sizeof(thumb_req[0][0]), "%s", to);
    } else if (!strcmp(thumb_cur[i], from)) {
        snprintf(thumb_to[i], sizeof(thumb_to[0]), "%s", to);
    } else {
        video_thumb_move(from, to);
    }
    pthread_mutex_unlock(&g_tmtx);
}

static void video_thumbs(void)
{
    char video[300], e[160];

    g_thumb_want = 0;                               /* a request that came later will set it again */
    for (int i = 0; i < npipes && i < 2; i++) {
        for (;;) {
            pthread_mutex_lock(&g_tmtx);            /* the first in the queue goes into work */
            snprintf(video, sizeof(video), "%s", thumb_req[i][0]);
            memmove(thumb_req[i][0], thumb_req[i][1], (THUMB_REQS - 1) * sizeof(thumb_req[0][0]));
            thumb_req[i][THUMB_REQS - 1][0] = '\0';
            snprintf(thumb_cur[i], sizeof(thumb_cur[0]), "%s", video);
            pthread_mutex_unlock(&g_tmtx);
            if (!video[0])
                break;
            pthread_mutex_lock(&g_pmtx);
            if (video_thumb(&pipes[i], video, e, sizeof(e)))
                msg("thumb %s: %s", path_base(video), e);
            pthread_mutex_unlock(&g_pmtx);
            pthread_mutex_lock(&g_tmtx);
            if (thumb_to[i][0])                     /* the segment was renamed while the thumbnail was being taken */
                video_thumb_move(video, thumb_to[i]);
            thumb_cur[i][0] = thumb_to[i][0] = '\0';
            pthread_mutex_unlock(&g_tmtx);
        }
    }
}

/* Snapshots from the pipelines in mask (bit 0 — main, 1 — gun). files — JSON array of paths. Returns the number of snapshots. */
static int photo_shoot(int mask, int quiet_missing, char *files, size_t flen, char *err, size_t elen)
{
    char path[300], e[160];
    struct json j;
    FILE *ff = fmemopen(files, flen, "w");      /* array of paths into a string: it goes both into the reply and into the log */
    int ok = 0;

    files[0] = '\0';
    if (ff) {
        json_open(&j, ff);
        json_arr(&j, NULL);
    }
    err[0] = '\0';
    for (int i = 0; i < npipes; i++) {
        if (!(mask & (1 << i)))
            continue;
        pthread_mutex_lock(&g_pmtx);
        if (quiet_missing && !pipe_running(&pipes[i])) {
            pthread_mutex_unlock(&g_pmtx);
            continue;
        }
        if (photo_take(&pipes[i], path, sizeof(path), e, sizeof(e)) == 0) {
            pthread_mutex_unlock(&g_pmtx);
            store_photo_saved(path);
            if (ff)
                json_str_kv(&j, NULL, path);
            ok++;
            pthread_mutex_lock(&g_smtx);
            ph.count++;
            snprintf(ph.last, sizeof(ph.last), "%s", path);
            pthread_mutex_unlock(&g_smtx);
        } else {
            pthread_mutex_unlock(&g_pmtx);
            msg("photo %s: %s", pipe_name(&pipes[i]), e);
            snprintf(err + strlen(err), elen - strlen(err), "%s%s: %s", err[0] ? "; " : "", pipe_name(&pipes[i]), e);
            pthread_mutex_lock(&g_smtx);
            ph.errors++;
            snprintf(ph.error, sizeof(ph.error), "%s: %s", pipe_name(&pipes[i]), e);
            pthread_mutex_unlock(&g_smtx);
        }
    }
    if (ff)
        json_arr_end(&j);
    if (!ff || (ferror(ff) | fclose(ff)))       /* did not fit: an empty array is better than a truncated one */
        snprintf(files, flen, "[]");
    return ok;
}

/* Command from /tmp/vrec.photo: "<id> main|gun|all". Reply — /tmp/vrec.photo.json with the same id. */
static void photo_command(void)
{
    char line[64] = "", id[32] = "", src[16] = "", files[700], err[400];
    int mask = 0, ok;
    FILE *f;

    g_photo_cmd = 0;
    if ((f = fopen(PHOTO_CMD, "r"))) {
        if (!fgets(line, sizeof(line), f))
            line[0] = '\0';
        fclose(f);
    }
    if (sscanf(line, "%31[A-Za-z0-9_.-] %15s", id, src) != 2) {
        msg("photo: bad command '%.*s' in %s, need \"<id> main|gun|all\"", (int)strcspn(line, "\n"), line, PHOTO_CMD);
        return;
    }
    if (!strcmp(src, "main"))
        mask = 1;
    else if (!strcmp(src, "gun"))
        mask = 2;
    else if (!strcmp(src, "all"))
        mask = npipes < 2 ? 1 : 3;                  /* gun is off — all means main */
    if (mask & 2 && npipes < 2) {
        snprintf(err, sizeof(err), "gun is off (gun=0)");
        ok = 0;
        snprintf(files, sizeof(files), "[]");
    } else if (!mask) {
        snprintf(err, sizeof(err), "source must be main, gun or all");
        ok = 0;
        snprintf(files, sizeof(files), "[]");
    } else {
        ok = photo_shoot(mask, 0, files, sizeof(files), err, sizeof(err));
    }
    if ((f = fopen(PHOTO_RESULT ".tmp", "w"))) {
        struct json j;

        json_open(&j, f);
        json_obj(&j, NULL);
        json_str_kv(&j, "id", id);
        json_bool(&j, "ok", ok);
        fputs(files, json_raw(&j, "files"));        /* the ready array of paths from photo_shoot: it also goes to the log */
        json_str_kv(&j, "error", err);
        json_end(&j);
        fputc('\n', f);
        if (file_commit(f, PHOTO_RESULT ".tmp", PHOTO_RESULT))
            f = NULL;
    }
    if (!f)                                         /* otherwise the API silently waits 10 s, while the log shows a successful photo */
        msg("photo: cannot write reply %s (through .tmp): %s", PHOTO_RESULT, strerror(errno));
    status_write(NULL);
}

/* ---------- snapshot over HTTP ----------
 * The request is the file SNAP_REQ (main sensor) or SNAP_REQ "_gun": the line "<id> [width [max age, ms]]".
 * The reply is a JPEG in <request>.jpg and then <request>.json with the same id ("ok", "file", "w", "h", "bytes", "age_ms",
 * "ms", "error"); the request file is deleted. That is what GET /cgi-bin/api/snap and mjpeg do. Nothing is written to the SD card,
 * record=1 is not needed. A frame is encoded no more often than once in SNAP_AGE_DEF ms per sensor (a request may ask for less, down to
 * SNAP_AGE_MIN — for MJPEG): a more frequent request with the same width gets the previous frame. The photo thread checks
 * for requests every 50 ms. */
#define SNAP_REQ "/tmp/vrec.snap"
#define SNAP_AGE_DEF 1000
#define SNAP_AGE_MIN 150
#define SNAP_W_MIN 160

static void snap_poll(void)
{
    static const char *const req[2] = { SNAP_REQ, SNAP_REQ "_gun" };
    static struct {
        double t;                       /* when the frame in <request>.jpg was taken, 0 — none */
        int width, w, h;
        unsigned bytes;
    } last[2];
    static double err_log, wr_log;

    for (int i = 0; i < 2; i++) {
        char line[64] = "", id[32] = "", file[40], tmp[48], path[40], err[200] = "";
        int width = 0, age = SNAP_AGE_DEF, ok = 0, cached = 0, ms = 0;
        struct snap_out sn;
        double t0;
        FILE *f;
        struct json j;

        if (!(f = fopen(req[i], "r")))
            continue;
        if (!fgets(line, sizeof(line), f))
            line[0] = '\0';
        fclose(f);
        unlink(req[i]);
        snprintf(file, sizeof(file), "%s.jpg", req[i]);
        if (sscanf(line, "%31[A-Za-z0-9_.-] %d %d", id, &width, &age) < 1) {
            id[0] = '\0';                           /* a reply with an error and empty id rather than silence */
            snprintf(err, sizeof(err), "bad request, need \"<id> [width [max age, ms]]\"");
            if (msg_due(&err_log, 10))
                msg("snap: bad request '%.*s' in %s", (int)strcspn(line, "\n"), line, req[i]);
        } else if (i >= npipes) {
            snprintf(err, sizeof(err), "gun is off (gun=0)");
        } else {
            struct pipe *p = &pipes[i];

            width = width <= 0 || width >= p->width ? 0 : (width < SNAP_W_MIN ? SNAP_W_MIN : width) / 16 * 16;
            if (age < SNAP_AGE_MIN)
                age = SNAP_AGE_MIN;
            t0 = now_sec();
            if (last[i].t && last[i].width == width && (t0 - last[i].t) * 1000 < age && access(file, R_OK) == 0) {
                ok = cached = 1;
            } else {
                memset(&sn, 0, sizeof(sn));
                pthread_mutex_lock(&g_pmtx);
                ok = shot_save(p, width, cfg.photo_quality, file, &sn, err, sizeof(err)) == 0;
                pthread_mutex_unlock(&g_pmtx);
                ms = (int)((now_sec() - t0) * 1000);
                if (ok) {
                    last[i].t = t0;
                    last[i].width = width;
                    last[i].w = sn.w;
                    last[i].h = sn.h;
                    last[i].bytes = sn.bytes;
                } else if (msg_due(&err_log, 10)) {         /* MJPEG asks up to 5 times a second */
                    msg("snap %s: %s", pipe_name(p), err);
                }
            }
        }
        pthread_mutex_lock(&g_smtx);
        if (cached) {
            snp.cached++;
        } else if (ok) {
            snp.count++;
            snp.ms = ms;
        } else {
            snp.errors++;
            snprintf(snp.error, sizeof(snp.error), "%s", err);
        }
        pthread_mutex_unlock(&g_smtx);
        snprintf(path, sizeof(path), "%s.json", req[i]);
        snprintf(tmp, sizeof(tmp), "%s.json.tmp", req[i]);
        if ((f = fopen(tmp, "w"))) {
            json_open(&j, f);
            json_obj(&j, NULL);
            json_str_kv(&j, "id", id);
            json_bool(&j, "ok", ok);
            json_str_kv(&j, "file", ok ? file : "");
            json_int(&j, "w", ok ? last[i].w : 0);
            json_int(&j, "h", ok ? last[i].h : 0);
            json_uint(&j, "bytes", ok ? last[i].bytes : 0);
            json_int(&j, "age_ms", ok ? (int)((now_sec() - last[i].t) * 1000) : 0);
            json_int(&j, "ms", ms);
            json_str_kv(&j, "error", err);
            json_end(&j);
            fputc('\n', f);
            if (file_commit(f, tmp, path))
                f = NULL;
        }
        if (!f && msg_due(&wr_log, 10))             /* otherwise the API silently waits 4 s; MJPEG asks up to 5 times a second */
            msg("snap: cannot write reply %s (through .tmp): %s", path, strerror(errno));
    }
}

#if FEAT_GUN
#define TIMER_MASK (1 | (cfg.photo_gun ? 2 : 0))
#else
#define TIMER_MASK 1
#endif

/* Photo thread: commands (SIGHUP) and the photo_interval timer. A snapshot takes ~0.1–0.3 s — the H.264 encoder threads do not wait. */
static void *photo_thread(void *arg)
{
    double next = cfg.photo_interval ? now_sec() + cfg.photo_interval : 0, last_person[2] = { 0, 0 }, last_zone[2] = { 0, 0 };
    char files[700], err[400];

    (void)arg;
    while (!g_stop) {
        snap_poll();
        if (nosync_n && clock_set())
            photo_nosync_fix();
        if (g_photo_cmd)
            photo_command();
        if (g_thumb_want)
            video_thumbs();
        if (g_person_photo) {
            int want = __sync_fetch_and_and(&g_person_photo, 0), mask = 0;

            for (int i = 0; i < 2; i++)     /* each sensor has its own interval */
                if (want & (1 << i) && now_sec() - last_person[i] >= EVENT_PHOTO_GAP)
                    mask |= 1 << i;
            if (mask && cfg.rec && !store_full()) {
                int n = photo_shoot(mask, 1, files, sizeof(files), err, sizeof(err));
                int gun_ok = n && strstr(files, "_gun.") != NULL;

                /* The pause until the next photo applies only to the sensor the photo was taken from: a failure (low memory)
                 * must not leave the next appearance without a photo. */
                if (n - gun_ok > 0)
                    last_person[0] = now_sec();
                if (gun_ok)
                    last_person[1] = now_sec();
                if (n)
                    msg("person%s: photo %s", mask == 2 ? " (gun)" : "", files);
                status_write(NULL);
            }
        }
        if (g_zone_photo) {                         /* each sensor separately — the photo path goes into its event */
            int want = __sync_fetch_and_and(&g_zone_photo, 0);

            for (int i = 0; i < 2; i++)
                if (want & (1 << i) && now_sec() - last_zone[i] >= EVENT_PHOTO_GAP && cfg.rec && !store_full()) {
#if FEAT_MOTION
                    char *q;

#endif
                    if (!photo_shoot(1 << i, 1, files, sizeof(files), err, sizeof(err)))
                        continue;
                    last_zone[i] = now_sec();       /* pause only after a photo was taken */
                    msg("zone%s: photo %s", i ? " (gun)" : "", files);
#if FEAT_MOTION
                    if ((q = strchr(files, '"')) && strchr(q + 1, '"')) {   /* ["path"] → path */
                        *strchr(q + 1, '"') = '\0';
                        zones_photo_done(i, q + 1);
                    }
#endif
                    status_write(NULL);
                }
        }
        if (next && now_sec() >= next) {
            next += cfg.photo_interval;
            if (next <= now_sec())
                next = now_sec() + cfg.photo_interval;
            if (!store_full()) {                    /* full_policy=stop: silently do not shoot on the timer */
                photo_shoot(TIMER_MASK, 1, files, sizeof(files), err, sizeof(err));
                status_write(NULL);
            }
        }
        usleep(50000);
    }
    return NULL;
}

/* Photo thread. Started after the pipelines: also without record=1 — HTTP snapshots are not written to the SD card. */
int photo_start(void)
{
    if (pthread_create(&photo_th, NULL, photo_thread, NULL))
        return -1;
    photo_th_on = 1;
    return 0;
}

void photo_stop(void)                   /* after g_stop: wait for the thread; a repeated call is harmless */
{
    if (photo_th_on) {
        pthread_join(photo_th, NULL);
        photo_th_on = 0;
    }
}

/* The JPEG encoder does not hold a capture frame here (hal_snap_get always answers), so there is nothing to hang. On V851SE it did:
 * the watchdog stayed in its copy, see src/plat-pending/README.md. */
int photo_stuck(void)
{
    return 0;
}

int photo_exit_claim(void)
{
    return 1;
}

/* Stopping a pipeline on the fly (gun when memory is short) is under this lock: a snapshot from it could be running right now. */
void photo_lock(void)
{
    pthread_mutex_lock(&g_pmtx);
}

int photo_trylock(void)
{
    return pthread_mutex_trylock(&g_pmtx) == 0;
}

void photo_unlock(void)
{
    pthread_mutex_unlock(&g_pmtx);
}
