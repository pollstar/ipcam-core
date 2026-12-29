/* Zone monitoring (ROADMAP_SD 5.15): motion and people in given polygons of the frame.
 *
 * Zones are in ZONES_CONF (custom/app/zones.conf, written by the HTTP API, format — zones_parse below). Points are in % of the
 * sensor frame without zoom, like privacy masks (osd.c) and the NPU frame. The file is reread on the fly (by mtime, once a second).
 *
 * Motion — a map from hal_motion (record_thread() in record.c): the frame is divided into a grid of
 * MS_COLS × MS_ROWS, each cell has a motion level 0..5 set by the platform
 * (on V851SE — from the encoder's MotionSearch macroblock counters, on ST426 — from bgm.ko). Here
 * the levels are only compared with the zone sensitivity. A cell belongs to a zone if its centre
 * (through the zoom crop — in the frame without zoom) is inside the polygon.
 *
 * People — NPU boxes (npu.c → zones_boxes): a person is in a zone if the "feet" point (middle of the box's bottom side) is inside.
 * A box at the bottom edge of the frame is clipped — the feet are below the frame: the point is taken at FEET_MAX, otherwise it would lie on the border of a zone
 * drawn down to the bottom, and a person right next to the camera would not fall into it.
 *
 * Zone event: a trigger (by mode: motion — at least need cells move in the zone for min_frames frames in a row;
 * person — a person in the zone; motion+person — a person and motion not older than BOTH_WINDOW) starts an event if
 * cooldown s have passed since the end of the previous one; it ends after hold s without triggers. At the start — a log line, a photo
 * (photo=1), event recording (rec_mode=2, event.c), an entry in EVENTS_JSON; at the end — a log line.
 *
 * The detector is muted while the picture changes by itself (zones_mute): pipeline start, PTZ travel and PTZ_GRACE after it, zoom steps,
 * lamp and ISP profile switching. A main sensor zone with @pan,tilt moves with the scene when the head turns:
 * shift — (position − at) × kx, ky (ptz_pan_shift, ptz_tilt_shift in vrec.conf, measured 2026-11-19). PTZ travel mutes both sensors — the motors shake the body and gun sees the shift too. A main sensor zone with a PTZ preset (1..8) is active only while the head
 * stands at that preset (and at its zoom step), otherwise it is off.
 *
 * State — ZONES_JSON once every WRITE_SEC: grid (motion level of each cell), zoom crop, zones.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


#include "core/ipcam.h"

#define ZONES_MAX 8
#define ZONE_PTS 8
#define ZONE_NAME 48
#define EVENTS_MAX 50
#define CELLS (MS_COLS * MS_ROWS)
#define PERSON_HOLD 1.5                 /* s: a person is "in the zone" after an NPU run where their feet were in it */
#define FEET_MAX 0.97f                  /* the "feet" point no lower than this fraction of the sensor frame */
#define MOTION_FRESH 0.5                /* s: motion (min_frames in a row) counts as current */
#define BOTH_WINDOW 2.0                 /* motion+person: motion no older than */
#define PTZ_GRACE 3.0                   /* s after PTZ travel */
#define START_MUTE 3.0                  /* s after the first pipeline frame: AE, white balance */
#define WRITE_SEC 0.5
#define PRESET_TOL 2                    /* steps: head is "at the preset" */
#define ZONES_JSON "/tmp/vrec.zones.json"
#define EVENTS_JSON "/tmp/vrec.events.json"
#define ONVIF_EV_DIR "/tmp/onvif/events" /* 5.38: flag file present — ONVIF event is active (custom/onvif.sh, onvif_notify_server) */

enum { Z_MOTION, Z_PERSON, Z_BOTH };
static const char *const mode_name[] = { "motion", "person", "motion+person" };
static const char *const src_name[] = { "main", "gun" };

/* Sensitivity 1..5: thresholds of shares (%) intra+large_mv, intra+large+small, large_sad and the default cells in a zone.
 * 3 — the encoder thresholds (sample_MotionDetect). */
/* How many cells of a zone must move at each sensitivity (1..5).
 * The thresholds by which a cell gets its level are in the HAL: the platform measures in its own units
 * (encoder MotionSearch, bgm.ko), they cannot be compared across platforms. */
static const struct { int cells; } SENS[5] = { { 3 }, { 2 }, { 2 }, { 1 }, { 1 } };

struct zone {
    int src, on, mode, sens, preset;
    int np;
    float px[ZONE_PTS], py[ZONE_PTS];   /* fractions of the frame without zoom at head position at_pan, at_tilt */
    float ex[ZONE_PTS], ey[ZONE_PTS];   /* the same now: shifted following the scene (head turn) */
    int at, at_pan, at_tilt;            /* at — position at which it was drawn (only main with PTZ) */
    float ox, oy;                       /* shift ex - px */
    char name[ZONE_NAME];
    /* preset from ptz.conf */
    int p_ok, p_pan, p_tilt, p_zoom;
    /* state */
    unsigned char in[CELLS];            /* grid cells inside the zone at the current crop */
    int ncell, cells, run, valid, warned;
    double motion_t, person_t, trig_t, start_t, end_t, seen_t;
    int active, peak, person, supp_on, ev;   /* ev — event index in the ring, -1 — none */
    unsigned long count, suppressed;
};

struct event {
    unsigned id;
    int zone, src, peak, person, active;
    time_t wall;                        /* start, wall clock time */
    double start, dur;
    char name[ZONE_NAME];
    char photo[160];
};

static struct {
    pthread_mutex_t mtx;
    int on;                             /* zones_start done */
    struct zone z[ZONES_MAX];
    int nz;
    int min_frames, hold, cooldown, photo, min_cells;
    char error[160];                    /* zones.conf error */
    time_t conf_mtime, ptz_mtime;
    off_t conf_size;
    int conf_seen;                      /* the file existed (0 — no file) */
    float view[2][4];                   /* encoder crop in fractions of the frame without zoom */
    float sens_fr[2][4];                /* frame of the current sensor (NPU) in fractions of the frame without zoom */
    int geom_dirty;
    unsigned char lv[2][CELLS];         /* motion level of a cell: 0 — none, 1..5 — visible starting from this sensitivity */
    double frame_t[2], mute_until[2];
    int started[2];
    struct event ev[EVENTS_MAX];
    int ev_head, ev_n;                  /* ring: ev_head — next slot */
    unsigned ev_id;
    int ev_dirty;
    double write_t, check_t;
    const char *conf, *presets;
    int rec_mode;
    float kx, ky;                       /* scene shift in the frame per pan / tilt step, frame fractions; 0 — zones do not move */
    int pos_ok, pan, tilt;              /* last head position when it was standing still */
} zs = {
    .mtx = PTHREAD_MUTEX_INITIALIZER, .min_frames = 2, .hold = 5, .cooldown = 10, .photo = 1,
    .view = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 } }, .sens_fr = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 } },
};

/* ---------- zone file ---------- */

static int inside(const struct zone *z, float x, float y)
{
    int c = 0;

    for (int i = 0, j = z->np - 1; i < z->np; j = i++)
        if ((z->ey[i] > y) != (z->ey[j] > y) &&
            x < (z->ex[j] - z->ex[i]) * (y - z->ey[i]) / (z->ey[j] - z->ey[i]) + z->ex[i])
            c = !c;
    return c;
}

/* Zone following the scene: the head turned away from at_pan, at_tilt — the polygon shifts by the same number of frame
 * fractions (linearly: lens distortion at the edges is ignored). Under zs.mtx. 1 — shift changed. */
static int zone_follow(struct zone *z)
{
    float ox = 0, oy = 0;

    if (z->at && zs.pos_ok) {
        ox = (zs.pan - z->at_pan) * zs.kx;
        oy = (zs.tilt - z->at_tilt) * zs.ky;
    }
    if (ox == z->ox && oy == z->oy && z->ex[0] == z->px[0] + ox)
        return 0;
    z->ox = ox;
    z->oy = oy;
    for (int i = 0; i < z->np; i++) {
        z->ex[i] = z->px[i] + ox;
        z->ey[i] = z->py[i] + oy;
    }
    return 1;
}

static int name_ok(const char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == '"' || *s == '\\' || *s == '{' || *s == '}')
            return 0;
    return 1;
}

static int parse_int(const char *s, int lo, int hi, int *v)
{
    char *e;
    long n = strtol(s, &e, 10);

    if (!*s || *e || n < lo || n > hi)
        return -1;
    *v = (int)n;
    return 0;
}

/* "x,y;x,y;..." in % → fractions. */
static int parse_points(char *s, struct zone *z)
{
    char *save = NULL, *t;

    z->np = 0;
    for (t = strtok_r(s, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *e;
        double x = strtod(t, &e), y;

        if (*e != ',' || z->np >= ZONE_PTS)
            return -1;
        y = strtod(e + 1, &e);
        if (*e || x < 0 || x > 100 || y < 0 || y > 100)
            return -1;
        z->px[z->np] = (float)(x / 100);
        z->py[z->np] = (float)(y / 100);
        z->np++;
    }
    return z->np >= 3 ? 0 : -1;
}

/* Parsing zones.conf. Lines (# — comment):
 *   min_frames N   1..25    frames in a row with motion in the zone
 *   hold N         1..600   s without triggers — end of the event
 *   cooldown N     0..3600  s after the end of an event during which no new one starts in this zone
 *   photo 0|1               photo at the start of an event
 *   min_cells N    0..144   cells with motion in the zone; 0 — by the zone sensitivity
 *   zone <main|gun> <on 0|1> <motion|person|motion+person> <sensitivity 1..5> <preset 0..8> [@pan,tilt] <x,y;x,y;...> [name]
 * Points — % of the frame without zoom, 3..8 points; @pan,tilt (main only) — head position in steps at which they are given:
 * on a turn the zone moves with the scene (zone_follow), without it it stays put in the frame; name — up to 47 UTF-8 bytes without " \ { }. Up to 8 zones.
 * Result — 0; otherwise -1 and err. */
static int zones_parse(FILE *f, struct zone *z, int *nz, int set[5], char *err, size_t elen)
{
    char line[512];
    int ln = 0;

    *nz = 0;
    while (fgets(line, sizeof(line), f)) {
        char *k, *v, *save = NULL;
        int iv;

        ln++;
        if (!strchr(line, '\n') && strlen(line) == sizeof(line) - 1) {  /* otherwise the tail would be parsed as a line */
            snprintf(err, elen, "line %d: longer than %d bytes", ln, (int)sizeof(line) - 2);
            return -1;
        }
        line[strcspn(line, "\r\n")] = '\0';
        k = strtok_r(line, " \t", &save);
        if (!k || k[0] == '#')
            continue;
        if (strcmp(k, "zone")) {
            static const char *const keys[] = { "min_frames", "hold", "cooldown", "photo", "min_cells" };
            static const int lo[] = { 1, 1, 0, 0, 0 }, hi[] = { 25, 600, 3600, 1, CELLS };
            int i;

            v = strtok_r(NULL, " \t", &save);
            for (i = 0; i < 5 && strcmp(k, keys[i]); i++)
                ;
            if (i == 5) {
                snprintf(err, elen, "line %d: unknown key '%s'", ln, k);
                return -1;
            }
            if (!v || parse_int(v, lo[i], hi[i], &iv)) {
                snprintf(err, elen, "line %d: %s: need %d..%d", ln, k, lo[i], hi[i]);
                return -1;
            }
            set[i] = iv;
            continue;
        }
        {
            struct zone *n = &z[*nz];
            char *f_src = strtok_r(NULL, " \t", &save), *f_on = strtok_r(NULL, " \t", &save);
            char *f_mode = strtok_r(NULL, " \t", &save), *f_sens = strtok_r(NULL, " \t", &save);
            char *f_pre = strtok_r(NULL, " \t", &save), *f_pts = strtok_r(NULL, " \t", &save), *f_at = NULL;
            char *f_name;

            if (f_pts && f_pts[0] == '@') {     /* @pan,tilt — head position at which the zone was drawn */
                f_at = f_pts + 1;
                f_pts = strtok_r(NULL, " \t", &save);
            }
            f_name = save ? save + strspn(save, " \t") : NULL;

            if (*nz >= ZONES_MAX) {
                snprintf(err, elen, "line %d: more than %d zones", ln, ZONES_MAX);
                return -1;
            }
            memset(n, 0, sizeof(*n));
            n->ev = -1;
            if (!f_pts) {
                snprintf(err, elen, "line %d: zone <main|gun> <0|1> <mode> <sensitivity> <preset> <points> [name]", ln);
                return -1;
            }
            if (!strcmp(f_src, "main"))
                n->src = 0;
            else if (!strcmp(f_src, "gun"))
                n->src = 1;
            else {
                snprintf(err, elen, "line %d: sensor '%s' (main or gun)", ln, f_src);
                return -1;
            }
            if (parse_int(f_on, 0, 1, &n->on)) {
                snprintf(err, elen, "line %d: on: 0 or 1", ln);
                return -1;
            }
            for (n->mode = 0; n->mode < 3 && strcmp(f_mode, mode_name[n->mode]); n->mode++)
                ;
            if (n->mode == 3) {
                snprintf(err, elen, "line %d: mode '%s' (motion, person or motion+person)", ln, f_mode);
                return -1;
            }
            if (parse_int(f_sens, 1, 5, &n->sens)) {
                snprintf(err, elen, "line %d: sensitivity: 1..5", ln);
                return -1;
            }
            if (parse_int(f_pre, 0, 8, &n->preset) || (n->src == 1 && n->preset)) {
                snprintf(err, elen, "line %d: preset: 0..8 (gun: 0, it does not turn)", ln);
                return -1;
            }
            if (f_at) {
                char *e;

                n->at_pan = (int)strtol(f_at, &e, 10);
                if (*e == ',')
                    n->at_tilt = (int)strtol(e + 1, &e, 10);
                if (*e || f_at[0] == ',' || n->src != 0 || n->at_pan < 0 || n->at_pan > 8191 || n->at_tilt < 0 ||
                    n->at_tilt > 8191) {
                    snprintf(err, elen, "line %d: @pan,tilt: head position in steps (main only)", ln);
                    return -1;
                }
                n->at = 1;
            }
            if (parse_points(f_pts, n)) {
                snprintf(err, elen, "line %d: points: 3..%d of x,y in %% separated by ';'", ln, ZONE_PTS);
                return -1;
            }
            memcpy(n->ex, n->px, sizeof(n->ex));
            memcpy(n->ey, n->py, sizeof(n->ey));
            if (f_name) {
                size_t l = strlen(f_name);

                while (l && (f_name[l - 1] == ' ' || f_name[l - 1] == '\t'))
                    f_name[--l] = '\0';
                if (l >= ZONE_NAME || !name_ok(f_name)) {
                    snprintf(err, elen, "line %d: name: up to %d bytes, no \" \\ { }", ln, ZONE_NAME - 1);
                    return -1;
                }
                snprintf(n->name, sizeof(n->name), "%s", f_name);
            }
            if (!n->name[0])
                snprintf(n->name, sizeof(n->name), "%d", *nz + 1);
            (*nz)++;
        }
    }
    if (ferror(f)) {                    /* not end of file: the remaining zones were not read */
        snprintf(err, elen, "read error: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static void zone_json(struct json *j, const struct zone *z)
{
    json_obj(j, NULL);
    json_str_kv(j, "src", src_name[z->src]);
    json_int(j, "on", z->on);
    json_str_kv(j, "mode", mode_name[z->mode]);
    json_int(j, "sens", z->sens);
    json_int(j, "preset", z->preset);
    if (z->at) {
        json_arr(j, "at");
        json_int(j, NULL, z->at_pan);
        json_int(j, NULL, z->at_tilt);
        json_arr_end(j);
    } else {
        json_null(j, "at");
    }
    json_str_kv(j, "name", z->name);
    json_arr(j, "points");
    for (int i = 0; i < z->np; i++) {
        json_arr(j, NULL);
        json_num(j, NULL, z->px[i] * 100, 1);
        json_num(j, NULL, z->py[i] * 100, 1);
        json_arr_end(j);
    }
    json_arr_end(j);
    json_end(j);
}

/* vrec -Z <file>: check and print zones JSON ({"zones":[...],...} or {"error":"..."}). Exit code — 0 or 1. */
int zones_check(const char *path)
{
    static struct zone z[ZONES_MAX];
    int nz, set[5] = { 2, 5, 10, 1, 0 };
    char err[200] = "";
    FILE *f = fopen(path, "r");
    int e = errno;                      /* before the first write to stdout: it may change errno */
    struct json j;

    json_open(&j, stdout);
    json_obj(&j, NULL);
    if (!f) {
        if (e != ENOENT)
            snprintf(err, sizeof(err), "%s", strerror(e));
        nz = 0;                         /* no file — no zones */
    } else {
        if (zones_parse(f, z, &nz, set, err, sizeof(err)) && !err[0])
            snprintf(err, sizeof(err), "bad zones file");
        fclose(f);
    }
    if (err[0]) {
        if (!f) {                       /* "<path>: <reason>" — whole path, no buffer */
            FILE *o = json_raw(&j, "error");
            const char *p;

            fputc('"', o);
            for (p = path; *p; p++) {
                if (*p == '"' || *p == '\\')
                    fputc('\\', o);
                if ((unsigned char)*p >= 0x20)
                    fputc(*p, o);
            }
            fprintf(o, ": %s\"", err);
        } else {
            json_str_kv(&j, "error", err);
        }
        json_end(&j);
        putchar('\n');
        return 1;
    }
    json_int(&j, "min_frames", set[0]);
    json_int(&j, "hold", set[1]);
    json_int(&j, "cooldown", set[2]);
    json_int(&j, "photo", set[3]);
    json_int(&j, "min_cells", set[4]);
    json_arr(&j, "zones");
    for (int i = 0; i < nz; i++)
        zone_json(&j, &z[i]);
    json_arr_end(&j);
    json_arr(&j, "grid");
    json_int(&j, NULL, MS_COLS);
    json_int(&j, NULL, MS_ROWS);
    json_arr_end(&j);
    json_end(&j);
    putchar('\n');
    return 0;
}

/* PTZ presets: lines "<slot> <pan> <tilt> <zoom> <name>" (cgi-bin/api). Under zs.mtx. */
static void presets_load(void)
{
    FILE *f = zs.presets ? fopen(zs.presets, "r") : NULL;
    char line[200];

    for (int i = 0; i < zs.nz; i++)
        zs.z[i].p_ok = 0;
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        int slot, pan, tilt, zoom = 0;

        if (sscanf(line, "%d %d %d %d", &slot, &pan, &tilt, &zoom) < 3)
            continue;
        for (int i = 0; i < zs.nz; i++)
            if (zs.z[i].preset == slot) {
                zs.z[i].p_ok = 1;
                zs.z[i].p_pan = pan;
                zs.z[i].p_tilt = tilt;
                zs.z[i].p_zoom = zoom;
            }
    }
    fclose(f);
}

/* Cells inside zones at the current crop. Under zs.mtx. */
static void cells_map(void)
{
    for (int i = 0; i < zs.nz; i++) {
        struct zone *z = &zs.z[i];
        const float *v = zs.view[z->src];

        z->ncell = 0;
        for (int c = 0; c < CELLS; c++) {
            float u = (c % MS_COLS + 0.5f) / MS_COLS, w = (c / MS_COLS + 0.5f) / MS_ROWS;

            z->in[c] = inside(z, v[0] + u * (v[2] - v[0]), v[1] + w * (v[3] - v[1]));
            z->ncell += z->in[c];
        }
    }
    zs.geom_dirty = 0;
}

static void event_end(struct zone *z, double t);

/* Reread zones.conf. Under zs.mtx. Zone state is reset (ongoing events are closed). */
static void conf_load(void)
{
    static struct zone nzn[ZONES_MAX];
    int nz = 0, set[5] = { 2, 5, 10, 1, 0 };
    char err[160] = "";
    FILE *f = fopen(zs.conf, "r");
    double t = now_sec();

    if (f) {
        int rc = zones_parse(f, nzn, &nz, set, err, sizeof(err));

        fclose(f);
        if (rc) {
            if (strcmp(err, zs.error))
                msg("zones: %s: %s, zones unchanged", zs.conf, err);
            snprintf(zs.error, sizeof(zs.error), "%s", err);
            return;
        }
    }
    for (int i = 0; i < zs.nz; i++)
        if (zs.z[i].active)
            event_end(&zs.z[i], t);
    memcpy(zs.z, nzn, nz * sizeof(nzn[0]));
    zs.nz = nz;
    zs.min_frames = set[0];
    zs.hold = set[1];
    zs.cooldown = set[2];
    zs.photo = set[3];
    zs.min_cells = set[4];
    zs.error[0] = '\0';
    presets_load();
    for (int i = 0; i < zs.nz; i++)
        zone_follow(&zs.z[i]);
    cells_map();
    {
        int on = 0;

        for (int i = 0; i < nz; i++)
            on += nzn[i].on;
        msg("zones: %d zones (%d on) from %s, hold %d s, cooldown %d s, min_frames %d", nz, on,
            f ? zs.conf : "(no file)", zs.hold, zs.cooldown, zs.min_frames);
    }
}

/* ---------- events ---------- */

/* ONVIF (5.38): onvif_notify_server watches the directory (inotify) and sends subscribers an event when
 * the file appears and disappears. motion — an event of at least one zone is active, person — such an event had a person.
 * No directory (ONVIF off) — open and unlink silently do nothing. */
static void onvif_flag(const char *name, int on)
{
    char p[64];

    snprintf(p, sizeof(p), ONVIF_EV_DIR "/%s", name);
    if (on) {
        int fd = open(p, O_WRONLY | O_CREAT, 0644);    /* the file already exists — there will be no new event */

        if (fd >= 0)
            close(fd);
    } else {
        unlink(p);
    }
}

static void onvif_flags(void)
{
    int motion = 0, person = 0;

    for (int i = 0; i < zs.nz; i++) {
        const struct zone *z = &zs.z[i];

        if (!z->active)
            continue;
        motion = 1;
        if (z->ev >= 0 && zs.ev[z->ev].person)
            person = 1;
    }
    onvif_flag("motion", motion);
    onvif_flag("person", person);
}

static void events_write(void)
{
    static double wr_log;
    FILE *f = fopen(EVENTS_JSON ".tmp", "w");
    double t = now_sec();
    struct json j;

    onvif_flags();
    if (!f)
        goto fail;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_arr(&j, "events");
    for (int k = 0; k < zs.ev_n; k++) {    /* newest first */
        const struct event *e = &zs.ev[(zs.ev_head - 1 - k + EVENTS_MAX) % EVENTS_MAX];

        json_obj(&j, NULL);
        json_uint(&j, "id", e->id);
        json_int(&j, "zone", e->zone + 1);
        json_str_kv(&j, "src", src_name[e->src]);
        json_str_kv(&j, "name", e->name);
        json_int(&j, "time", e->wall);
        json_num(&j, "dur", e->active ? t - e->start : e->dur, 1);
        json_bool(&j, "active", e->active);
        json_int(&j, "peak", e->peak);
        json_bool(&j, "person", e->person);
        json_str_kv(&j, "photo", e->photo);
        json_end(&j);
    }
    json_arr_end(&j);
    json_end(&j);
    fputc('\n', f);
    if (file_commit(f, EVENTS_JSON ".tmp", EVENTS_JSON) == 0) {
        zs.ev_dirty = 0;
        return;
    }
fail:                                   /* ev_dirty stays: the next pass writes again */
    if (msg_due(&wr_log, 10))
        msg("zones: cannot write %s (through .tmp): %s", EVENTS_JSON, strerror(errno));
}

static void event_start(struct zone *z, double t)
{
    struct event *e = &zs.ev[zs.ev_head];
    int zi = (int)(z - zs.z);

    memset(e, 0, sizeof(*e));
    e->id = ++zs.ev_id;
    e->zone = zi;
    e->src = z->src;
    e->wall = time(NULL);
    e->start = t;
    e->active = 1;
    e->peak = z->cells;
    e->person = t - z->person_t <= PERSON_HOLD;
    snprintf(e->name, sizeof(e->name), "%s", z->name);
    z->ev = zs.ev_head;
    zs.ev_head = (zs.ev_head + 1) % EVENTS_MAX;
    if (zs.ev_n < EVENTS_MAX)
        zs.ev_n++;
    for (int i = 0; i < zs.nz; i++)         /* the slot another zone was looking at is taken by a new one */
        if (&zs.z[i] != z && zs.z[i].ev == z->ev)
            zs.z[i].ev = -1;
    z->active = 1;
    z->start_t = z->trig_t = t;
    z->peak = z->cells;
    z->count++;
    z->supp_on = 0;
    zs.ev_dirty = 1;
    msg("zone %d '%s' (%s): event %u start, %s, %d of %d cells%s", zi + 1, z->name, src_name[z->src], e->id,
        mode_name[z->mode], z->cells, z->ncell, e->person ? ", person" : "");
    if (zs.photo)
        vrec_zone_photo(z->src);
    vrec_zone_seen(z->src);
    z->seen_t = t;
}

static void event_end(struct zone *z, double t)
{
    int zi = (int)(z - zs.z);

    z->active = 0;
    z->end_t = t;
    if (z->ev >= 0 && zs.ev[z->ev].active) {
        struct event *e = &zs.ev[z->ev];

        e->active = 0;
        e->dur = t - e->start;
        e->peak = z->peak;
        msg("zone %d '%s' (%s): event %u over, %.1f s, peak %d cells%s", zi + 1, z->name, src_name[z->src], e->id,
            e->dur, e->peak, e->person ? ", person" : "");
        zs.ev_dirty = 1;
    }
    z->ev = -1;
}

/* Zone trigger and timers at moment t. Under zs.mtx. */
static void zone_eval(struct zone *z, double t)
{
    int mot = t - z->motion_t <= MOTION_FRESH, per = t - z->person_t <= PERSON_HOLD, trig;

    if (!z->on || !z->valid) {
        if (z->active)
            event_end(z, t);
        return;
    }
    trig = z->mode == Z_MOTION ? mot : z->mode == Z_PERSON ? per : per && t - z->motion_t <= BOTH_WINDOW;
    if (trig) {
        if (z->active) {
            z->trig_t = t;
            if (z->cells > z->peak)
                z->peak = z->cells;
            if (per && z->ev >= 0 && !zs.ev[z->ev].person) {
                zs.ev[z->ev].person = 1;
                zs.ev_dirty = 1;
            }
            if (t - z->seen_t >= 0.5) {     /* event recording (rec_mode=2): extend */
                vrec_zone_seen(z->src);
                z->seen_t = t;
            }
        } else if (z->count && t - z->end_t < zs.cooldown) {
            if (!z->supp_on) {
                z->supp_on = 1;
                z->suppressed++;
            }
        } else {
            event_start(z, t);
        }
    } else {
        z->supp_on = 0;
    }
    if (z->active && t - z->trig_t >= zs.hold)
        event_end(z, t);
}

/* ---------- input: encoder, NPU, muting ---------- */

void zones_motion(int src, const unsigned char *cells, int cols, int rows)
{
    int n = cols * rows;
    double t = now_sec();
    int muted;

    if (!zs.on || src < 0 || src > 1)
        return;
    pthread_mutex_lock(&zs.mtx);
    if (!zs.started[src]) {
        zs.started[src] = 1;
        if (zs.mute_until[src] < t + START_MUTE)
            zs.mute_until[src] = t + START_MUTE;
    }
    if (ptz_moving())                       /* the motors shake the whole body: gun sees "motion" too (2026-11-19) */
        for (int i = 0; i < 2; i++)
            if (zs.mute_until[i] < t + PTZ_GRACE)
                zs.mute_until[i] = t + PTZ_GRACE;
    if (zs.geom_dirty)
        cells_map();
    zs.frame_t[src] = t;
    for (int c = 0; c < CELLS; c++)
        zs.lv[src][c] = c < n ? cells[c] : 0;   /* level 0..5 already set by the HAL */
    muted = t < zs.mute_until[src];
    for (int i = 0; i < zs.nz; i++) {
        struct zone *z = &zs.z[i];
        int cnt = 0, need;

        if (z->src != src)
            continue;
        for (int c = 0; c < CELLS; c++)
            cnt += z->in[c] && zs.lv[src][c] >= 6 - z->sens;
        z->cells = muted ? 0 : cnt;
        need = zs.min_cells ? zs.min_cells : SENS[z->sens - 1].cells;
        if (!muted && cnt >= need) {
            if (++z->run >= zs.min_frames)
                z->motion_t = t;
        } else {
            z->run = 0;
        }
        zone_eval(z, t);
    }
    pthread_mutex_unlock(&zs.mtx);
}

void zones_boxes(int src, const float (*r)[4], int n)
{
    double t = now_sec();

    if (!zs.on || src < 0 || src > 1)
        return;
    pthread_mutex_lock(&zs.mtx);
    if (t >= zs.mute_until[src]) {
        const float *s = zs.sens_fr[src];

        for (int b = 0; b < n; b++) {       /* feet: middle of the bottom side → frame without zoom */
            float x = s[0] + (r[b][0] + r[b][2]) / 2 * (s[2] - s[0]), fy = r[b][3] < FEET_MAX ? r[b][3] : FEET_MAX,
                  y = s[1] + fy * (s[3] - s[1]);

            for (int i = 0; i < zs.nz; i++)
                if (zs.z[i].src == src && inside(&zs.z[i], x, y))
                    zs.z[i].person_t = t;
        }
    }
    for (int i = 0; i < zs.nz; i++)
        if (zs.z[i].src == src)
            zone_eval(&zs.z[i], t);
    pthread_mutex_unlock(&zs.mtx);
}

void zones_mute(int src, double sec)
{
    double t = now_sec() + sec;

    pthread_mutex_lock(&zs.mtx);
    for (int i = 0; i < 2; i++)
        if ((src < 0 || src == i) && zs.mute_until[i] < t)
            zs.mute_until[i] = t;
    pthread_mutex_unlock(&zs.mtx);
}

void zones_geom(int src, const float view[4], const float sensor[4])
{
    if (src < 0 || src > 1)
        return;
    pthread_mutex_lock(&zs.mtx);
    memcpy(zs.view[src], view, sizeof(zs.view[src]));
    memcpy(zs.sens_fr[src], sensor, sizeof(zs.sens_fr[src]));
    zs.geom_dirty = 1;
    pthread_mutex_unlock(&zs.mtx);
}

void zones_photo_done(int src, const char *path)
{
    pthread_mutex_lock(&zs.mtx);
    for (int k = 0; k < zs.ev_n; k++) {     /* last event of this sensor without a photo */
        struct event *e = &zs.ev[(zs.ev_head - 1 - k + EVENTS_MAX) % EVENTS_MAX];

        if (e->src == src) {
            if (!e->photo[0]) {
                snprintf(e->photo, sizeof(e->photo), "%s", path);
                zs.ev_dirty = 1;
            }
            break;
        }
    }
    pthread_mutex_unlock(&zs.mtx);
}

void zones_photo_renamed(const char *from, const char *to)
{
    pthread_mutex_lock(&zs.mtx);
    for (int k = 0; k < zs.ev_n; k++) {
        struct event *e = &zs.ev[(zs.ev_head - 1 - k + EVENTS_MAX) % EVENTS_MAX];

        if (!strcmp(e->photo, from)) {
            snprintf(e->photo, sizeof(e->photo), "%s", to);
            zs.ev_dirty = 1;
        }
    }
    pthread_mutex_unlock(&zs.mtx);
}

int zones_active(int src)
{
    int a = 0;

    pthread_mutex_lock(&zs.mtx);
    for (int i = 0; i < zs.nz; i++)
        a |= zs.z[i].src == src && zs.z[i].active;
    pthread_mutex_unlock(&zs.mtx);
    return a;
}

/* ---------- main thread ---------- */

static void state_write(double t)
{
    FILE *f = fopen(ZONES_JSON ".tmp", "w");
    struct json j;

    if (!f)
        return;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_int(&j, "t", time(NULL));
    json_arr(&j, "grid");
    json_int(&j, NULL, MS_COLS);
    json_int(&j, NULL, MS_ROWS);
    json_arr_end(&j);
    json_bool(&j, "rec", zs.rec_mode == 2);
    json_arr(&j, "shift");
    json_num(&j, NULL, zs.kx, 6);
    json_num(&j, NULL, zs.ky, 6);
    json_arr_end(&j);
    if (zs.pos_ok) {
        json_arr(&j, "pos");
        json_int(&j, NULL, zs.pan);
        json_int(&j, NULL, zs.tilt);
        json_arr_end(&j);
    } else {
        json_null(&j, "pos");
    }
    json_str_kv(&j, "error", zs.error);
    for (int s = 0; s < 2; s++) {
        char lv[CELLS + 1];

        if (t - zs.frame_t[s] > 2) {        /* no frames with MotionSearch (pipeline not running) */
            json_null(&j, src_name[s]);
            continue;
        }
        json_obj(&j, src_name[s]);
        json_num(&j, "mute", zs.mute_until[s] > t ? zs.mute_until[s] - t : 0.0, 1);
        json_arr(&j, "view");
        for (int c = 0; c < 4; c++)
            json_num(&j, NULL, zs.view[s][c], 4);
        json_arr_end(&j);
        for (int c = 0; c < CELLS; c++)     /* cell motion level — a digit */
            lv[c] = '0' + zs.lv[s][c];
        lv[CELLS] = '\0';
        json_str_kv(&j, "lv", lv);
        json_end(&j);
    }
    json_arr(&j, "zones");
    for (int i = 0; i < zs.nz; i++) {
        const struct zone *z = &zs.z[i];

        json_obj(&j, NULL);
        json_int(&j, "id", i + 1);
        json_str_kv(&j, "src", src_name[z->src]);
        json_str_kv(&j, "name", z->name);
        json_bool(&j, "on", z->on);
        json_bool(&j, "valid", z->valid);
        json_bool(&j, "active", z->active);
        json_int(&j, "cells", z->cells);
        json_int(&j, "ncell", z->ncell);
        json_int(&j, "need", zs.min_cells ? zs.min_cells : SENS[z->sens - 1].cells);
        json_bool(&j, "person", t - z->person_t <= PERSON_HOLD);
        json_num(&j, "since", z->active ? t - z->start_t : 0.0, 1);
        json_uint(&j, "count", z->count);
        json_uint(&j, "suppressed", z->suppressed);
        json_arr(&j, "off");
        json_num(&j, NULL, z->ox, 4);
        json_num(&j, NULL, z->oy, 4);
        json_arr_end(&j);
        json_end(&j);
    }
    json_arr_end(&j);
    json_end(&j);
    fputc('\n', f);
    file_commit(f, ZONES_JSON ".tmp", ZONES_JSON);
}

/* Every 200 ms (vrec main thread): zone file, presets, whether a zone is active, timers, state files. */
void zones_tick(void)
{
    double t = now_sec();
    struct stat sb;
    int pan = 0, tilt = 0, still, grade;

    if (!zs.on)
        return;
    pthread_mutex_lock(&zs.mtx);
    if (t - zs.check_t >= 1) {
        int seen = stat(zs.conf, &sb) == 0;

        zs.check_t = t;
        if (seen != zs.conf_seen || (seen && (sb.st_mtime != zs.conf_mtime || sb.st_size != zs.conf_size))) {
            zs.conf_seen = seen;
            zs.conf_mtime = seen ? sb.st_mtime : 0;
            zs.conf_size = seen ? sb.st_size : 0;
            conf_load();
        }
        if (zs.presets && stat(zs.presets, &sb) == 0 && sb.st_mtime != zs.ptz_mtime) {
            zs.ptz_mtime = sb.st_mtime;
            presets_load();
        }
    }
    still = ptz_pos(&pan, &tilt);
    grade = vrec_zoom_grade();
    if (still && (!zs.pos_ok || pan != zs.pan || tilt != zs.tilt)) {   /* the head stopped at a new place: zones follow the scene */
        int moved = 0;

        zs.pos_ok = 1;
        zs.pan = pan;
        zs.tilt = tilt;
        for (int i = 0; i < zs.nz; i++)
            moved |= zone_follow(&zs.z[i]);
        if (moved)
            cells_map();
    }
    for (int i = 0; i < zs.nz; i++) {
        struct zone *z = &zs.z[i];
        int v = !z->preset || (z->p_ok && still && abs(pan - z->p_pan) <= PRESET_TOL &&
                               abs(tilt - z->p_tilt) <= PRESET_TOL && (!grade || !z->p_zoom || grade == z->p_zoom));

        if (z->preset && !z->p_ok && !z->warned) {
            z->warned = 1;
            msg("zone %d '%s': PTZ preset %d not saved, zone is off", i + 1, z->name, z->preset);
        }
        if (v != z->valid && z->preset)
            msg("zone %d '%s': %s", i + 1, z->name, v ? "head at its preset, zone on" : "head left its preset, zone off");
        z->valid = v;
        zone_eval(z, t);
    }
    if (zs.ev_dirty)
        events_write();
    if (t - zs.write_t >= WRITE_SEC) {
        zs.write_t = t;
        state_write(t);
    }
    pthread_mutex_unlock(&zs.mtx);
}

int zones_start(const char *conf, const char *presets, int rec_mode, float kx, float ky)
{
    pthread_mutex_lock(&zs.mtx);
    zs.kx = kx;
    zs.ky = ky;
    zs.conf = conf;
    zs.presets = presets;
    zs.rec_mode = rec_mode;
    zs.on = 1;
    zs.check_t = -10;
    for (int i = 0; i < ZONES_MAX; i++)
        zs.z[i].ev = -1;
    events_write();
    pthread_mutex_unlock(&zs.mtx);
    zones_tick();
    return 0;
}

void zones_stop(void)
{
    double t = now_sec();

    pthread_mutex_lock(&zs.mtx);
    for (int i = 0; i < zs.nz; i++)
        if (zs.z[i].active)
            event_end(&zs.z[i], t);
    if (zs.ev_dirty)
        events_write();
    zs.on = 0;
    unlink(ZONES_JSON);
    pthread_mutex_unlock(&zs.mtx);
}
