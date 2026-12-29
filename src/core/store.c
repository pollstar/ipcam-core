/*
 * store.c — filling of the recording partition (ROADMAP_SD 5.8): free space, quota, retention period, deletion.
 *
 * Own files:
 *   video/YYYYMMDD/YYYYMMDD_HHMMSS[_suffix].ts|.h264   by days: vfat looks up a name (stat, open, unlink) by scanning
 *                                             the directory, and in a flat one with 3000 segments one rescan with a stat of each
 *                                             file took ~30 s of CPU. Recordings from the flat video/ of earlier
 *                                             versions are moved into day directories at start (migrate_flat).
 *   photo/YYYYMMDD/HHMMSS[_suffix].jpg        by days: a FAT32 directory holds no more than ~21 thousand files with long
 *                                             names, and timer photos reach that in a few days
 *   thumb/video/YYYYMMDD/<segment name>.jpg, thumb/photo/YYYYMMDD/<photo name>   thumbnails (ROADMAP_SD 5.33): deleted
 *                                             together with the recording, not counted in the recordings size (≈5 KB per file);
 *                                             those left without a recording — once in 10 min (thumb_sweep)
 * Everything else (log/, foreign files) is not touched and not counted in the recordings size.
 *
 * Deletion order is by the time in the name, video and photos mixed. Files from before NTP set the clock (1970...) go first:
 * their real time is unknown. The retention period (keep_days) does not touch them, only the threshold and quota.
 *
 * Own thread: statvfs every 5 s, at once on a signal (new segment, ENOSPC). Deletes one file at a time, without
 * blocking the recording: encoder threads only report closed files (store_video_closed) and ask
 * store_full(). The video list is in memory (name + size, 36 bytes per file), photos — per-day counters and the list of
 * files of one, the oldest day. Once in 10 min — a rescan from the SD card (files could have been deleted over SSH), with
 * recording stopped (full_policy=stop) — every 30 s. Day directories whose mtime has not changed are not read during a rescan
 * — their entries are taken from the previous list.
 */
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "core/ipcam.h"

#define CHECK_SEC 5
#define RESCAN_SEC 600
#define RESCAN_FULL_SEC 30
#define MB (1024LL * 1024)
#define KEY_LEN 15                      /* YYYYMMDD_HHMMSS */
#define SANE_YEAR "2023"                /* names earlier than this were written before NTP, time unknown */

struct ent { char name[32]; uint32_t size; };
struct day { char name[9]; uint32_t count; uint64_t bytes; time_t mtime; };

static struct store_cfg sc;
static pthread_t th;
static int th_on;
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond;
static int kicked, enospc, stopping;    /* under mtx */

/* Under mtx: video (by name), photo days (by name), files added during a rescan. */
static struct ent *vids;
static int nv, cv;
static struct day *days;
static int nd, cd;
static struct ent pend[64];
static int npend, scanning;
static char dc_stale[9];                /* day a photo was added to: re-read the cache of this day */

/* store thread only: files of the oldest photo day. */
static struct ent *dc;
static int ndc, cdc;
static char dc_day[9];

/* For /tmp/vrec.json, under mtx. */
static struct {
    uint64_t total, freeb, need, used;
    int nvid;
    unsigned long nphoto;
    unsigned long deleted, errors;
    uint64_t deleted_bytes;
    char last[48], oldest[48], state[16];
    int undated_v;                      /* recordings without time (names before SANE_YEAR, taken before the clock was set) */
    unsigned long undated_p;
} ss;
static int rdonly;                      /* the partition is mounted read-only (a file system error); store thread */
static volatile int full, vfull;       /* full — write nothing, vfull — do not write video */
#define PHOTO_FLOOR (64 * MB)           /* full_policy=photo: photos are written while at least this much is free */
#define STORE_CMD "/tmp/vrec.store"     /* HTTP API: key=value — on-the-fly settings, rescan=1 — rescan from the SD card */

/* ---------- names ---------- */

static int digits(const char *s, int n)
{
    for (int i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return 1;
}

/* <prefix><[a-z0-9_]*><ext>, length less than 32 */
static int tail_ok(const char *s, const char *ext)
{
    size_t l = strlen(s), le = strlen(ext);

    if (l < le || strcmp(s + l - le, ext))
        return 0;
    for (size_t i = 0; i < l - le; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_'))
            return 0;
    return 1;
}

static int video_name(const char *n)
{
    return strlen(n) < sizeof(((struct ent *)0)->name) && digits(n, 8) && n[8] == '_' && digits(n + 9, 6) &&
           (tail_ok(n + KEY_LEN, ".ts") || tail_ok(n + KEY_LEN, ".h264"));
}

static int photo_name(const char *n)
{
    return strlen(n) < sizeof(((struct ent *)0)->name) && digits(n, 6) && tail_ok(n + 6, ".jpg");
}

static int day_name(const char *n)
{
    return strlen(n) == 8 && digits(n, 8);
}

static int ent_cmp(const void *a, const void *b)
{
    return strcmp(((const struct ent *)a)->name, ((const struct ent *)b)->name);
}

static int day_cmp(const void *a, const void *b)
{
    return strcmp(((const struct day *)a)->name, ((const struct day *)b)->name);
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* Segment name (YYYYMMDD_…) lies in the directory of its day: <video>/YYYYMMDD/<name> */
static void vid_path(const char *name, char *out, size_t len)
{
    snprintf(out, len, "%s/%.8s/%s", sc.video, name, name);
}

/* As the page sees it: video/YYYYMMDD/<name> */
static void vid_shown(const char *name, char *out, size_t len)
{
    snprintf(out, len, "video/%.8s/%s", name, name);
}

/* Segment thumbnail: <thumb>/video/YYYYMMDD/<name without extension>.jpg */
static void vid_thumb(const char *name, char *out, size_t len)
{
    const char *dot = strrchr(name, '.');

    snprintf(out, len, "%s/video/%.8s/%.*s.jpg", sc.thumb, name, (int)(dot ? dot - name : (long)strlen(name)), name);
}

/* ---------- arrays ---------- */

static int grow(void **arr, int *cap, int n, size_t sz)
{
    void *p;
    int c;

    if (n < *cap)
        return 0;
    c = *cap ? *cap * 2 : 256;
    if (!(p = realloc(*arr, c * sz)))
        return -1;
    *arr = p;
    *cap = c;
    return 0;
}

/* Insert or update the size (video: the file was closed once more — the same segment). Under mtx. */
static void vids_put(const char *name, uint32_t size)
{
    int lo = 0, hi = nv;

    while (lo < hi) {
        int mid = (lo + hi) / 2, c = strcmp(vids[mid].name, name);

        if (c == 0) {
            vids[mid].size = size;
            return;
        }
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (grow((void **)&vids, &cv, nv, sizeof(*vids)))
        return;
    memmove(vids + lo + 1, vids + lo, (nv - lo) * sizeof(*vids));
    snprintf(vids[lo].name, sizeof(vids[lo].name), "%s", name);
    vids[lo].size = size;
    nv++;
}

static uint32_t file_size(const char *path)
{
    struct stat st;

    if (stat(path, &st))
        return 0;
    return st.st_size > UINT32_MAX ? UINT32_MAX : (uint32_t)st.st_size;
}

/* ---------- rescan from the SD card (without mtx: reading directories takes long) ---------- */

/* Video day directories with the mtime at the time of the last read (store thread only). */
static struct day *vdays;
static int nvd, cvd;

/* Video by day directories. A directory whose mtime has not changed since last time is not read: its segments are from old
 * (a copy of the previous vids, by name), the sizes there are fresh — store_video_closed updates them. An empty day directory
 * (the last segment was deleted over SSH or via the API) — remove. */
static int scan_video(struct ent **out, const struct ent *old, int nold)
{
    struct ent *a = NULL;
    struct day *nd2 = NULL;
    int n = 0, c = 0, m = 0, cm = 0;
    struct dirent *e;
    char path[400];
    struct stat st;
    DIR *d;

    *out = NULL;
    if (!(d = opendir(sc.video)))
        return 0;
    while ((e = readdir(d))) {
        const struct day *o = NULL;
        int n0 = n;

        if (!day_name(e->d_name))
            continue;
        snprintf(path, sizeof(path), "%s/%s", sc.video, e->d_name);
        if (stat(path, &st) || !S_ISDIR(st.st_mode) || grow((void **)&nd2, &cm, m, sizeof(*nd2)))
            continue;
        for (int i = 0; i < nvd && !o; i++)
            if (!strcmp(vdays[i].name, e->d_name) && vdays[i].mtime == st.st_mtime)
                o = &vdays[i];
        if (o) {
            for (int i = 0; i < nold; i++)          /* old — by name, day — the first 8 characters */
                if (!strncmp(old[i].name, e->d_name, 8) && !grow((void **)&a, &c, n, sizeof(*a)))
                    a[n++] = old[i];
        } else {
            struct dirent *f;
            DIR *dd = opendir(path);

            while (dd && (f = readdir(dd))) {
                char fp[460];

                if (!video_name(f->d_name) || strncmp(f->d_name, e->d_name, 8) || grow((void **)&a, &c, n, sizeof(*a)))
                    continue;
                snprintf(fp, sizeof(fp), "%s/%s", path, f->d_name);
                snprintf(a[n].name, sizeof(a[n].name), "%s", f->d_name);
                a[n].size = file_size(fp);
                n++;
            }
            if (dd)
                closedir(dd);
        }
        if (n == n0 && rmdir(path) == 0)            /* empty (rmdir will not let foreign files be deleted) */
            continue;
        snprintf(nd2[m].name, sizeof(nd2[m].name), "%s", e->d_name);
        nd2[m++].mtime = st.st_mtime;
    }
    closedir(d);
    free(vdays);
    vdays = nd2;
    nvd = m;
    cvd = cm;
    if (n)
        qsort(a, n, sizeof(*a), ent_cmp);
    *out = a;
    return n;
}

/* Flat video/ of earlier versions — into day directories, with thumbnails (thumb/video/<name>.jpg → thumb/video/<day>/).
 * Once at start, before the first rescan; recording already goes into day directories, so there are no open files among
 * these. All names first, then the renames: the directory does not change under readdir. Each rename looks up a name
 * in a large directory, 3000 segments take about a minute. */
struct names { char (*a)[32]; int n, c; };
static int names_read(const char *dir, struct names *nm);

static void migrate_flat(void)
{
    static struct names nm;
    char from[400], to[400], tdir[400];
    unsigned long moved = 0, failed = 0, thumbs = 0;
    double t0 = now_sec();

    for (int pass = 0; pass < 2; pass++) {          /* 0 — segments, 1 — their thumbnails */
        const char *dir = pass ? tdir : sc.video;

        if (pass) {
            if (!sc.thumb || !sc.thumb[0])
                break;
            snprintf(tdir, sizeof(tdir), "%s/video", sc.thumb);
        }
        if (names_read(dir, &nm))
            continue;
        for (int i = 0; i < nm.n && !stopping; i++) {
            const char *n = nm.a[i];
            size_t l = strlen(n);

            if (pass ? !(l >= 4 + KEY_LEN && digits(n, 8) && n[8] == '_' && !strcmp(n + l - 4, ".jpg"))
                     : !video_name(n))
                continue;
            snprintf(to, sizeof(to), "%s/%.8s", dir, n);
            if (mkdir_p(to)) {
                failed++;
                continue;
            }
            snprintf(from, sizeof(from), "%s/%s", dir, n);
            snprintf(to, sizeof(to), "%s/%.8s/%s", dir, n, n);
            if (rename(from, to)) {
                if (!pass)
                    msg("store: cannot move %s to %s: %s", from, to, strerror(errno));
                failed += !pass;
            } else if (pass) {
                thumbs++;
            } else {
                moved++;
            }
        }
    }
    if (moved || thumbs || failed)
        msg("store: moved %lu videos (%lu thumbnails) from flat %s into day folders in %.0f s%s", moved, thumbs,
            sc.video, now_sec() - t0, failed ? ", some failed" : "");
}

/* Files of one photo day: the list (out != NULL) or just the count and size. */
static int scan_day(const char *day, struct ent **out, int *cap, uint64_t *bytes)
{
    struct ent *a = out ? *out : NULL;
    int n = 0, c = cap ? *cap : 0;
    struct dirent *e;
    char path[400];
    DIR *d;

    *bytes = 0;
    snprintf(path, sizeof(path), "%s/%s", sc.photo, day);
    if (!(d = opendir(path)))
        return 0;
    while ((e = readdir(d))) {
        uint32_t sz;

        if (!photo_name(e->d_name))
            continue;
        snprintf(path, sizeof(path), "%s/%s/%s", sc.photo, day, e->d_name);
        sz = file_size(path);
        *bytes += sz;
        if (out) {
            if (grow((void **)&a, &c, n, sizeof(*a)))
                continue;
            snprintf(a[n].name, sizeof(a[n].name), "%s", e->d_name);
            a[n].size = sz;
        }
        n++;
    }
    closedir(d);
    if (out) {
        if (n)
            qsort(a, n, sizeof(*a), ent_cmp);
        *out = a;
        *cap = c;
    }
    return n;
}

/* Photo days. Days whose directory has not changed (mtime) are not re-read. old — a copy of the previous list. */
static int scan_days(struct day **out, const struct day *old, int nold)
{
    struct day *a = NULL;
    int n = 0, c = 0;
    struct dirent *e;
    char path[400];
    struct stat st;
    DIR *d;

    *out = NULL;
    if (!(d = opendir(sc.photo)))
        return 0;
    while ((e = readdir(d))) {
        const struct day *o = NULL;

        if (!day_name(e->d_name))
            continue;
        snprintf(path, sizeof(path), "%s/%s", sc.photo, e->d_name);
        if (stat(path, &st) || !S_ISDIR(st.st_mode) || grow((void **)&a, &c, n, sizeof(*a)))
            continue;
        for (int i = 0; i < nold && !o; i++)
            if (!strcmp(old[i].name, e->d_name) && old[i].mtime == st.st_mtime)
                o = &old[i];
        snprintf(a[n].name, sizeof(a[n].name), "%s", e->d_name);
        a[n].mtime = st.st_mtime;
        if (o) {
            a[n].count = o->count;
            a[n].bytes = o->bytes;
        } else {
            a[n].count = scan_day(e->d_name, NULL, NULL, &a[n].bytes);
        }
        n++;
    }
    closedir(d);
    if (n)
        qsort(a, n, sizeof(*a), day_cmp);
    *out = a;
    return n;
}

static void rescan(void)
{
    struct ent *nvids;
    struct day *ndays, *old;
    int n, m, nold;

    struct ent *ovids;
    int nov;

    pthread_mutex_lock(&mtx);
    scanning = 1;
    npend = 0;
    nold = nd;
    old = nold ? malloc(nold * sizeof(*old)) : NULL;
    if (old)
        memcpy(old, days, nold * sizeof(*old));
    else
        nold = 0;
    nov = nv;
    ovids = nov ? malloc(nov * sizeof(*ovids)) : NULL;
    if (ovids)
        memcpy(ovids, vids, nov * sizeof(*ovids));
    else
        nov = 0;
    pthread_mutex_unlock(&mtx);

    if (!ovids)
        nvd = 0;                                    /* no copy — re-read all days */
    n = scan_video(&nvids, ovids, nov);
    free(ovids);
    m = scan_days(&ndays, old, nold);
    free(old);

    pthread_mutex_lock(&mtx);
    free(vids);
    vids = nvids;
    nv = cv = n;
    for (int i = 0; i < npend; i++)                /* closed while the directory was being read */
        vids_put(pend[i].name, pend[i].size);
    npend = 0;
    scanning = 0;
    free(days);
    days = ndays;
    nd = cd = m;
    pthread_mutex_unlock(&mtx);
    dc_day[0] = '\0';                               /* re-read the day cache */
}

/* ---------- extra thumbnails (ROADMAP_SD 5.33) ----------
 * A thumbnail without its recording (the recording was deleted over SSH or on a PC) — delete. Once in RESCAN_SEC, after rescan, without mtx
 * while reading directories. readdir only: a stat of every file in a FAT directory with thousands of entries is expensive.
 * Video — by the vids list in memory plus the files being written now (vrec_file_open). Photos — by the day directory;
 * a day where neither photo/<day> nor thumb/photo/<day> has changed since last time is not read. */

static int names_cmp(const void *a, const void *b) { return strcmp(a, b); }

static int names_read(const char *dir, struct names *nm)    /* file names of a directory, in order; -1 — no directory */
{
    struct dirent *e;
    DIR *d;

    nm->n = 0;
    if (!(d = opendir(dir)))
        return -1;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= 32 || grow((void **)&nm->a, &nm->c, nm->n, 32))
            continue;
        snprintf(nm->a[nm->n++], 32, "%s", e->d_name);
    }
    closedir(d);
    qsort(nm->a, nm->n, 32, names_cmp);
    return 0;
}

static int names_has(const struct names *nm, const char *n)
{
    return nm->n && bsearch(n, nm->a, nm->n, 32, names_cmp) != NULL;
}

static time_t dir_mtime(const char *path)
{
    struct stat st;

    return stat(path, &st) ? 0 : st.st_mtime;
}

/* jpg — thumbnail name: keep .jpg and *.new younger than a minute (it is being written right now), the rest is garbage. */
static int thumb_junk(const char *dir, const char *n)
{
    char path[400];
    size_t l = strlen(n);
    time_t t;

    if (l > 4 && !strcmp(n + l - 4, ".new")) {
        snprintf(path, sizeof(path), "%s/%s", dir, n);
        t = dir_mtime(path);
        return t && time(NULL) - t > 60;
    }
    return 0;
}

/* Delete dir/n if the file is older than RESCAN_SEC: a fresh thumbnail could have been written for a segment that has just
 * closed and is not in vids yet, or for a photo that did not exist yet when the directory was read. */
static int thumb_del(const char *dir, const char *n, unsigned long *del)     /* 1 — kept as fresh */
{
    char path[400];
    time_t t;

    snprintf(path, sizeof(path), "%s/%s", dir, n);
    t = dir_mtime(path);
    if (t && time(NULL) - t < RESCAN_SEC)
        return 1;
    if (unlink(path) == 0)
        (*del)++;
    return 0;
}

static struct { char day[9]; time_t pm, tm; } sw_days[64];   /* photo days checked last time */
static int sw_n;

static void thumb_sweep(void)
{
    static struct names th, rec;
    char dir[400], path[400], stem[32], days[256][9];
    unsigned long del = 0;
    int nd2 = 0, ok;

    if (!sc.thumb || !sc.thumb[0])
        return;

    /* video: thumb/video/<day>/<name>.jpg ↔ video/<day>/<name>.ts|.h264 */
    snprintf(dir, sizeof(dir), "%s/video", sc.thumb);
    if (names_read(dir, &th) == 0)
        for (int i = 0; i < th.n && nd2 < 256; i++)
            if (day_name(th.a[i]))
                snprintf(days[nd2++], 9, "%s", th.a[i]);
    for (int d = 0; d < nd2; d++) {
        snprintf(dir, sizeof(dir), "%s/video/%s", sc.thumb, days[d]);
        if (names_read(dir, &th))
            continue;
        for (int i = 0; i < th.n; i++) {
            const char *n = th.a[i];
            size_t l = strlen(n);

            if (l > 4 && !strcmp(n + l - 4, ".jpg")) {
                snprintf(stem, sizeof(stem), "%.*s", (int)(l - 4), n);
                ok = 0;
                pthread_mutex_lock(&mtx);
                for (int k = 0; k < 2 && !ok; k++) {
                    struct ent key;

                    snprintf(key.name, sizeof(key.name), "%s%s", stem, k ? ".h264" : ".ts");
                    ok = nv && bsearch(&key, vids, nv, sizeof(*vids), ent_cmp) != NULL;
                }
                pthread_mutex_unlock(&mtx);
                for (int k = 0; k < 2 && !ok; k++) {
                    snprintf(path, sizeof(path), "%s/%s/%s%s", sc.video, days[d], stem, k ? ".h264" : ".ts");
                    ok = vrec_file_open(path);
                }
            } else {
                ok = !thumb_junk(dir, n);
            }
            if (!ok)
                thumb_del(dir, n, &del);
        }
        rmdir(dir);                                     /* empty — remove */
    }

    /* photo: thumb/photo/<day>/<name> ↔ photo/<day>/<name> */
    nd2 = 0;
    snprintf(dir, sizeof(dir), "%s/photo", sc.thumb);
    if (names_read(dir, &th) == 0)
        for (int i = 0; i < th.n && nd2 < 256; i++)
            if (day_name(th.a[i]))
                snprintf(days[nd2++], 9, "%s", th.a[i]);
    for (int d = 0; d < nd2; d++) {
        char pdir[400];
        time_t pm, tm;
        int c, young = 0;

        snprintf(pdir, sizeof(pdir), "%s/%s", sc.photo, days[d]);
        snprintf(dir, sizeof(dir), "%s/photo/%s", sc.thumb, days[d]);
        pm = dir_mtime(pdir);
        tm = dir_mtime(dir);
        for (c = 0; c < sw_n && strcmp(sw_days[c].day, days[d]); c++)
            ;
        if (c < sw_n && pm && sw_days[c].pm == pm && sw_days[c].tm == tm)
            continue;                                   /* not changed since last time */
        if (names_read(dir, &th))
            continue;
        if (names_read(pdir, &rec))
            rec.n = 0;                                  /* there is no photo day: all its thumbnails are extra */
        for (int i = 0; i < th.n; i++)
            if (!names_has(&rec, th.a[i]) && (!strstr(th.a[i], ".new") || thumb_junk(dir, th.a[i])))
                young |= thumb_del(dir, th.a[i], &del);
        if (rmdir(dir) == 0)                            /* empty — remove */
            continue;
        if (young)                                      /* a fresh extra one — next time, do not remember the day */
            continue;
        if (c == sw_n && sw_n < (int)(sizeof(sw_days) / sizeof(sw_days[0])))
            sw_n++;
        if (c < sw_n) {
            snprintf(sw_days[c].day, sizeof(sw_days[c].day), "%s", days[d]);
            sw_days[c].pm = pm;
            sw_days[c].tm = dir_mtime(dir);             /* after own deletions */
        }
    }
    if (del)
        msg("store: deleted %lu thumbnails without recordings", del);
}

/* ---------- deletion ---------- */

static void used_count(void)                        /* under mtx */
{
    uint64_t u = 0;
    unsigned long np = 0;

    for (int i = 0; i < nv; i++)
        u += vids[i].size;
    for (int i = 0; i < nd; i++) {
        u += days[i].bytes;
        np += days[i].count;
    }
    ss.used = u;
    ss.nvid = nv;
    ss.nphoto = np;
}

/* Cache of files of day day (store thread only). */
static void dc_load(const char *day)
{
    uint64_t bytes;
    int stale;

    pthread_mutex_lock(&mtx);
    stale = !strcmp(dc_stale, day);
    if (stale)
        dc_stale[0] = '\0';
    pthread_mutex_unlock(&mtx);
    if (!stale && !strcmp(dc_day, day))
        return;
    ndc = scan_day(day, &dc, &cdc, &bytes);
    snprintf(dc_day, sizeof(dc_day), "%s", day);
}

struct cand {
    int photo;                          /* 0 — video, 1 — photo */
    char name[32], day[9];
    uint32_t size;
    char key[KEY_LEN + 1];
};

/* The oldest own file with a time in the name >= min_key ("" — any). Those open for writing are skipped. */
static int oldest(const char *min_key, struct cand *c)
{
    struct cand v = { 0 }, p = { 0 };
    int have_v = 0, have_p = 0, i = 0;
    char path[400];

    for (;;) {                                      /* video: the first one not open */
        pthread_mutex_lock(&mtx);
        while (i < nv && strncmp(vids[i].name, min_key, strlen(min_key)) < 0)
            i++;
        if (i < nv) {
            snprintf(v.name, sizeof(v.name), "%s", vids[i].name);
            v.size = vids[i].size;
        }
        pthread_mutex_unlock(&mtx);
        if (!v.name[0])
            break;
        vid_path(v.name, path, sizeof(path));
        if (!vrec_file_open(path)) {
            have_v = 1;
            memcpy(v.key, v.name, KEY_LEN);
            break;
        }
        v.name[0] = '\0';
        i++;
    }

    for (;;) {                                      /* photo: the first day with files, the first file in it */
        char day[9] = "";
        int d;

        pthread_mutex_lock(&mtx);
        for (d = 0; d < nd; d++)
            if (days[d].count && strncmp(days[d].name, min_key, strlen(min_key) < 8 ? strlen(min_key) : 8) >= 0)
                break;
        if (d < nd)
            snprintf(day, sizeof(day), "%s", days[d].name);
        pthread_mutex_unlock(&mtx);
        if (!day[0])
            break;
        dc_load(day);
        if (ndc > 0) {
            have_p = 1;
            p.photo = 1;
            snprintf(p.day, sizeof(p.day), "%s", day);
            snprintf(p.name, sizeof(p.name), "%s", dc[0].name);
            p.size = dc[0].size;
            snprintf(p.key, sizeof(p.key), "%s_%.6s", day, p.name);
            break;
        }
        /* No own files in the day: remove the directory (if empty) and the day from the list. */
        snprintf(path, sizeof(path), "%s/%s", sc.photo, day);
        rmdir(path);
        pthread_mutex_lock(&mtx);
        for (d = 0; d < nd && strcmp(days[d].name, day); d++)
            ;
        if (d < nd) {
            memmove(days + d, days + d + 1, (nd - d - 1) * sizeof(*days));
            nd--;
        }
        pthread_mutex_unlock(&mtx);
    }

    if (have_p && strlen(min_key) > 8 && strcmp(p.key, min_key) < 0)
        have_p = 0;                                 /* min_key to the second */
    if (!have_v && !have_p)
        return 0;
    *c = have_v && (!have_p || strcmp(v.key, p.key) <= 0) ? v : p;
    return 1;
}

static unsigned b_vid, b_photo;                     /* in one pass: how many were deleted */
static uint64_t b_bytes;
static char b_firstp[48], b_lastp[48];

static int remove_cand(const struct cand *c, const char *why)
{
    char path[400], shown[48];

    if (c->photo) {
        snprintf(path, sizeof(path), "%s/%s/%s", sc.photo, c->day, c->name);
        snprintf(shown, sizeof(shown), "photo/%s/%s", c->day, c->name);
    } else {
        vid_path(c->name, path, sizeof(path));
        vid_shown(c->name, shown, sizeof(shown));
    }
    if (unlink(path) && errno != ENOENT) {
        msg("store: cannot delete %s: %s", path, strerror(errno));
        pthread_mutex_lock(&mtx);
        ss.errors++;
        pthread_mutex_unlock(&mtx);
        return -1;
    }
    if (sc.thumb && sc.thumb[0]) {                  /* thumbnail: errors are not counted, it may not exist */
        if (c->photo) {
            snprintf(path, sizeof(path), "%s/photo/%s/%s", sc.thumb, c->day, c->name);
        } else {
            vid_thumb(c->name, path, sizeof(path));
        }
        unlink(path);
    }
    pthread_mutex_lock(&mtx);
    if (c->photo) {
        for (int d = 0; d < nd; d++)
            if (!strcmp(days[d].name, c->day)) {
                if (days[d].count)
                    days[d].count--;
                days[d].bytes = days[d].bytes > c->size ? days[d].bytes - c->size : 0;
                if (!days[d].count) {               /* the day is over: remove the directory if there are no foreign files in it */
                    snprintf(path, sizeof(path), "%s/%s", sc.photo, c->day);
                    rmdir(path);
                    if (sc.thumb && sc.thumb[0]) {
                        snprintf(path, sizeof(path), "%s/photo/%s", sc.thumb, c->day);
                        rmdir(path);
                    }
                    memmove(days + d, days + d + 1, (nd - d - 1) * sizeof(*days));
                    nd--;
                }
                break;
            }
    } else {
        for (int i = 0; i < nv; i++)
            if (!strcmp(vids[i].name, c->name)) {
                memmove(vids + i, vids + i + 1, (nv - i - 1) * sizeof(*vids));
                nv--;
                /* last segment of the day: remove the day directories (rmdir will not delete them with foreign files) */
                if (!(i > 0 && !strncmp(vids[i - 1].name, c->name, 8)) &&
                    !(i < nv && !strncmp(vids[i].name, c->name, 8))) {
                    snprintf(path, sizeof(path), "%s/%.8s", sc.video, c->name);
                    rmdir(path);
                    if (sc.thumb && sc.thumb[0]) {
                        snprintf(path, sizeof(path), "%s/video/%.8s", sc.thumb, c->name);
                        rmdir(path);
                    }
                }
                break;
            }
    }
    ss.deleted++;
    ss.deleted_bytes += c->size;
    snprintf(ss.last, sizeof(ss.last), "%s", shown);
    used_count();
    pthread_mutex_unlock(&mtx);
    if (c->photo && ndc > 0 && !strcmp(dc[0].name, c->name)) {
        memmove(dc, dc + 1, (ndc - 1) * sizeof(*dc));
        ndc--;
    }
    b_bytes += c->size;
    if (c->photo) {
        if (!b_photo)
            snprintf(b_firstp, sizeof(b_firstp), "%s", shown);
        b_photo++;
        snprintf(b_lastp, sizeof(b_lastp), "%s", shown);
    } else {
        b_vid++;
        msg("store: deleted %s (%.1f MB, %s)", shown, c->size / (double)MB, why);
    }
    return 0;
}

static void batch_report(const char *why)
{
    if (!b_vid && !b_photo)
        return;
    if (b_photo)
        msg("store: %s: deleted %u photos (%s ... %s)", why, b_photo, b_firstp, b_lastp);
    msg("store: %s: deleted %u files (%u videos, %u photos), %.1f MB", why, b_vid + b_photo, b_vid, b_photo,
        b_bytes / (double)MB);
    b_vid = b_photo = 0;
    b_bytes = 0;
}

static int space(uint64_t *total, uint64_t *freeb)
{
    struct statvfs v;

    if (statvfs(sc.base, &v))
        return -1;
    *total = (uint64_t)v.f_blocks * v.f_frsize;
    *freeb = (uint64_t)v.f_bavail * v.f_frsize;
    rdonly = access(sc.base, W_OK) && errno == EROFS;  /* f_flag of statvfs stays without ST_RDONLY on ST426 */
    return 0;
}

static uint64_t used_now(void)
{
    uint64_t u;

    pthread_mutex_lock(&mtx);
    u = ss.used;
    pthread_mutex_unlock(&mtx);
    return u;
}

static const char *policy_name(int p)
{
    return p == POLICY_ALL ? "all" : p == POLICY_STOP ? "stop" : p == POLICY_PHOTO ? "photo" : "oldest";
}

/* One pass: retention period, then the threshold (free space and quota) according to the policy. */
static void check(int was_enospc)
{
    static double nothing_left_t;
    static int was_rdonly;
    uint64_t total, freeb, need, lim = (uint64_t)sc.max_rec_mb * MB, res = sc.reserve;
    uint64_t lres = res < lim / 2 ? res : lim / 2;  /* margin under the quota: no more than half of the limit */
    struct cand c;
    int over;

    if (space(&total, &freeb)) {
        msg("store: statvfs %s: %s", sc.base, strerror(errno));
        return;
    }
    need = (uint64_t)sc.min_free_mb * MB;
    if (total / 100 * sc.min_free_pct > need)
        need = total / 100 * sc.min_free_pct;

    if (rdonly != was_rdonly) {
        was_rdonly = rdonly;
        if (rdonly)
            msg("store: %s is mounted read-only (file system error?), nothing can be recorded; check the card", sc.base);
        else
            msg("store: %s is writable again", sc.base);
    }
    if (rdonly) {                                   /* nothing can be deleted either: only report it */
        pthread_mutex_lock(&mtx);
        ss.total = total;
        ss.freeb = freeb;
        ss.need = need;
        used_count();
        snprintf(ss.state, sizeof(ss.state), "readonly");
        pthread_mutex_unlock(&mtx);
        return;
    }

    if (sc.keep_days && time(NULL) > 1700000000) {  /* the clock is set */
        time_t t = time(NULL) - (time_t)sc.keep_days * 86400;
        char cut[KEY_LEN + 1];
        struct tm tm;

        localtime_r(&t, &tm);
        snprintf(cut, sizeof(cut), "%04d%02d%02d_%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                 tm.tm_hour, tm.tm_min, tm.tm_sec);
        while (oldest(SANE_YEAR, &c) && strcmp(c.key, cut) < 0 && !stopping)
            if (remove_cand(&c, "older than keep_days"))
                break;
        batch_report("keep_days");
    }

    space(&total, &freeb);
    over = freeb < need || (lim && used_now() > lim) || was_enospc;
    if (over && sc.policy == POLICY_OLDEST) {
        const char *why = was_enospc && freeb >= need ? "write error, no space" :
                          freeb < need ? "free space below threshold" : "max_rec_mb reached";
        uint64_t used_target = lim - lres;

        while (!stopping && (freeb < need + res || (lim && used_now() > used_target))) {
            if (!oldest("", &c)) {
                if (now_sec() - nothing_left_t > 60) {
                    nothing_left_t = now_sec();
                    msg("store: %s, but no own recordings left to delete (free %.0f MB, need %.0f MB)", why,
                        freeb / (double)MB, need / (double)MB);
                }
                break;
            }
            if (remove_cand(&c, why))
                break;
            space(&total, &freeb);
        }
        batch_report(why);
    } else if (over && sc.policy == POLICY_ALL) {
        msg("store: %s: full_policy=all, deleting all recordings", freeb < need || was_enospc ? "no free space" :
            "max_rec_mb reached");
        while (!stopping && oldest("", &c))
            if (remove_cand(&c, "full_policy=all"))
                break;
        batch_report("full_policy=all");
        space(&total, &freeb);
    }
    if (sc.policy == POLICY_STOP || sc.policy == POLICY_PHOTO) {
        if (over && !vfull) {
            vfull = 1;
            msg("store: %s: full_policy=%s, video recording paused (RTSP goes on)%s; free %.0f MB, need %.0f MB, "
                "recordings %.0f MB", freeb < need || was_enospc ? "partition full" : "max_rec_mb reached",
                policy_name(sc.policy), sc.policy == POLICY_PHOTO ? ", photos go on" : "",
                freeb / (double)MB, need / (double)MB, used_now() / (double)MB);
        } else if (!over && vfull && freeb >= need + res && (!lim || used_now() + lres <= lim)) {
            vfull = 0;
            msg("store: space available again (free %.0f MB), recording resumed", freeb / (double)MB);
        }
    } else if (vfull) {
        vfull = 0;
        msg("store: full_policy=%s, recording resumed", policy_name(sc.policy));
    }
    full = vfull && (sc.policy == POLICY_STOP || freeb < PHOTO_FLOOR || was_enospc);

    pthread_mutex_lock(&mtx);
    ss.total = total;
    ss.freeb = freeb;
    ss.need = need;
    used_count();
    /* The oldest is among recordings with a time: 1970... files (from before the clock was set) go separately, undated_*. */
    ss.oldest[0] = '\0';
    ss.undated_v = 0;
    ss.undated_p = 0;
    {
        int v = 0, d = 0;

        while (v < nv && strncmp(vids[v].name, SANE_YEAR, 4) < 0)
            v++;
        ss.undated_v = v;
        for (; d < nd && strncmp(days[d].name, SANE_YEAR, 4) < 0; d++)
            ss.undated_p += days[d].count;
        while (d < nd && !days[d].count)
            d++;
        if (v < nv)
            vid_shown(vids[v].name, ss.oldest, sizeof(ss.oldest));
        if (d < nd && (v == nv || strncmp(days[d].name, vids[v].name, 8) < 0))
            snprintf(ss.oldest, sizeof(ss.oldest), "photo/%s/", days[d].name);
    }
    snprintf(ss.state, sizeof(ss.state), "%s", full ? "full" : vfull ? "video_full" : over ? "cleaning" : "ok");
    pthread_mutex_unlock(&mtx);
}

/* ---------- on-the-fly settings (HTTP API) ----------
 * /tmp/vrec.store: key=value lines — min_free_mb, min_free_pct, max_rec_mb, keep_days, full_policy (vrec.conf is already
 * written by the API), rescan=1 — rescan from the SD card (the API deleted recordings). Checked on every pass (once in CHECK_SEC). */
static int store_cmd(void)
{
    char line[128], *v;
    int rescan_now = 0;
    FILE *f = fopen(STORE_CMD, "r");

    if (!f)
        return 0;
    pthread_mutex_lock(&mtx);
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!(v = strchr(line, '=')))
            continue;
        *v++ = '\0';
        if (!strcmp(line, "min_free_mb"))
            sc.min_free_mb = atoi(v);
        else if (!strcmp(line, "min_free_pct"))
            sc.min_free_pct = atoi(v);
        else if (!strcmp(line, "max_rec_mb"))
            sc.max_rec_mb = atoi(v);
        else if (!strcmp(line, "keep_days"))
            sc.keep_days = atoi(v);
        else if (!strcmp(line, "full_policy"))
            sc.policy = !strcmp(v, "all") ? POLICY_ALL : !strcmp(v, "stop") ? POLICY_STOP :
                        !strcmp(v, "photo") ? POLICY_PHOTO : POLICY_OLDEST;
        else if (!strcmp(line, "rescan"))
            rescan_now = 1;
    }
    pthread_mutex_unlock(&mtx);
    fclose(f);
    unlink(STORE_CMD);
    msg("store: settings: min_free %d MB / %d%%, max_rec_mb %d, keep_days %d, full_policy %s%s", sc.min_free_mb,
        sc.min_free_pct, sc.max_rec_mb, sc.keep_days, policy_name(sc.policy), rescan_now ? ", rescan" : "");
    return rescan_now ? 2 : 1;
}

static void *store_thread(void *arg)
{
    double last_scan, last_sweep;

    (void)arg;
    migrate_flat();
    rescan();
    thumb_sweep();
    last_scan = last_sweep = now_sec();
    pthread_mutex_lock(&mtx);
    used_count();
    msg("store: %s: %d videos, %lu photos in %d days, %.0f MB; free threshold %d MB / %d%%, max_rec_mb %d, "
        "keep_days %d, full_policy %s, reserve %.0f MB", sc.base, ss.nvid, ss.nphoto, nd, ss.used / (double)MB,
        sc.min_free_mb, sc.min_free_pct, sc.max_rec_mb, sc.keep_days, policy_name(sc.policy),
        sc.reserve / (double)MB);
    pthread_mutex_unlock(&mtx);
    for (;;) {
        struct timespec ts;
        int was_enospc;

        pthread_mutex_lock(&mtx);
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += CHECK_SEC;
        while (!kicked && !stopping)
            if (pthread_cond_timedwait(&cond, &mtx, &ts))
                break;
        kicked = 0;
        was_enospc = enospc;
        enospc = 0;
        pthread_mutex_unlock(&mtx);
        if (stopping)
            break;
        /* With full_policy=stop space is freed from outside (by hand, over SSH): then rescans are more frequent. */
        if (store_cmd() == 2) {
            rescan();
            thumb_sweep();
            last_scan = last_sweep = now_sec();
        } else if (now_sec() - last_scan >= (full || vfull ? RESCAN_FULL_SEC : RESCAN_SEC)) {
            int sweep = now_sec() - last_sweep >= RESCAN_SEC;

            rescan();
            if (sweep) {                                /* with stop rescans are more frequent, thumbnails as usual */
                thumb_sweep();
                last_sweep = now_sec();
            }
            last_scan = now_sec();
        }
        check(was_enospc);
    }
    return NULL;
}

/* ---------- from outside ---------- */

int store_start(const struct store_cfg *c)
{
    pthread_condattr_t ca;

    sc = *c;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&cond, &ca);
    pthread_condattr_destroy(&ca);
    snprintf(ss.state, sizeof(ss.state), "scanning");
    if (pthread_create(&th, NULL, store_thread, NULL)) {
        msg("store: pthread_create failed, no free space control");
        return -1;
    }
    th_on = 1;
    return 0;
}

void store_stop(void)
{
    if (!th_on)
        return;
    pthread_mutex_lock(&mtx);
    stopping = 1;
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&mtx);
    pthread_join(th, NULL);
    th_on = 0;
}

void store_kick(int is_enospc)
{
    pthread_mutex_lock(&mtx);
    kicked = 1;
    if (is_enospc) {
        enospc = 1;
        ss.errors++;
    }
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&mtx);
}

int store_full(void)
{
    return full;
}

int store_video_full(void)
{
    return vfull;
}

void store_video_closed(const char *path)
{
    const char *n = base_name(path);
    uint32_t sz;

    if (!th_on || !video_name(n))
        return;
    sz = file_size(path);
    pthread_mutex_lock(&mtx);
    vids_put(n, sz);
    if (scanning && npend < (int)(sizeof(pend) / sizeof(pend[0]))) {
        snprintf(pend[npend].name, sizeof(pend[npend].name), "%s", n);
        pend[npend++].size = sz;
    }
    used_count();
    pthread_mutex_unlock(&mtx);
}

/* path — <photo>/<YYYYMMDD>/<name>.jpg */
void store_photo_saved(const char *path)
{
    const char *n = base_name(path);
    char day[9];
    uint32_t sz;
    int d;

    if (!th_on || n - path < 9 || !photo_name(n))
        return;
    memcpy(day, n - 9, 8);
    day[8] = '\0';
    if (!day_name(day))
        return;
    sz = file_size(path);
    pthread_mutex_lock(&mtx);
    for (d = 0; d < nd && strcmp(days[d].name, day) < 0; d++)
        ;
    if (d == nd || strcmp(days[d].name, day)) {
        if (grow((void **)&days, &cd, nd, sizeof(*days)) == 0) {
            memmove(days + d + 1, days + d, (nd - d) * sizeof(*days));
            memset(&days[d], 0, sizeof(days[d]));
            snprintf(days[d].name, sizeof(days[d].name), "%s", day);
            nd++;
        } else {
            d = -1;
        }
    }
    if (d >= 0) {
        days[d].count++;
        days[d].bytes += sz;
        days[d].mtime = 0;                          /* re-read this day at the next rescan */
    }
    snprintf(dc_stale, sizeof(dc_stale), "%s", day);
    used_count();
    pthread_mutex_unlock(&mtx);
}

/* Photo from renamed to to (clock set): subtract from day from, add to day to. */
void store_photo_renamed(const char *from, const char *to)
{
    const char *n = base_name(from);
    uint32_t sz = file_size(to);

    if (!th_on || n - from < 9)
        return;
    pthread_mutex_lock(&mtx);
    for (int d = 0; d < nd; d++)
        if (!strncmp(days[d].name, n - 9, 8) && days[d].count) {
            days[d].count--;                        /* the rescan will remove an empty day from the list */
            days[d].bytes = days[d].bytes > sz ? days[d].bytes - sz : 0;
            days[d].mtime = 0;
            break;
        }
    pthread_mutex_unlock(&mtx);
    store_photo_saved(to);
}

void store_json(FILE *f)
{
    struct json j;

    pthread_mutex_lock(&mtx);
    json_open(&j, f);
    json_obj(&j, NULL);
    json_str_kv(&j, "state", th_on ? ss.state : "off");
    json_str_kv(&j, "dir", sc.base ? sc.base : "");
    json_num(&j, "total_mb", ss.total / (double)MB, 0);
    json_num(&j, "free_mb", ss.freeb / (double)MB, 0);
    json_num(&j, "need_mb", ss.need / (double)MB, 0);
    json_num(&j, "used_mb", ss.used / (double)MB, 1);
    json_int(&j, "max_rec_mb", sc.max_rec_mb);
    json_int(&j, "min_free_mb", sc.min_free_mb);
    json_int(&j, "min_free_pct", sc.min_free_pct);
    json_int(&j, "keep_days", sc.keep_days);
    json_str_kv(&j, "policy", policy_name(sc.policy));
    json_bool(&j, "full", full);
    json_bool(&j, "video_full", vfull);
    json_int(&j, "videos", ss.nvid);
    json_uint(&j, "photos", ss.nphoto);
    json_int(&j, "undated_videos", ss.undated_v);
    json_uint(&j, "undated_photos", ss.undated_p);
    json_str_kv(&j, "oldest", ss.oldest);
    json_uint(&j, "deleted", ss.deleted);
    json_num(&j, "deleted_mb", ss.deleted_bytes / (double)MB, 1);
    json_str_kv(&j, "last_deleted", ss.last);
    json_uint(&j, "write_errors", ss.errors);
    json_end(&j);
    pthread_mutex_unlock(&mtx);
}
