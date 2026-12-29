/*
 * OSD (ROADMAP_SD 5.28): date, time, custom text and video state on the picture — overlay on the encoder channel
 * (hal_overlay_*).
 *
 * The encoder (VE) overlays the picture while encoding the frame, no CPU is spent per frame: once a second the OSD thread
 * draws the lines into an ARGB1555 buffer and gives it to hal_overlay_update, the encoder copies the buffer to itself (on V851SE —
 * updateOverlayParam). Each channel has its own region (H.264 main and gun, JPEG photo): channels have different frame
 * sizes, a font to match and their own values (resolution, bitrate, file).
 *
 * What to show — osd_items, a comma-separated list:
 *   time — date and time (osd_time_fmt, strftime), text — osd_text, res — frame size, fps — frames per second
 *   over the last second, kbps — bitrate over the last second, rec — recording: REC (a file is being written), WAIT (event
 *   recording, no people; or recording is stopped, the partition is full), NOREC (recording is off), file — file name.
 * Line 1 is time and text, line 2 the rest. An empty line is not drawn.
 *   boxes — people boxes from the NPU (npu.c) on each sensor: outlines on its VI (up to BOX_MAX, hal_box_set).
 *   Where the platform can do outlines (V851SE: ORL_RGN in VIPP), the hardware itself draws them into the VI output frame, so
 *   the boxes are in H.264 and in photos, and before the encoder's GDC zoom: the box grows with the picture, and rotation
 *   (mirror/flip) is accounted for by the driver itself. ST426 draws lines in a VPU layer on the encoder channel — the result is the same.
 *   A platform without boxes answers -1 to hal_box_set, and there are none.
 *   The NPU frame is the whole sensor frame with the same rotation, frame fractions from the NPU are converted into VI frame pixels as they are.
 *   No people — the last boxes are held for BOX_HOLD s (detection at 3 runs per second flickers).
 *
 * Each sensor has its own settings: osd, osd_items, osd_text, osd_time_fmt, osd_pos — main, the same with gun_ — gun
 * (gun has its own H.264 and photo channels, boxes on its VI). Masks are separate too: mask, gun_mask.
 * On the fly: key=value lines (the same keys, masks too) in /tmp/vrec.osd — the thread reads the file once a second, applies
 * and deletes it (that is what the HTTP API does). Regions of a sensor where something changed are recreated for the new size.
 * Debugging: boxes_test=x0,y0,x1,y1 (frame fractions) — a box for 5 s, without the NPU.
 *
 * Region size and position are multiples of 16 (align16, floor16) — a platform requirement, see hal_overlay.h.
 * The text is white with a 1 pixel black outline: readable both on a white wall and in IR.
 *
 * Locking: os.mtx is not held while vrec_osd_info is called (it takes g_smtx from core.h, and status_write
 * under g_smtx calls osd_json, which takes os.mtx).
 */
#define LOG_TAG "osd"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "core/ipcam.h"
#include "hal/hal_overlay.h"
#include "osd_font.h"

#define OSD_CMD "/tmp/vrec.osd"
#define OSD_HANDLE_BASE 100             /* region of channel ch — OSD_HANDLE_BASE + ch */
#define OSD_MAX_CH 4
#define OSD_MARGIN 16                   /* margin from the frame edge, a multiple of 16 */
#define OSD_PAD 2                       /* padding around the text for the outline */
#define OSD_GAP 2                       /* between lines */
#define OSD_LINES 2
#define OSD_LINE_MAX 256                /* UTF-8 bytes */
#define OSD_CHARS_MAX 96                /* characters per line */

#define PX_CLEAR 0x0000                 /* transparent */
#define PX_TEXT  0xFFFF                 /* white, visible */
#define PX_EDGE  0x8000                 /* black, visible */

static const char *const item_names[] = { "time", "text", "res", "fps", "kbps", "rec", "file", "boxes" };
#define NITEMS (sizeof(item_names) / sizeof(item_names[0]))
static const char *const pos_names[] = { "tl", "tr", "bl", "br" };

#define MASK_REG 48                     /* mask rectangles per channel (platform limit) */

struct ovl {
    int known, on;                      /* known — the channel exists (osd_attach), on — the region is created */
    int hd;                             /* overlay handle from hal_overlay_create; -1 — none */
    int ch, src, w, h;                  /* src — pipeline (vrec_osd_info), w x h — frame */
    int x, y, bw, bh, nch;              /* region and how many characters fit in a line */
    const struct osd_font *f;
    uint16_t *buf;
    char last[OSD_LINES][OSD_LINE_MAX]; /* drawn lines: do not touch the region without changes */
    int zoomed;                         /* channel with GDC zoom of the main sensor: masks go through the crop */
    int ncov;                           /* how many mask rectangles are set now */
    int cx[MASK_REG], cy[MASK_REG], cw[MASK_REG], chh[MASK_REG];  /* where they are (channel frame pixels) */
    int cdirty;                         /* the mask is not set: masks_follow will retry */
    int cfail;                          /* failed covers_sync in a row: the first goes to the log; after MASK_FAST_TRIES —
                                         * retry once a second instead of every MASK_MOVE_US */
    double ctry_t;                      /* last covers_sync */
};

#define MASK_MAX 4                      /* shapes per pipeline */
#define SHAPE_PTS 8                     /* polygon vertices */

struct shape {
    int n;                              /* vertices; a rectangle has 4 */
    float p[SHAPE_PTS][2];              /* x, y — fractions of the unzoomed frame (at head position at_pan, at_tilt) */
    int at, at_pan, at_tilt;            /* at — @pan,tilt is given: the main mask follows the scene when the head turns */
};

#define MASK_LAG 0.45                   /* s: margin during a move = axis speed × this much (polling 0.15 + frame delay) */
#define MASK_MIN_STEPS 5                /* margin on the moving axis is no less than this, steps */
#define MASK_MOVE_GRACE 0.5             /* s after a stop: the margin is still kept (the frame lags behind the counter) */
#define MASK_FAST_TRIES 5               /* frequent retries of a failed region, then once a second */
#define MASK_MOVE_US 150000             /* polling of the head position with @ masks (the start of a move wakes earlier: ptz_wait) */
#define MASK_RECOVER 3.0                /* s: the position is known again — @ masks follow the scene only if it has held
                                         * this long in a row: bursts of SPI failures do not make the frame blink every second */

struct maskset {
    int n;
    struct shape s[MASK_MAX];
    char str[384];                      /* as in vrec.conf */
};

#define BOX_MAX 8                       /* boxes per pipeline: the drivers take no more, and there is no such scene anyway */
#define BOX_HOLD 1.0                    /* s: hold boxes without new detections */

struct boxes {
    int on, src, vipp, w, h;            /* on — boxes are set up on VI; src — pipeline (0 main, 1 gun) */
    int hw;                             /* the platform can do outlines (hal_box_set); 0 — we draw with an overlay */
    int n;                              /* boxes shown now; x, y, bw, bh — where (VI frame pixels) */
    int x[BOX_MAX], y[BOX_MAX], bw[BOX_MAX], bh[BOX_MAX];
    double last_seen;
};

static struct {
    struct osd_cfg c[2];                /* per pipeline: 0 main, 1 gun */
    struct ovl ov[OSD_MAX_CH];
    struct boxes bx[2];                 /* per pipeline */
    struct maskset mk[2];               /* masks per pipeline (mask, gun_mask) */
    float crop[2][4];                   /* GDC zoom crop in fractions of the unzoomed frame (x0, y0, x1, y1) */
    float kx, ky;                       /* scene shift in the frame per pan / tilt step (frame fractions); 0 — masks do not move */
    int pos_ok, pan, tilt;              /* head position for main masks with @ (last known) */
    int moving;                         /* axis bits (1 pan, 2 tilt) that are moving or have just stopped: margin */
    float mpan, mtilt;                  /* margin of this move per axis, steps (from the measured speed) */
    double poll_t;                      /* previous position poll */
    int unknown;                        /* position unknown (start, homing, PTZ failure during a move): @ masks cover the whole frame */
    double stop_t;                      /* when the head stopped */
    double unk_move_t;                  /* last poll with a move while the position was unknown */
    float vmax;                         /* maximum axis speed, steps/s: margin on the first poll of a move */
    int shift_set;                      /* osd_mask_ptz was called: before it mask_shift in vrec.json is null */
    double bad_t;                       /* last poll with an unknown position (MASK_RECOVER) */
    double unk_log;                     /* log of the "unknown / following the scene" change — no more than once in 10 s */
    int unk_quiet;                      /* changes without a message; 1+ — the current state is not in the log yet */
    pthread_mutex_t mtx;
    pthread_t th;
    int th_on;
    volatile int stop;
} os = { .mtx = PTHREAD_MUTEX_INITIALIZER, .crop = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 } } };

static int align16(int v) { return (v + 15) & ~15; }
static int floor16(int v) { return v < 0 ? 0 : v & ~15; }

int osd_pos_parse(const char *s)
{
    for (int i = 0; i < 4; i++)
        if (!strcmp(s, pos_names[i]))
            return i;
    return -1;
}

int osd_items_parse(const char *s)
{
    int bits = 0;

    while (*s) {
        size_t n = strcspn(s, ",");
        unsigned i;

        for (i = 0; i < NITEMS && !(strlen(item_names[i]) == n && !strncmp(s, item_names[i], n)); i++)
            ;
        if (i == NITEMS)
            return -1;
        bits |= 1 << i;
        s += n;
        if (*s == ',')
            s++;
    }
    return bits;
}

/* Next UTF-8 character from *s (advances *s), 0 — end of string, -1 — invalid sequence
 * (*s advances by a byte). 1..3 bytes only: the font has no characters beyond U+FFFF. */
static int utf8_next(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    int c, n;

    if (!p[0])
        return 0;
    if (p[0] < 0x80) {
        *s += 1;
        return p[0];
    }
    if ((p[0] & 0xE0) == 0xC0) {
        c = p[0] & 0x1F;
        n = 1;
    } else if ((p[0] & 0xF0) == 0xE0) {
        c = p[0] & 0x0F;
        n = 2;
    } else {
        *s += 1;
        return -1;
    }
    for (int i = 1; i <= n; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *s += 1;
            return -1;
        }
        c = c << 6 | (p[i] & 0x3F);
    }
    if (c < (n == 1 ? 0x80 : 0x800)) {      /* overlong encoding */
        *s += 1;
        return -1;
    }
    *s += n + 1;
    return c;
}

/* Glyph of character c in the font or -1 (osd_cp[] in ascending order). */
static int glyph_index(int c)
{
    int lo = 0, hi = OSD_NGLYPHS - 1;

    while (lo <= hi) {
        int mid = (lo + hi) / 2;

        if (osd_cp[mid] == c)
            return mid;
        if (osd_cp[mid] < c)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static int utf8_len(const char *s)
{
    int n = 0;

    while (utf8_next(&s))
        n++;
    return n;
}

/* UTF-8, only characters from the font (ASCII, Cyrillic, №, °), without " \\ { }. The ban remains from the time when
 * cgi-bin/api extracted objects from vrec.json with sed; now jsonfilter is there (ROADMAP_SD 5.46), the characters could be allowed —
 * together with the hint on the page and the README. */
int osd_text_check(const char *s)
{
    int c;

    while ((c = utf8_next(&s)) != 0)
        if (c < 0x20 || glyph_index(c) < 0 || c == '"' || c == '\\' || c == '{' || c == '}')
            return -1;
    return 0;
}

static void items_str(int bits, char *out, size_t len)
{
    out[0] = '\0';
    for (unsigned i = 0; i < NITEMS; i++)
        if (bits & (1 << i))
            snprintf(out + strlen(out), len - strlen(out), "%s%s", out[0] ? "," : "", item_names[i]);
}

static void add(char *line, const char *s)
{
    size_t n = strlen(line);

    snprintf(line + n, OSD_LINE_MAX - n, "%s%s", n ? "  " : "", s);
}

/* Lines for pipeline src by the settings c. Without os.mtx (vrec_osd_info takes g_smtx). */
static void compose(const struct osd_cfg *c, int src, char lines[OSD_LINES][OSD_LINE_MAX])
{
    struct osd_info in;
    char s[OSD_LINE_MAX];
    time_t t = time(NULL);
    struct tm tm;

    lines[0][0] = lines[1][0] = '\0';
    if (c->items & OSD_I_TIME) {
        localtime_r(&t, &tm);
        if (strftime(s, sizeof(s), c->time_fmt, &tm))
            add(lines[0], s);
    }
    if ((c->items & OSD_I_TEXT) && c->text[0])
        add(lines[0], c->text);
    if (!(c->items & (OSD_I_RES | OSD_I_FPS | OSD_I_KBPS | OSD_I_REC | OSD_I_FILE)))
        return;
    memset(&in, 0, sizeof(in));
    vrec_osd_info(src, &in);
    if (c->items & OSD_I_RES) {
        snprintf(s, sizeof(s), "%dx%d", in.w, in.h);
        add(lines[1], s);
    }
    if (c->items & OSD_I_FPS) {
        snprintf(s, sizeof(s), "%dfps", in.fps);
        add(lines[1], s);
    }
    if (c->items & OSD_I_KBPS) {
        snprintf(s, sizeof(s), "%dkbit/s", in.kbps);
        add(lines[1], s);
    }
    if (c->items & OSD_I_REC)
        add(lines[1], in.rec == 2 ? "REC" : in.rec == 1 ? "WAIT" : "NOREC");
    if ((c->items & OSD_I_FILE) && in.file[0])
        add(lines[1], in.file);
}

/* Line width in characters with a margin: line 2 changes (bitrate, file), the region is for the longest one. */
static void max_chars(const struct osd_cfg *c, char lines[OSD_LINES][OSD_LINE_MAX], int n[OSD_LINES])
{
    static const int item_max[] = { 0, 0, 9, 5, 11, 5, 25 };    /* 1920x1080, 15fps, 16384kbit/s, NOREC, 20261118_003956_gun_99.ts */

    n[0] = lines[0][0] ? utf8_len(lines[0]) + 2 : 0;           /* +2: %B, %A and the like can be longer */
    n[1] = 0;
    for (unsigned i = 2; i < 7; i++)                            /* res..file; boxes is not text */
        if (c->items & (1 << i))
            n[1] += (n[1] ? 2 : 0) + item_max[i];
}

/* Line 1 is empty (time and text not selected) — line 2 is drawn first. */
static void pack(char lines[OSD_LINES][OSD_LINE_MAX])
{
    if (!lines[0][0]) {
        memcpy(lines[0], lines[1], OSD_LINE_MAX);
        lines[1][0] = '\0';
    }
}

/* Font by frame height: 1080 — 16x32, 576..720 — 12x24, less — 8x16. */
static const struct osd_font *pick_font(int h)
{
    int want = h >= 1000 ? 32 : h >= 540 ? 24 : 16;

    for (unsigned i = 0; i < OSD_NFONTS; i++)
        if (osd_fonts[i].h == want)
            return &osd_fonts[i];
    return &osd_fonts[0];
}

static void draw_line(struct ovl *o, const char *s, int top, int right)
{
    const struct osd_font *f = o->f;
    int gi[OSD_CHARS_MAX], n = 0, c, x0, x, y, dx, dy, left;

    while (n < o->nch && n < OSD_CHARS_MAX && (c = utf8_next(&s)) != 0)
        gi[n++] = (c = glyph_index(c)) >= 0 ? c : glyph_index('?');
    left = right ? o->bw - OSD_PAD - n * f->w : OSD_PAD;
    /* Two passes: first the outline around all text pixels, then the text itself on top. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < n; i++) {
            const uint16_t *g = f->rows + gi[i] * f->h;

            x0 = left + i * f->w;
            for (y = 0; y < f->h; y++) {
                for (x = 0; x < f->w; x++) {
                    if (!(g[y] & (0x8000 >> x)))
                        continue;
                    if (pass) {
                        o->buf[(top + y) * o->bw + x0 + x] = PX_TEXT;
                        continue;
                    }
                    for (dy = -1; dy <= 1; dy++)
                        for (dx = -1; dx <= 1; dx++)
                            o->buf[(top + y + dy) * o->bw + x0 + x + dx] = PX_EDGE;
                }
            }
        }
    }
}

static int push(struct ovl *o, char lines[OSD_LINES][OSD_LINE_MAX])
{
    int top = OSD_PAD;

    for (int i = 0; i < o->bw * o->bh; i++)
        o->buf[i] = PX_CLEAR;
    for (int l = 0; l < OSD_LINES && top + o->f->h + OSD_PAD <= o->bh; l++) {
        draw_line(o, lines[l], top, os.c[o->src].pos & 1);
        top += o->f->h + OSD_GAP;
    }
    if (hal_overlay_update(o->hd, o->buf, o->bw, o->bh)) {
        msg("osd: venc %d: hal_overlay_update failed", o->ch);
        return -1;
    }
    memcpy(o->last, lines, sizeof(o->last));
    return 0;
}

static void unbuild(struct ovl *o)
{
    if (!o->on)
        return;
    hal_overlay_destroy(o->hd);
    o->hd = -1;
    free(o->buf);
    o->buf = NULL;
    o->on = 0;
}

/* Create a region for lines (already computed without os.mtx). Under os.mtx. */
static int build(struct ovl *o, char lines[OSD_LINES][OSD_LINE_MAX])
{
    const struct osd_cfg *c = &os.c[o->src];
    int n[OSD_LINES], nl, wmax;

    if (!c->on || !c->items)
        return 0;
    max_chars(c, lines, n);
    nl = (n[0] > 0) + (n[1] > 0);
    if (!nl)
        return 0;                       /* only text, and it is empty */
    o->f = pick_font(o->h);
    wmax = floor16(o->w - 2 * OSD_MARGIN);
    o->bw = align16((n[0] > n[1] ? n[0] : n[1]) * o->f->w + 2 * OSD_PAD);
    if (o->bw > wmax)
        o->bw = wmax;
    o->nch = (o->bw - 2 * OSD_PAD) / o->f->w;
    o->bh = align16(nl * o->f->h + (nl - 1) * OSD_GAP + 2 * OSD_PAD);
    o->x = c->pos & 1 ? floor16(o->w - o->bw - OSD_MARGIN) : OSD_MARGIN;
    o->y = c->pos & 2 ? floor16(o->h - o->bh - OSD_MARGIN) : OSD_MARGIN;
    o->buf = malloc(o->bw * o->bh * 2);
    if (!o->buf) {
        msg("osd: venc %d: no memory", o->ch);
        return -1;
    }
    pack(lines);
    memset(o->last, 0, sizeof(o->last));

    o->hd = hal_overlay_create(HAL_OVL_VENC, o->ch, o->x, o->y, o->bw, o->bh);
    if (o->hd < 0) {
        msg("osd: venc %d: hal_overlay_create(%dx%d at %d,%d) failed", o->ch, o->bw, o->bh, o->x, o->y);
        goto fail;
    }
    /* Put the picture right after setup: the platform may not draw an empty region at all
     * (in Allwinner MPP that is mbDraw — attach without SetBitMap gives a blank patch, not transparency). */
    if (push(o, lines)) {
        hal_overlay_destroy(o->hd);
        o->hd = -1;
        goto fail;
    }
    o->on = 1;
    if (o->ch < 2)                                  /* the JPEG channel is created for every snapshot (up to 5 per second) */
        msg("osd: venc %d: %dx%d at %d,%d, font %dx%d, %d lines of %d chars", o->ch, o->bw, o->bh, o->x, o->y,
        o->f->w, o->f->h, nl, o->nch);
    return 0;
fail:
    free(o->buf);
    o->buf = NULL;
    return -1;
}

/* ---------- privacy masks: COVER_RGN on the encoder channel ---------- */

/* A mask is a rectangle "x0,y0,x1,y1" or a polygon "p:x,y,x,y,..." (3..8 vertices), in % of the unzoomed frame;
 * a tail "@pan,tilt" is the head position (PTZ steps) at which the mask was drawn: the main mask then follows the scene,
 * shift (position − at) × kx, ky (ptz_pan_shift, ptz_tilt_shift — the same as for zones, zones.c). While the head moves such
 * a mask is the bounding rectangle with a margin on the moving axis: axis speed (from polls) × MASK_LAG, no less than
 * MASK_MIN_STEPS steps — the frame lags behind the step counter, and what is covered must not flash; the margin is kept for another
 * MASK_MOVE_GRACE s after the stop. Position unknown (until the first one from PTZ after start, homing, PTZ failure during a move —
 * the head could have gone anywhere) — a mask with @ covers the whole frame: with a broken PTZ the main stream is black until
 * PTZ comes back (privacy is more important than the picture). With @ the coordinates are
 * −100..200 %: a mask adjusted near the edge is not clipped. The gun head does not turn, @ has no effect there. The encoder
 * fills only rectangles that are multiples of 16, so the shape (after the zoom crop) is cut into horizontal strips:
 * for each strip, the x-extent of the shape in it, rounded outwards to 16. Adjacent strips with the same extent merge: a rectangle is
 * one region. No more than MASK_REG regions per channel (the encoder has 64 per channel including OSD); if it does not fit, strips get taller. */

static int parse_shape(const char *s, struct shape *sh, int *len)
{
    const char *p = s;
    int v[2 * SHAPE_PTS], n = 0, k;

    if (p[0] == 'p' && p[1] == ':') {
        p += 2;
        int comma = 0;                  /* trailing comma: allowed before the end or ";" (old vrec.conf), not before @ */

        while (n < 2 * SHAPE_PTS && sscanf(p, "%d%n", &v[n], &k) == 1) {
            n++;
            p += k;
            comma = *p == ',';
            if (!comma)
                break;
            p++;
        }
        if ((comma && *p == '@') || n % 2 || n < 6 || (*p && *p != ';' && *p != '@'))
            return -1;
        sh->n = n / 2;
    } else {
        if (sscanf(p, "%d,%d,%d,%d%n", &v[0], &v[1], &v[2], &v[3], &k) != 4 || (p[k] && p[k] != ';' && p[k] != '@'))
            return -1;
        p += k;
        if (v[2] <= v[0] || v[3] <= v[1])
            return -1;
        /* a rectangle is 4 vertices going round */
        v[4] = v[2], v[5] = v[3], v[6] = v[0], v[7] = v[3], v[2] = v[2], v[3] = v[1];
        n = 8;
        sh->n = 4;
    }
    sh->at = 0;
    if (*p == '@') {                    /* @pan,tilt — head position at which it was drawn: digits only */
        int a[2] = { 0, 0 };

        p++;
        for (int i = 0; i < 2; i++) {
            const char *d = p;

            while (*p >= '0' && *p <= '9' && p - d < 5)
                a[i] = a[i] * 10 + *p++ - '0';
            if (p == d || a[i] > 8191 || (i == 0 && *p++ != ','))
                return -1;
        }
        if (*p && *p != ';')
            return -1;
        sh->at_pan = a[0];
        sh->at_tilt = a[1];
        sh->at = 1;
    } else if (*p && *p != ';') {
        return -1;
    }
    /* With @ — −100..200 %: a mask partly gone past the edge on a turn and adjusted there is not clipped */
    for (int i = 0; i < n; i++)
        if (v[i] < (sh->at ? -100 : 0) || v[i] > (sh->at ? 200 : 100))
            return -1;
    for (int i = 0; i < sh->n; i++) {
        sh->p[i][0] = v[2 * i] / 100.0f;
        sh->p[i][1] = v[2 * i + 1] / 100.0f;
    }
    *len = p - s;
    return 0;
}

static int mask_parse(const char *s, struct maskset *m, int src)
{
    m->n = 0;
    while (*s) {
        int len;

        if (m->n == MASK_MAX || parse_shape(s, &m->s[m->n], &len) || (src && m->s[m->n].at))
            return -1;                  /* gun does not turn: @ on it is a typo or a copy from main */
        m->n++;
        s += len;
        if (*s == ';')
            s++;
    }
    return m->n;
}

int osd_mask_check(const char *s, int src)
{
    struct maskset m;

    return mask_parse(s, &m, src);
}

/* x-extent of the shape (pixels) in strip y0..y1: ends of the edges clipped by the strip. 0 — no shape in the strip. */
static int slab_span(const float (*pt)[2], int n, float y0, float y1, float *xa, float *xb)
{
    int hit = 0;

    for (int i = 0; i < n; i++) {
        float ax = pt[i][0], ay = pt[i][1], bx = pt[(i + 1) % n][0], by = pt[(i + 1) % n][1];
        float lo = ay < by ? ay : by, hi = ay < by ? by : ay;

        if (hi < y0 || lo > y1)
            continue;
        for (int e = 0; e < 2; e++) {
            float y = e ? (hi > y1 ? y1 : hi) : (lo < y0 ? y0 : lo);
            float x = ay == by ? (e ? (ax > bx ? ax : bx) : (ax < bx ? ax : bx)) : ax + (bx - ax) * (y - ay) / (by - ay);

            if (!hit || x < *xa)
                *xa = x;
            if (!hit || x > *xb)
                *xb = x;
            hit = 1;
        }
    }
    return hit;
}

/* Mask rectangles of channel o (channel frame pixels, multiple of 16) → r[], their count. */
static int mask_rects(const struct ovl *o, int r[][4])
{
    const struct maskset *m = &os.mk[o->src];
    float c[4] = { 0, 0, 1, 1 }, pt[SHAPE_PTS][2];
    int W = align16(o->w), H = align16(o->h), n = 0;

    if (o->zoomed)
        memcpy(c, os.crop[o->src], sizeof(c));
    for (int band = 16; band <= 512; band *= 2) {
        n = 0;
        for (int k = 0; k < m->n && n <= MASK_REG; k++) {
            const struct shape *sh = &m->s[k];
            float ymin = 1e9, ymax = -1e9;
            int first = n;

            float sp[SHAPE_PTS][2], ox = 0, oy = 0;
            int np = sh->n;

            if (sh->at && !o->src && os.pos_ok) {
                ox = (os.pan - sh->at_pan) * os.kx;
                oy = (os.tilt - sh->at_tilt) * os.ky;
            }
            for (int i = 0; i < np; i++) {
                sp[i][0] = sh->p[i][0] + ox;
                sp[i][1] = sh->p[i][1] + oy;
            }
            if (sh->at && !o->src && os.unknown) {                     /* where the scene is — unknown */
                sp[0][0] = 0, sp[0][1] = 0, sp[1][0] = 1, sp[1][1] = 0;
                sp[2][0] = 1, sp[2][1] = 1, sp[3][0] = 0, sp[3][1] = 1;
                np = 4;
            } else if (sh->at && !o->src && os.moving && (os.kx || os.ky)) {   /* during a move — rectangle with a margin */
                float x0 = sp[0][0], y0 = sp[0][1], x1 = x0, y1 = y0;
                float mx = os.moving & 1 ? os.mpan * (os.kx < 0 ? -os.kx : os.kx) : 0;
                float my = os.moving & 2 ? os.mtilt * (os.ky < 0 ? -os.ky : os.ky) : 0;

                for (int i = 1; i < np; i++) {
                    x0 = sp[i][0] < x0 ? sp[i][0] : x0;
                    x1 = sp[i][0] > x1 ? sp[i][0] : x1;
                    y0 = sp[i][1] < y0 ? sp[i][1] : y0;
                    y1 = sp[i][1] > y1 ? sp[i][1] : y1;
                }
                x0 -= mx, x1 += mx, y0 -= my, y1 += my;
                sp[0][0] = x0, sp[0][1] = y0, sp[1][0] = x1, sp[1][1] = y0;
                sp[2][0] = x1, sp[2][1] = y1, sp[3][0] = x0, sp[3][1] = y1;
                np = 4;
            }
            for (int i = 0; i < np; i++) {
                pt[i][0] = (sp[i][0] - c[0]) / (c[2] - c[0]) * o->w;
                pt[i][1] = (sp[i][1] - c[1]) / (c[3] - c[1]) * o->h;
                ymin = pt[i][1] < ymin ? pt[i][1] : ymin;
                ymax = pt[i][1] > ymax ? pt[i][1] : ymax;
            }
            for (int y = floor16(ymin < 0 ? 0 : (int)ymin); y < ymax && y < H; y += band) {
                float xa, xb;
                int a, b;

                if (!slab_span((const float (*)[2])pt, np, y, y + band, &xa, &xb) || xb <= 0 || xa >= o->w)
                    continue;
                a = floor16(xa < 0 ? 0 : (int)xa);
                b = align16((int)(xb + 0.999f));
                b = b > W ? W : b < a + 16 ? a + 16 : b;
                if (n > first && r[n - 1][0] == a && r[n - 1][2] == b && r[n - 1][3] == y) {
                    r[n - 1][3] = y + band > H ? H : y + band;      /* same width — extend downwards */
                    continue;
                }
                if (n == MASK_REG) {
                    n++;                    /* did not fit: taller strips */
                    break;
                }
                r[n][0] = a;
                r[n][1] = y;
                r[n][2] = b;
                r[n][3] = y + band > H ? H : y + band;
                n++;
            }
        }
        if (n <= MASK_REG)
            return n;
    }
    return MASK_REG;
}

/* Bring the channel masks in line with the masks and crop. Under os.mtx.
 *
 * The whole list goes in one hal_mask_set: the region pool that used to be here (create,
 * hide the extra ones, move the changed ones) is a peculiarity of Allwinner MPP, where each
 * rectangle is a separate COVER_RGN. For the HAL it is one call, so the pool degenerated into the comparison
 * "the list has not changed — do not bother the platform". */
static void covers_sync(struct ovl *o)
{
    int r[MASK_REG + 1][4], n = mask_rects(o, r), bad = 0;
    int rects[MASK_REG * 4];
    int same = (n == o->ncov);

    for (int i = 0; i < n; i++) {
        int x = r[i][0], y = r[i][1], w = r[i][2] - r[i][0], h = r[i][3] - r[i][1];

        if (same && (x != o->cx[i] || y != o->cy[i] || w != o->cw[i] || h != o->chh[i]))
            same = 0;
        rects[i * 4] = x;
        rects[i * 4 + 1] = y;
        rects[i * 4 + 2] = w;
        rects[i * 4 + 3] = h;
    }
    if (same && !o->cdirty)
        return;                         /* nothing changed: do not touch the platform */

    if (hal_mask_set(o->ch, rects, n)) {
        bad = 1;                        /* part of the mask is not covered: retry even with the head still */
    } else {
        for (int i = 0; i < n; i++) {
            o->cx[i] = rects[i * 4];
            o->cy[i] = rects[i * 4 + 1];
            o->cw[i] = rects[i * 4 + 2];
            o->chh[i] = rects[i * 4 + 3];
        }
        o->ncov = n;
    }
    /* Failure — retry (masks_retry): the first MASK_FAST_TRIES every MASK_MOVE_US, then once a second; logged are
     * the first failure of a series and the recovery. */
    o->cdirty = bad;
    o->ctry_t = now_sec();
    if (bad) {
        if (!o->cfail)
            msg("osd: venc %d: hal_mask_set(%d rects) failed (will retry)", o->ch, n);
        o->cfail++;
    } else if (o->cfail) {
        msg("osd: venc %d: mask in place after %d failed tries", o->ch, o->cfail);
        o->cfail = 0;
    }
}

static void covers_unbuild(struct ovl *o)
{
    if (o->ncov)
        hal_mask_set(o->ch, NULL, 0);   /* n == 0 — remove all */
    o->ncov = 0;
}

static void covers_report(const struct ovl *o)
{
    int n = o->ncov;                    /* rectangles set: no more hiding, the list is atomic */

    if (os.mk[o->src].n)
        msg("osd: venc %d: %d privacy masks -> %d regions%s", o->ch, os.mk[o->src].n, n,
            o->zoomed ? " (follow zoom)" : "");
}

/* Before osd_start: masks of pipeline src from vrec.conf (checked by osd_mask_check). */
void osd_masks_set(int src, const char *s)
{
    if (src < 0 || src > 1)
        return;
    if (mask_parse(s, &os.mk[src], src) < 0)
        os.mk[src].n = 0;
    snprintf(os.mk[src].str, sizeof(os.mk[src].str), "%s", s);
}

/* zoom.c: GDC crop of pipeline src in fractions of the unzoomed frame — shift the masks on channels with zoom. */
void osd_mask_crop(int src, float x0, float y0, float x1, float y1)
{
    if (src < 0 || src > 1 || x1 <= x0 || y1 <= y0)
        return;
    pthread_mutex_lock(&os.mtx);
    os.crop[src][0] = x0;
    os.crop[src][1] = y0;
    os.crop[src][2] = x1;
    os.crop[src][3] = y1;
    for (int i = 0; i < OSD_MAX_CH; i++)
        if (os.ov[i].known && os.ov[i].src == src && os.ov[i].zoomed)
            covers_sync(&os.ov[i]);
    pthread_mutex_unlock(&os.mtx);
}

void osd_mask_ptz(float kx, float ky, float vmax)
{
    os.kx = kx;
    os.ky = ky;
    os.vmax = vmax;
    os.shift_set = 1;
    os.unknown = kx || ky;              /* until the first known position, masks with @ cover the whole frame */
}

/* The mask is not set (the platform refused) — retry, on any sensor and without @. 1 — such a channel
 * remains: call again in MASK_MOVE_US. */
static int masks_retry(void)
{
    int left = 0;

    pthread_mutex_lock(&os.mtx);
    for (int i = 0; i < OSD_MAX_CH; i++) {
        if (os.ov[i].known && os.ov[i].cdirty &&
            (os.ov[i].cfail < MASK_FAST_TRIES || now_sec() - os.ov[i].ctry_t >= 0.9))   /* 0.9: so as not to miss the once-a-second tick */
            covers_sync(&os.ov[i]);
        left |= os.ov[i].known && os.ov[i].cdirty && os.ov[i].cfail < MASK_FAST_TRIES;   /* then once a second */
    }
    pthread_mutex_unlock(&os.mtx);
    return left;
}

/* OSD thread: main masks with @ follow the head position. 1 — there are such masks (or a region awaits a retry): call every
 * MASK_MOVE_US (a head move is short, 40 steps is 0.6 s, at once a second it may be missed altogether). */
static int masks_follow(void)
{
    int pan, tilt, r, mv, unk, any = 0;
    double t, dt;

    if (!os.kx && !os.ky)
        return masks_retry();
    r = ptz_now(&pan, &tilt);
    t = now_sec();
    pthread_mutex_lock(&os.mtx);
    for (int k = 0; k < os.mk[0].n; k++)
        any |= os.mk[0].s[k].at;
    dt = t - os.poll_t;
    os.poll_t = t;
    if (r < 0)                          /* start, homing, PTZ failure during a move: the head could have gone anywhere */
        os.bad_t = t;
    unk = r < 0 || (os.unknown && t - os.bad_t < MASK_RECOVER);   /* come back only after MASK_RECOVER in a row */
    if (unk) {
        pan = os.pan;
        tilt = os.tilt;
        mv = 0;
        if (r > 0)                      /* moving while we wait for MASK_RECOVER: on return the frame may still be from the move */
            os.unk_move_t = t;
    } else if (os.unknown && t - os.unk_move_t < MASK_MOVE_GRACE) {
        /* The position is known again, but the head was moving less than MASK_MOVE_GRACE ago: the frame is still from the move — margin on both
         * axes by the maximum speed, MASK_MOVE_GRACE from the end of the move (like a short move between polls). */
        float m = os.vmax * MASK_LAG;

        os.mpan = os.mtilt = m > MASK_MIN_STEPS ? m : MASK_MIN_STEPS;
        os.stop_t = r > 0 ? t : os.unk_move_t;
        mv = 3;
    } else if (r > 0) {                 /* margin of this move — by the highest axis speed over the move */
        float sp = dt > 0.05 && os.pos_ok ? abs(pan - os.pan) / dt * MASK_LAG : 0;
        float st = dt > 0.05 && os.pos_ok ? abs(tilt - os.tilt) / dt * MASK_LAG : 0;

        if (!os.moving) {               /* first poll of a move: the speed measurement covers an incomplete interval and is small; margin —
                                         * by the maximum axis speed (later — the larger of that and the measurement) */
            float m = os.vmax * MASK_LAG;

            os.mpan = os.mtilt = m > MASK_MIN_STEPS ? m : MASK_MIN_STEPS;
        }
        os.mpan = sp > os.mpan ? sp : os.mpan;
        os.mtilt = st > os.mtilt ? st : os.mtilt;
        os.stop_t = t;
        mv = os.moving | r;             /* the axes that were moving in this move keep the margin until the end of MASK_MOVE_GRACE */
    } else if (os.pos_ok && (pan != os.pan || tilt != os.tilt)) {
        /* The head is still, but the position differs from the previous poll: end of a move or a short move entirely between polls
         * (the OSD thread was busy with the text) — also when the margin of the previous move is still being kept. The frame still shows
         * the old scene: the axes of this move get a margin no smaller than by the maximum speed, and MASK_MOVE_GRACE
         * counts anew from this poll. The axes of the previous move keep their own if its margin has not expired. */
        float m = os.vmax * MASK_LAG;
        int old = t - os.stop_t < MASK_MOVE_GRACE ? os.moving : 0;

        if (m < MASK_MIN_STEPS)
            m = MASK_MIN_STEPS;
        if (!old) {                     /* the margin of the previous move has expired — do not drag its size into the new one */
            os.mpan = 0;
            os.mtilt = 0;
        }
        os.mpan = m > os.mpan ? m : os.mpan;
        os.mtilt = m > os.mtilt ? m : os.mtilt;
        os.stop_t = t;
        mv = old | (pan != os.pan ? 1 : 0) | (tilt != os.tilt ? 2 : 0);
    } else {
        mv = t - os.stop_t < MASK_MOVE_GRACE ? os.moving : 0;
    }
    if (any && (unk != os.unknown || os.unk_quiet)) {     /* a change is logged no more than once in 10 s, with a count */
        int n = os.unk_quiet + (unk != os.unknown);

        if (msg_due(&os.unk_log, 10)) {
            char more[48] = "";

            if (n > 1)
                snprintf(more, sizeof(more), " (%d changes since the last message)", n);
            if (unk)
                msg("osd: head position unknown (%s), privacy masks with @ cover the frame%s",
                    r == -2 ? "homing" : r < 0 ? "PTZ not ready or failed" : "waiting for it to stay known", more);
            else
                msg("osd: head at pan %d, tilt %d, privacy masks follow the scene%s", pan, tilt, more);
            os.unk_quiet = 0;
        } else {
            os.unk_quiet = n;
        }
    }
    if (unk != os.unknown || (!unk) != os.pos_ok || pan != os.pan || tilt != os.tilt || mv != os.moving) {
        os.unknown = unk;
        os.pos_ok = !unk;
        os.pan = pan;
        os.tilt = tilt;
        os.moving = mv;
        for (int i = 0; any && i < OSD_MAX_CH; i++)
            if (os.ov[i].known && os.ov[i].src == 0)
                covers_sync(&os.ov[i]);
    }
    pthread_mutex_unlock(&os.mtx);
    return masks_retry() | any;
}

int osd_attach(int ch, int src, int w, int h, int zoomed)
{
    char lines[OSD_LINES][OSD_LINE_MAX];
    struct osd_cfg c;
    struct ovl *o;
    int rc;

    if (ch < 0 || ch >= OSD_MAX_CH || src < 0 || src > 1)
        return -1;
    pthread_mutex_lock(&os.mtx);
    c = os.c[src];
    pthread_mutex_unlock(&os.mtx);
    compose(&c, src, lines);

    pthread_mutex_lock(&os.mtx);
    o = &os.ov[ch];
    unbuild(o);
    covers_unbuild(o);
    memset(o, 0, sizeof(*o));
    o->hd = -1;                         /* 0 is a valid handle, it cannot mean empty */
    o->known = 1;
    o->ch = ch;
    o->src = src;
    o->w = w;
    o->h = h;
    o->zoomed = zoomed;
    covers_sync(o);                     /* masks — with osd=0 too: this is privacy, not a text overlay */
    covers_report(o);
    rc = build(o, lines);
    pthread_mutex_unlock(&os.mtx);
    return rc;
}

/* Before the encoder channel is deleted: otherwise the platform keeps an overlay binding to a nonexistent channel. */
void osd_detach(int ch)
{
    if (ch < 0 || ch >= OSD_MAX_CH)
        return;
    pthread_mutex_lock(&os.mtx);
    unbuild(&os.ov[ch]);
    covers_unbuild(&os.ov[ch]);
    os.ov[ch].known = 0;
    pthread_mutex_unlock(&os.mtx);
}

/* Channel ch is hung (the JPEG encoder is holding a frame, photo.c): forget it without calling anything on the platform (hal_overlay_forget) —
 * a call could wait for the encoder under os.mtx and stop the OSD of all channels. The region lives until the process exits. */
void osd_forget(int ch)
{
    if (ch < 0 || ch >= OSD_MAX_CH)
        return;
    pthread_mutex_lock(&os.mtx);
    if (os.ov[ch].hd >= 0)
        hal_overlay_forget(os.ov[ch].hd);   /* do not call the platform: just release the handle */
    os.ov[ch].hd = -1;
    free(os.ov[ch].buf);
    os.ov[ch].buf = NULL;
    os.ov[ch].on = 0;
    os.ov[ch].ncov = 0;
    os.ov[ch].known = 0;
    pthread_mutex_unlock(&os.mtx);
}

/* ---------- people boxes: outlines on the VI of each sensor ---------- */

/* Line thickness. V851SE: the driver draws 2 * (thick + 1) pixels, that is 1 -> 4 px, 2 -> 6 px; on a frame below
 * 1000 lines four pixels are enough. Platforms without an outline primitive draw exactly as many pixels
 * as asked, so a thin box on a large frame is not lost. */
static int box_thick(int h) { return h >= 1000 ? 2 : 1; }

/* Set up boxes on VI vipp (virchn 0) of pipeline src, frame w x h. Called after the VI virtual channel is enabled.
 *
 * hal_box_set is needed here only to learn whether the platform can do outlines: an empty list (n == 0) draws
 * nothing, but a platform that lacks the primitive returns -1 at once. The answer is kept in b->hw: the platform does not change its
 * mind along the way, no need to ask it on every NPU run.
 *
 * -1 from hal_box_set is not a setup error: there will simply be no boxes, so we return 0 in both cases. */
int osd_attach_vi(int src, int vipp, int w, int h)
{
    struct boxes *b;

    if (src < 0 || src > 1)
        return -1;
    b = &os.bx[src];
    pthread_mutex_lock(&os.mtx);
    if (b->on) {
        pthread_mutex_unlock(&os.mtx);
        return 0;
    }
    memset(b, 0, sizeof(*b));
    b->src = src;
    b->vipp = vipp;
    b->w = w;
    b->h = h;
    b->hw = hal_box_set(HAL_OVL_VI, vipp, NULL, 0, box_thick(h)) == 0;
    b->on = 1;
    pthread_mutex_unlock(&os.mtx);
    msg("osd: boxes: vipp %d %dx%d, up to %d boxes, %s", vipp, w, h, BOX_MAX,
        b->hw ? "drawn by hardware" : "not supported by this board");
    return 0;
}

/* Before VI of pipeline src is stopped (vi_stop). */
void osd_detach_vi(int src)
{
    struct boxes *b;

    if (src < 0 || src > 1)
        return;
    b = &os.bx[src];
    pthread_mutex_lock(&os.mtx);
    if (b->on) {
        if (b->hw)
            hal_box_set(HAL_OVL_VI, b->vipp, NULL, 0, box_thick(b->h));
        b->on = 0;
    }
    pthread_mutex_unlock(&os.mtx);
}

/* Show n boxes (frame fractions x0, y0, x1, y1), remove the rest. Under os.mtx.
 *
 * The whole list goes in one hal_box_set, like the masks. Conversion of fractions to pixels stays here: the NPU gives fractions
 * of its own frame, while the VI frame may be of a different size, and rounding to even coordinates is a hardware requirement
 * (an odd coordinate in YUV420 falls between chroma samples).
 *
 * If the previous list matches the new one, the platform is not touched: the NPU calls us on every run, while the boxes
 * of a standing person do not change. */
static void boxes_apply(struct boxes *b, const float (*r)[4], int n)
{
    int rects[BOX_MAX * 4];
    int thick = box_thick(b->h), min = 4 * (thick + 1);
    int same = (n == b->n);

    for (int i = 0; i < n; i++) {
        int x = (int)(r[i][0] * b->w) & ~1;
        int y = (int)(r[i][1] * b->h) & ~1;
        int w = ((int)(r[i][2] * b->w) - x) & ~1;
        int h = ((int)(r[i][3] * b->h) - y) & ~1;

        if (w < min)                    /* a box thinner than its own line is not visible */
            w = min;
        if (h < min)
            h = min;
        if (x + w > b->w)               /* frame edge: move rather than clip, otherwise the box turns into a corner */
            x = (b->w - w) & ~1;
        if (y + h > b->h)
            y = (b->h - h) & ~1;
        if (same && (x != b->x[i] || y != b->y[i] || w != b->bw[i] || h != b->bh[i]))
            same = 0;
        rects[i * 4] = x;
        rects[i * 4 + 1] = y;
        rects[i * 4 + 2] = w;
        rects[i * 4 + 3] = h;
    }
    if (same)
        return;

    if (b->hw && hal_box_set(HAL_OVL_VI, b->vipp, rects, n, thick))
        return;                         /* not accepted: leave the list in b alone, the next run will retry */
    for (int i = 0; i < n; i++) {
        b->x[i] = rects[i * 4];
        b->y[i] = rects[i * 4 + 1];
        b->bw[i] = rects[i * 4 + 2];
        b->bh[i] = rects[i * 4 + 3];
    }
    b->n = n;
}

/* npu.c, after each run: people boxes in fractions of the NPU frame of pipeline src (the whole sensor frame). */
void osd_boxes(int src, const float (*r)[4], int n)
{
    struct boxes *b;
    double t = now_sec();

    if (src < 0 || src > 1)
        return;
    b = &os.bx[src];
    pthread_mutex_lock(&os.mtx);
    if (!b->on) {
        pthread_mutex_unlock(&os.mtx);
        return;
    }
    if (!os.c[src].on || !(os.c[src].items & OSD_I_BOXES)) {
        boxes_apply(b, NULL, 0);
    } else if (n) {
        b->last_seen = t;
        boxes_apply(b, r, n > BOX_MAX ? BOX_MAX : n);
    } else if (t - b->last_seen >= BOX_HOLD) {
        boxes_apply(b, NULL, 0);
    }
    pthread_mutex_unlock(&os.mtx);
}

static const char *const src_names[] = { "main", "gun" };

/* /tmp/vrec.osd → new settings. The result is the bits of sensors (1 << src) whose text overlays changed. */
static int osd_command(void)
{
    char line[600];
    struct osd_cfg c[2];
    FILE *f = fopen(OSD_CMD, "r");
    int v, changed = 0;

    if (!f)
        return 0;
    pthread_mutex_lock(&os.mtx);
    memcpy(c, os.c, sizeof(c));
    pthread_mutex_unlock(&os.mtx);
    while (fgets(line, sizeof(line), f)) {
        char *val = strchr(line, '='), *key = line;
        int src = 0;

        line[strcspn(line, "\r\n")] = '\0';
        if (!val)
            continue;
        *val++ = '\0';
        if (!strncmp(key, "gun_", 4)) {     /* gun_osd..., gun_mask */
            src = 1;
            key += 4;
        }
        if (!strcmp(key, "osd") && (!strcmp(val, "0") || !strcmp(val, "1"))) {
            c[src].on = val[0] == '1';
        } else if (!strcmp(key, "osd_items") && (v = osd_items_parse(val)) >= 0) {
            c[src].items = v;
        } else if (!strcmp(key, "osd_pos") && (v = osd_pos_parse(val)) >= 0) {
            c[src].pos = v;
        } else if (!strcmp(key, "osd_text") && strlen(val) < sizeof(c[src].text) && !osd_text_check(val)) {
            strcpy(c[src].text, val);
        } else if (!strcmp(key, "osd_time_fmt") && strlen(val) < sizeof(c[src].time_fmt) && !osd_text_check(val)) {
            strcpy(c[src].time_fmt, val);
        } else if (!src && !strcmp(key, "boxes_test")) {   /* debugging: box x0,y0,x1,y1 (frame fractions) for 5 s */
            float r[1][4];

            if (sscanf(val, "%f,%f,%f,%f", &r[0][0], &r[0][1], &r[0][2], &r[0][3]) == 4) {
                pthread_mutex_lock(&os.mtx);
                if (os.bx[0].on) {
                    boxes_apply(&os.bx[0], (const float (*)[4])r, 1);
                    os.bx[0].last_seen = now_sec() + 4;
                }
                pthread_mutex_unlock(&os.mtx);
                msg("osd: boxes_test %.2f,%.2f,%.2f,%.2f", r[0][0], r[0][1], r[0][2], r[0][3]);
            }
        } else if (!strcmp(key, "mask") && strlen(val) < sizeof(os.mk[0].str)) {
            struct maskset m;

            memset(&m, 0, sizeof(m));
            if (mask_parse(val, &m, src) < 0) {
                msg("osd: %s=%s: need x0,y0,x1,y1 or p:x,y,x,y,... (3..%d points), %% of the frame, up to %d, "
                    "separated by ';', optional @pan,tilt (PTZ steps 0..8191, then %% may be -100..200)", line, val,
                    SHAPE_PTS, MASK_MAX);
                continue;
            }
            strcpy(m.str, val);
            pthread_mutex_lock(&os.mtx);
            if (strcmp(m.str, os.mk[src].str)) {
                os.mk[src] = m;
                for (int i = 0; i < OSD_MAX_CH; i++) {
                    if (os.ov[i].known && os.ov[i].src == src) {
                        covers_sync(&os.ov[i]);
                        covers_report(&os.ov[i]);
                    }
                }
                msg("osd: %s -> %s", line, val[0] ? val : "none");
            }
            pthread_mutex_unlock(&os.mtx);
        } else {
            msg("osd: %s: bad line '%s=%s', ignored", OSD_CMD, line, val);
        }
    }
    fclose(f);
    unlink(OSD_CMD);
    pthread_mutex_lock(&os.mtx);
    for (int k = 0; k < 2; k++) {
        char items[64];

        if (!memcmp(&c[k], &os.c[k], sizeof(c[k])))
            continue;
        os.c[k] = c[k];
        changed |= 1 << k;
        items_str(c[k].items, items, sizeof(items));
        msg("osd: %s -> %s, items %s, pos %s", src_names[k], c[k].on ? "on" : "off", items[0] ? items : "-",
            pos_names[c[k].pos]);
    }
    pthread_mutex_unlock(&os.mtx);
    return changed;
}

static void *osd_thread(void *arg)
{
    char lines[OSD_MAX_CH][OSD_LINES][OSD_LINE_MAX];
    int src[OSD_MAX_CH], known[OSD_MAX_CH];
    struct osd_cfg c[2];
    struct timeval tv;
    unsigned mseq = 0;

    while (!os.stop) {
        int rebuild = osd_command();    /* sensor bits */
        int fast;
        long long left, end;

        pthread_mutex_lock(&os.mtx);
        memcpy(c, os.c, sizeof(c));
        for (int i = 0; i < OSD_MAX_CH; i++) {
            known[i] = os.ov[i].known;
            src[i] = os.ov[i].src;
        }
        pthread_mutex_unlock(&os.mtx);
        /* The sleep deadline is counted from the second that goes into the text: the head poll (masks_follow waits for the PTZ thread — SPI, writing to
         * the SD card) could cross a second boundary, and a deadline counted from "after the poll" would skip a second on screen. */
        gettimeofday(&tv, NULL);
        end = (tv.tv_sec + 1) * 1000000LL + 5000;
        for (int i = 0; i < OSD_MAX_CH; i++)
            if (known[i] && c[src[i]].on)
                compose(&c[src[i]], src[i], lines[i]);

        pthread_mutex_lock(&os.mtx);
        for (int k = 0; k < 2; k++)
            if ((rebuild & (1 << k)) && os.bx[k].on && !(c[k].on && (c[k].items & OSD_I_BOXES)))
                boxes_apply(&os.bx[k], NULL, 0);    /* turned off — at once, do not wait for an NPU run */
        for (int i = 0; i < OSD_MAX_CH; i++) {
            struct ovl *o = &os.ov[i];

            if (!o->known || o->known != known[i])
                continue;
            if (rebuild & (1 << o->src)) {
                unbuild(o);
                if (c[o->src].on)
                    build(o, lines[i]);
                continue;
            }
            if (!o->on)
                continue;
            pack(lines[i]);
            if (memcmp(lines[i], o->last, sizeof(o->last)))
                push(o, lines[i]);
        }
        pthread_mutex_unlock(&os.mtx);
        fast = masks_follow();          /* after the text; the time is taken earlier (covers_sync goes into the platform) */
        /* Wake right after the second changes (the deadline passed — new text at once); with @ masks, poll the head
         * in the meantime. The rest of the sleep is by the clock after each poll: subtracting MASK_MOVE_US would push the text past the second. */
        while (!os.stop) {
            gettimeofday(&tv, NULL);
            left = end - (tv.tv_sec * 1000000LL + tv.tv_usec);
            if (left <= 0)
                break;
            if (left > 1005000) {       /* the clock was set back: the deadline is no further than a second from "now" */
                end -= left - 1005000;
                left = 1005000;
            }
            if (!fast) {
                usleep(left);
                break;
            }
            /* @ masks: until the next poll, but the start of a move wakes at once (ptz_wait) — margin without waiting for a poll */
            if (!ptz_wait(&mseq, left < MASK_MOVE_US ? left : MASK_MOVE_US) && left <= MASK_MOVE_US)
                break;
            fast = masks_follow();
        }
    }
    return NULL;
}

/* Object for /tmp/vrec.json: main settings — on, items, text, time_fmt, pos, gun — the same
 * with gun_; regions — text regions on all channels, boxes, boxes_gun — boxes shown (-1 — no boxes on VI). */
void osd_json(FILE *f)
{
    static const char *const keys[2][5] = {
        { "on", "items", "text", "time_fmt", "pos" },
        { "gun_on", "gun_items", "gun_text", "gun_time_fmt", "gun_pos" },
    };
    struct json j;
    char items[64];
    int shown[2], pan = 0, tilt = 0, r = -1;

    if (os.kx || os.ky)                 /* mask_pos — by PTZ right now: the once-a-second poll of masks without @ would lag */
        r = ptz_now(&pan, &tilt);
    pthread_mutex_lock(&os.mtx);
    json_open(&j, f);
    json_obj(&j, NULL);
    for (int k = 0; k < 2; k++) {
        items_str(os.c[k].items, items, sizeof(items));
        json_int(&j, keys[k][0], os.c[k].on);
        json_str_kv(&j, keys[k][1], items);
        json_str_kv(&j, keys[k][2], os.c[k].text);
        json_str_kv(&j, keys[k][3], os.c[k].time_fmt);
        json_str_kv(&j, keys[k][4], pos_names[os.c[k].pos]);
        shown[k] = os.bx[k].on ? os.bx[k].n : -1;   /* -1 — boxes are not set up on this pipeline */
    }
    json_int(&j, "regions", os.ov[0].on + os.ov[1].on + os.ov[2].on + os.ov[3].on);
    json_int(&j, "boxes", shown[0]);
    json_int(&j, "boxes_gun", shown[1]);
    json_str_kv(&j, "mask", os.mk[0].str);
    json_str_kv(&j, "gun_mask", os.mk[1].str);
    if (os.shift_set) {                 /* main masks with @: shift per pan, tilt step; head position (null — unknown) */
        json_arr(&j, "mask_shift");
        json_num(&j, NULL, os.kx, 6);
        json_num(&j, NULL, os.ky, 6);
        json_arr_end(&j);
    } else {                            /* vrec is still starting: [0, 0] would pass for "masks do not move" (API, page) */
        json_null(&j, "mask_shift");
    }
    if (r == 0 && !os.unknown) {        /* masks are still waiting for MASK_RECOVER — unknown here too, as on the frame */
        json_arr(&j, "mask_pos");
        json_int(&j, NULL, pan);
        json_int(&j, NULL, tilt);
        json_arr_end(&j);
    } else {
        json_null(&j, "mask_pos");
    }
    json_end(&j);
    pthread_mutex_unlock(&os.mtx);
}

int osd_start(const struct osd_cfg c[2])
{
    os.c[0] = c[0];
    os.c[1] = c[1];
    os.stop = 0;
    unlink(OSD_CMD);                    /* old command from the previous run */
    if (pthread_create(&os.th, NULL, osd_thread, NULL)) {
        msg("osd: pthread_create failed, no OSD");
        os.c[0].on = os.c[1].on = 0;
        return -1;
    }
    os.th_on = 1;
    return 0;
}
void osd_stop(void)
{
    if (os.th_on) {
        os.stop = 1;
        pthread_join(os.th, NULL);
        os.th_on = 0;
    }
    for (int i = 0; i < OSD_MAX_CH; i++)
        osd_detach(i);
    osd_detach_vi(0);
    osd_detach_vi(1);
}
