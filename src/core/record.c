/*
 * record.c — encoder thread of a pipeline (ROADMAP_SD 5.4): frames from VENC → RTSP, WebRTC and segment files on the SD card;
 * event recording with pre-recording (5.13, 5.15). A frame is copied from the encoder buffer once — into the pipeline ring
 * (ring.c, 5.45) — and returned to the encoder right away; RTSP, WebRTC and the file read it from the ring, pre-recording is
 * the last event_pre s in it.
 */
#define LOG_TAG "vrec"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_motion.h"
#include "hal/hal_video.h"
#include "ring.h"
#include "rtsp.h"
#include "webrtc.h"

/* ---------- files ---------- */

/* Segment name by time t: <outdir>/YYYYMMDD/YYYYMMDD_HHMMSS<suffix>[_N].<ts|h264>, N if such a file already
 * exists. The day directory is created here: in a single vfat directory with thousands of files every name lookup (stat, open)
 * goes through the whole directory. -1 — no free name (all up to _99 taken: a camera without a clock, 1970 files from previous
 * boots) or the day directory was not created (errno). */
static int segment_name(const struct pipe *p, time_t t, char *name, size_t len)
{
    struct tm tm;
    char ts[20];
    int n;

    localtime_r(&t, &tm);
    snprintf(ts, sizeof(ts), "%04d%02d%02d_%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
    const char *ext = mux_ext(mux_parse(cfg.container));

    snprintf(name, len, "%s/%.8s", cfg.outdir, ts);
    if (mkdir_p(name))
        return -1;
    snprintf(name, len, "%s/%.8s/%s%s%s", cfg.outdir, ts, ts, p->suffix, ext);
    for (n = 2; n < 100 && access(name, F_OK) == 0; n++)
        snprintf(name, len, "%s/%.8s/%s%s_%d%s", cfg.outdir, ts, ts, p->suffix, n, ext);
    if (access(name, F_OK) == 0) {
        errno = EEXIST;
        return -1;
    }
    return 0;
}

/* New segment <outdir>/<day>/<time><suffix>.<ts|h264> (segment_name), writing through mux m (mux.c).
 * NULL and errno — did not open or the header was not written. */
static FILE *open_segment(const struct pipe *p, char *name, size_t len, struct mux *m)
{
    FILE *f;
    int e;

    if (segment_name(p, time(NULL), name, len))     /* do not overwrite an existing recording; errno is from segment_name */
        return NULL;
    f = fopen(name, "wb");
    if (!f)
        return NULL;
    setvbuf(f, NULL, _IOFBF, 64 * 1024);
    if (mux_open(m, f, mux_parse(cfg.container), p->hdr, p->hdr_len, audio_rec_on())) {
        e = errno;
        fclose(f);
        unlink(name);
        errno = e;
        return NULL;
    }
    msg("recording %s%s", name, m->audio ? " (with sound)" : "");
    return f;
}

/* Close the segment. fclose error — the data did not reach the SD card: to the log and to store (ENOSPC — free up space).
 * A closed file goes into the recording partition accounting (store.c), after that it may be deleted.
 * nosync_t0 — the segment was opened before the clock was set (name 1970...), this is the monotonic time of its start (now_sec()),
 * otherwise 0. If the clock is already set, the file is renamed: start = now − (monotonic now − nosync_t0). */
static void close_segment(struct pipe *p, FILE *f, const char *name, double nosync_t0)
{
    char fixed[300];

    if (fclose(f)) {
        int e = errno;

        msg("%s: close %s: %s", pipe_name(p), name, strerror(e));
        store_kick(e == ENOSPC);
    }
    pthread_mutex_lock(&g_smtx);
    p->file[0] = '\0';
    pthread_mutex_unlock(&g_smtx);
    if (nosync_t0 > 0 && clock_set()) {
        if (segment_name(p, time(NULL) - (time_t)(now_sec() - nosync_t0 + 0.5), fixed, sizeof(fixed))) {
            msg("%s: %s not renamed: no free name like %s", pipe_name(p), name, fixed);
        } else if (rename(name, fixed) == 0) {
            msg("%s: %s renamed to %s (clock set)", pipe_name(p), name, fixed);
            video_thumb_renamed(p, name, fixed);    /* thumbnail: ready, being made or still queued */
            parent_rmdir(name);                     /* the 1970 day directory became empty — remove it */
            name = fixed;
        } else {
            msg("%s: rename %s: %s", pipe_name(p), name, strerror(errno));
        }
    }
    store_video_closed(name);
}

/* ---------- frame ring ---------- */

#define FRAME_RING_MAX (3u << 20)       /* pipeline ring limit, bytes: there is only 64 MB of memory */
#define FRAME_MIN_MAX (256u << 10)      /* largest frame: no less than this many bytes */
#define SEG_TAIL_QUIET 1.0              /* s without detection: the event is ending, do not cut by time */

/* What largest frame to plan for: a second of bitrate, but no less than FRAME_MIN_MAX — the encoder writes the first
 * keyframe without knowing the scene yet. */
static unsigned frame_max(int kbps)
{
    unsigned sec = (unsigned)kbps * 1024 / 8;

    return sec < FRAME_MIN_MAX ? FRAME_MIN_MAX : sec;
}

/* Pipeline ring. Bytes are counted from the bitrate: 1 s of margin, with event recording also event_pre + GOP
 * (pre-recording starts from a keyframe, and that may be a GOP earlier than event_pre s ago), all of this
 * with a quarter margin — on a moving scene a CBR encoder holds the bitrate above the set one for several seconds — and
 * one largest frame on top: that much is lost at the end of the buffer when a frame is moved to the beginning.
 * Descriptors — by the number of frames over the same time. At night frames are rarer (ae_min_fps), a GOP is longer in seconds,
 * but it is set in frames, and the CBR bitrate drops together with the rate (on camera: 10.8 fps out of 25 — 680 kbit/s out of
 * 1536) — the margin in frames and bytes is the same.
 * A long GOP or high bitrate do not fit into FRAME_RING_MAX: then the pre-recording is shorter, and when the ring
 * has no keyframe at all, the event file starts from the next keyframe (it is requested). This goes
 * to the log — here and for every such file. The largest frame always fits: with a bitrate above 12 Mbit/s it
 * alone is more than half of the limit, and there is no pre-recording. */
static struct ring *frame_ring_create(const struct pipe *p, int preroll)
{
    unsigned sec = 1 + (preroll ? cfg.event_pre + cfg.gop_sec : 0);
    unsigned bps = (unsigned)p->kbps * 1024 / 8, fmax = frame_max(p->kbps);
    unsigned long long need = (unsigned long long)sec * bps * 5 / 4 + fmax;
    unsigned bytes = need > FRAME_RING_MAX ? FRAME_RING_MAX : (unsigned)need;
    struct ring *r;
    int one = 0;

    if (bytes < fmax)
        bytes = fmax;
    r = ring_create(bytes, (sec + 1) * p->fps + 16);
    if (!r && bytes > fmax) {                       /* no memory for the whole ring: room for one frame */
        r = ring_create(fmax, 16);
        if (r)
            msg("%s: no memory for a frame ring of %u KiB: one frame only, event files will have no preroll",
                pipe_name(p), bytes / 1024);
        need = bytes = fmax;
        one = 1;
    }
    if (!r)
        return NULL;
    if (one)
        msg("%s: frame ring %u KiB, %u frames (one frame)", pipe_name(p), ring_bytes(r) / 1024, ring_frames(r));
    else
        msg("%s: frame ring %u KiB, %u frames (%u s at %d kbit/s)", pipe_name(p), ring_bytes(r) / 1024,
            ring_frames(r), sec, p->kbps);
    /* Seconds are by the set bitrate; at night CBR drops together with the frame rate, on a static scene even lower,
     * and the ring holds more (on camera: 47.8 s of pre-recording with "about 23 s"). */
    if (bytes < need)
        msg("%s: frame ring is limited to %u KiB, about %u s at %d kbit/s (more at night or on a static scene): "
            "event_pre %d s + gop %d s may not fit, an event file may start with a shorter preroll or without it",
            pipe_name(p), bytes / 1024, (bytes - fmax) / bps, p->kbps, cfg.event_pre, cfg.gop_sec);
    return r;
}

/* audio.c: how many seconds back an event file may start — event_pre and GOP, and the GOP is set in frames and
 * at night, when AE stretches the frame to ae_min_fps, lasts longer than gop seconds. 0 — no event recording. */
int vrec_preroll_sec(void)
{
    int lo = cfg.ae_min_fps > 0 ? cfg.ae_min_fps : 10, fps = cfg.sensor_fps;

    if (cfg.rec_mode < 1 || !cfg.rec)
        return 0;
#if FEAT_GUN
    int g = cfg.gun_ae_min_fps < 0 ? cfg.ae_min_fps : cfg.gun_ae_min_fps;  /* -1 — as for main */

    if (g <= 0)
        g = 10;                                 /* 0 — as in the ISP profile: same as for main */
    if (cfg.gun && g < lo)
        lo = g;
#endif
    return cfg.event_pre + cfg.gop_sec * (fps > lo ? fps : lo) / lo + 1;
}

/* PTS of the last frame of the main pipeline, us: audio.c compares it with audio timestamps (5.20, step 2). */
static volatile unsigned long long g_video_pts;

unsigned long long vrec_video_pts(void)
{
    return g_video_pts;
}

/* osd.c: state of pipeline src for OSD line 2. */
void vrec_osd_info(int src, struct osd_info *i)
{
    const struct pipe *p = &pipes[src < npipes ? src : 0];
    const char *b;

    i->w = p->width;
    i->h = p->height;
    i->fps = p->sec_fps;
    i->kbps = p->sec_kbps;
    pthread_mutex_lock(&g_smtx);
    b = strrchr(p->file, '/');
    snprintf(i->file, sizeof(i->file), "%s", b ? b + 1 : p->file);
    pthread_mutex_unlock(&g_smtx);
    i->rec = !p->rec ? 0 : i->file[0] ? 2 : 1;
}

/* Motion map (hal_motion) — to the zones; for the main pipeline also to illumination: cells with motion no fewer than
 * motion_min two frames in a row — motion. run — counter of such frames in a row. */
static void motion_poll(struct pipe *p, int *run)
{
#if FEAT_MOTION
    struct hal_motion_map m;
    int i, n = 0, moving = 0;

    if (hal_motion_poll(p, &m) != 1) {
        *run = 0;                                   /* a frame without a result breaks "two frames in a row" */
        return;
    }
    zones_motion(p->id, m.cells, m.cols, m.rows);
    if (p->id)
        return;
    for (i = 0; i < m.cols * m.rows; i++)
        n += m.cells[i] != 0;
    if (n < cfg.motion_min)
        *run = 0;
    else if (++*run >= 2)
        moving = 1;
    light_motion(n, moving);
#else
    (void)p; (void)run;
#endif
}

/* Encoder thread of a pipeline: frames → RTSP, WebRTC and files. Zoom — main only (id 0). */
void *record_thread(void *arg)
{
    struct pipe *p = arg;
    struct hal_frame hf;
    unsigned hlen;
    int got;
    FILE *f = NULL;
    char name[300];
    double t0 = now_sec(), seg_t0 = 0, stat_t0 = t0, nosync_t0 = 0;   /* nosync_t0: see close_segment */
    unsigned long frames = 0, stat_frames = 0, stat_bytes = 0, timeouts = 0, errs = 0, sec_frames = 0, sec_bytes = 0;
    double sec_t0 = t0;
    /* Frame latency "capture (PTS) → out of the encoder" and the PTS step between frames, over the statistics interval, ms.
     * Latency makes sense only if the PTS clock is monotonic (hal_video.h). */
    double lat_sum = 0, lat_max = 0, step_max = 0, get_gap_max = 0, get_prev = 0;
    unsigned long long prev_pts = 0;
    unsigned size_max = 0;
    unsigned long long seg_bytes = 0, seg_limit = (unsigned long long)(cfg.seg_mb ? cfg.seg_mb : SEG_MAX_MB) << 20;
    double err_t = -100;
    int want_new = 1, open_failed = 0, key, first = 1, paused = 0, ev = cfg.rec_mode >= 1 && p->rec, active = 0;
    int tail_held = 0;                              /* cut postponed: event tail (logged once per file) */
    int ms_on = 0, ms_run = 0, have, pre = 0, st_new = 0;
    struct ring *rg = NULL;
    struct ring_frame fr;
    uint64_t rd = 0, pre_pts = 0, from;              /* rd — next ring frame for the file: everything before it is written or skipped */
    double lost_t = 0, ring_t = -100;
    struct mux mx;

    if (ev)
        msg("%s: recording on %s events: %d s before, %d s after", pipe_name(p), cfg.rec_mode == 2 ? "zone" : "person",
            cfg.event_pre, cfg.event_post);

    while (!g_stop && !p->stop) {
        double t = now_sec();

        if (cfg.total_sec && t - t0 >= cfg.total_sec)
            break;
        memset(&hf, 0, sizeof(hf));
        got = hal_venc_get(p, &hf, 1000);
        if (got != 1) {
            if (++timeouts % 5 == 1)
                msg("%s: %s (%lu times)", pipe_name(p),
                    got ? "encoder error" : "no frame from encoder for 1 s", timeouts);
            if (got)                                /* the failure comes at once: do not spin the loop idly */
                usleep(200000);
            pthread_mutex_lock(&g_smtx);
            p->no_frame = timeouts;
            pthread_mutex_unlock(&g_smtx);
            continue;
        }
        if (first) {                                /* first frame from the encoder */
            first = 0;
            pthread_mutex_lock(&g_smtx);
            p->state = "running";
            pthread_mutex_unlock(&g_smtx);
            status_write(p->id == 0 ? "running" : NULL);
            ms_on = FEAT_MOTION && hal_motion_enable(p) == 1;
            if (!p->hdr_len && hal_venc_header(p, &p->hdr, &p->hdr_len))
                p->hdr_len = 0;
        }
        key = hf.key;
        hlen = hf.la + hf.lb;
        if (ms_on && !key)                          /* an encoder with MotionSearch has no map on a keyframe */
            motion_poll(p, &ms_run);
        if (p->id == 0)
            g_video_pts = hf.pts_us;
        /* No memory even for a one-frame ring: nowhere to put frames, no video and no recording; retry every 30 s. */
        if (!rg && t - ring_t >= 30) {
            ring_t = t;
            rg = frame_ring_create(p, ev);
            if (!rg)
                msg("%s: no memory for the frame ring: no video and no recording, retry in 30 s", pipe_name(p));
            pthread_mutex_lock(&g_smtx);
            if (!rg && strcmp(p->state, "low_memory"))
                p->state = "low_memory", st_new = 1;
            else if (rg && !strcmp(p->state, "low_memory"))
                p->state = "running", st_new = 1;
            pthread_mutex_unlock(&g_smtx);
            if (st_new)                             /* the page sees the state change at once; for the main pipeline */
                status_write(p->id == 0 ? p->state : NULL); /* the state is the top-level "state" of the file (status.c) */
            st_new = 0;
            if (rg) {
                rtsp_ring(p->rtsp, rg);
                hal_venc_request_idr(p);
            }
        }
        /* The only copy of the frame — into the ring; it is returned to the encoder at once, before network and SD card writes.
         * From here on everyone reads the frame from the ring: it is intact until the next ring_put, and only this thread writes the ring. */
        have = 0;                                   /* 0 — the frame is not in the ring: lost, or the ring is waiting for a keyframe */
        if (rg) {
            int put = ring_put(rg, hf.a, hf.la, hf.b, hf.lb, hf.pts_us, key, &fr);

            if (put < 0) {                          /* clients and the file have a gap until the next keyframe */
                if (msg_due(&lost_t, 10))
                    msg("%s: frame of %u B does not fit the frame ring (%u B): dropped, waiting for key frame",
                        pipe_name(p), hlen, ring_bytes(rg));
                hal_venc_request_idr(p);
            }
            have = !put;
        }
        hal_venc_release(p, &hf);
        if (have)
            rtsp_frame(p->rtsp, fr.pts);            /* the live555 thread will read the frame from the ring by itself */
        if (p->id == 0 && g_zoom_cmd)
            zoom_command();
        if (have)
            webrtc_push(p->webrtc, fr.data, fr.len, fr.pts, key);
        if (rtsp_need_idr(p->rtsp) | webrtc_need_idr(p->webrtc) | (p->id == 0 ? zoom_tick() : 0))
            hal_venc_request_idr(p);
        stat_frames++;
        stat_bytes += hlen;
        sec_frames++;
        sec_bytes += hlen;
        p->last_frame = t;
        if (t - sec_t0 >= 1) {                      /* fps and bitrate over a second — for OSD */
            p->sec_fps = (int)(sec_frames / (t - sec_t0) + 0.5);
            p->sec_kbps = (int)(sec_bytes * 8 / 1024.0 / (t - sec_t0) + 0.5);
            sec_t0 = t;
            sec_frames = sec_bytes = 0;
        }
        {
            double lat = now_sec() * 1000 - hf.pts_us / 1000.0;

            if (get_prev && now_sec() - get_prev > get_gap_max)
                get_gap_max = now_sec() - get_prev;
            get_prev = now_sec();

            lat_sum += lat;
            if (lat > lat_max)
                lat_max = lat;
            if (prev_pts && hf.pts_us > prev_pts && (hf.pts_us - prev_pts) / 1000.0 > step_max)
                step_max = (hf.pts_us - prev_pts) / 1000.0;
            prev_pts = hf.pts_us;
            if (hlen > size_max)
                size_max = hlen;
        }
        if (!rg)
            goto stats;
        /* Event tail: no detection for longer than SEG_TAIL_QUIET s — the window is most likely about to close ("event over").
         * Then no need to cut by time: the new file would be shorter than a second. The tail goes into this file (it is longer
         * than seg_sec by no more than event_post); if the event is extended, it is cut at the nearest frame. */
        if (f && !want_new && cfg.seg_sec && t - seg_t0 >= cfg.seg_sec && !(seg_bytes >= seg_limit) && ev && active &&
            event_left(p->id) < cfg.event_post - SEG_TAIL_QUIET) {
            if (!tail_held)
                msg("%s: segment due, but the event is ending: tail goes to this file", pipe_name(p));
            tail_held = 1;
        } else if (f && !want_new && ((cfg.seg_sec && t - seg_t0 >= cfg.seg_sec) || seg_bytes >= seg_limit)) {
            want_new = 1;                           /* cut at the next keyframe */
            hal_venc_request_idr(p);
        }
        if (f && !want_new && nosync_t0 > 0 && clock_set()) {
            want_new = 1;                           /* the clock is set: close and rename the 1970 segment */
            hal_venc_request_idr(p);
        }
        if (p->rec && store_video_full()) {         /* full_policy=stop|photo: do not write, RTSP keeps going */
            if (f) {
                close_segment(p, f, name, nosync_t0);
                f = NULL;
            }
            if (!paused)
                msg("%s: recording paused: recordings partition full (full_policy stop or photo)", pipe_name(p));
            paused = 1;
            want_new = 1;
        } else if (paused) {
            paused = 0;
            msg("%s: recording resumed", pipe_name(p));
        }
        if (ev) {                                   /* event recording */
            int now_on = event_active(p->id);

            if (now_on && !active) {
                active = 1;
                want_new = 1;                       /* pre-recording starts from a keyframe: open right away */
                if (have && ring_seek(rg, 0, rd) == RING_NONE)
                    hal_venc_request_idr(p);   /* no keyframe in the ring: the file starts from the next one */
            } else if (!now_on && active) {
                active = 0;
                if (f) {
                    msg("%s: event over", pipe_name(p));
                    close_segment(p, f, name, nosync_t0);
                    f = NULL;
                    /* A keyframe right after the end of the file: the next event cannot start earlier than rd, and with
                     * a long GOP without this keyframe there would be none after rd until the end of the GOP — the pre-recording would be lost. */
                    hal_venc_request_idr(p);
                }
            }
            if (!active)
                goto stats;                         /* the frame stays in the ring: that is the pre-recording */
        }
        if (!have)
            goto stats;
        /* A file starts with a keyframe. Usually that is the current frame. An event file, while not open,
         * starts with the pre-recording: from the last keyframe no later than event_pre s ago (if there is none, from
         * the oldest), but not earlier than rd — what is already written to the previous file is not repeated. So it
         * is opened on any frame if there is a keyframe in the ring. After a failed open — again only on
         * a keyframe. */
        if (key)
            open_failed = 0;
        from = RING_NONE;
        if (p->rec && want_new && !paused) {
            uint64_t pre_us = (uint64_t)cfg.event_pre * 1000000;

            pre = ev && !f;
            pre_pts = fr.pts > pre_us ? fr.pts - pre_us : 0;
            if (pre && (key || !open_failed))
                from = ring_seek(rg, pre_pts, rd);
            else if (key)
                from = fr.seq;
        }
        if (from != RING_NONE) {
            if (f) {
                close_segment(p, f, name, nosync_t0);
                f = NULL;
            }
            f = open_segment(p, name, sizeof(name), &mx);
            if (!f) {                               /* try again on every keyframe */
                int e = errno;

                errs++;
                if (t - err_t >= 30) {
                    msg("%s: open %s: %s (%lu errors, retrying at key frames)", pipe_name(p), name, strerror(e),
                        errs);
                    err_t = t;
                }
                store_kick(e == ENOSPC);
                open_failed = 1;
            } else {
                pthread_mutex_lock(&g_smtx);
                snprintf(p->file, sizeof(p->file), "%s", name);
                pthread_mutex_unlock(&g_smtx);
                video_thumb_request(p, name);
                seg_t0 = t;
                nosync_t0 = clock_set() ? 0 : t;
                seg_bytes = mx.bytes;
                want_new = 0;
                tail_held = 0;
                store_kick(0);                      /* store: check space before a new segment */
                if (pre) {                          /* the event file is not opened as a continuation of the previous one */
                    struct ring_frame f0;
                    double age = 0;
                    /* Frames before the start of the file that did not get into any file: from rd (end of the previous file, or 0 —
                     * start of the ring) to from. Frame rd is no longer in the ring — the ring is shorter than needed. Counted in
                     * frames: the IDR requested when the file was closed arrives a frame or two later, and at a low frame
                     * rate that is more than half a second, although nothing is lost. */
                    int gone = ring_get(rg, rd, &f0) != 1, lost = gone || from - rd > 2;

                    if (ring_get(rg, from, &f0) == 1)
                        age = (fr.pts - f0.pts) / 1e6;
                    if (from < fr.seq)
                        msg("%s: event: %u frames (%.1f s) from preroll", pipe_name(p), (unsigned)(fr.seq - from), age);
                    /* Shorter than requested, and frames before the start are lost: the ring did not hold event_pre + GOP, or there is
                     * no keyframe in it after rd. If the start hit the end of the previous file (events
                     * back to back; the keyframe past the end of the file was requested when it was closed), no frames are lost. */
                    if (age < cfg.event_pre - 0.5 && lost)
                        msg("%s: event: preroll is %.1f s instead of %d s, %s", pipe_name(p), age, cfg.event_pre,
                            gone ? "the frame ring is too short" : rd ? "no key frame since the previous file was closed"
                            : "no key frame since the ring was created");
                }
                rd = from;
            }
        }
        if (f) {
            int wr = 0;

            /* Usually one frame — the current one; at the start of an event file the pre-recording comes before it. The ring is written by this same
             * thread, so the frames from rd to the current one are in place. */
            for (; rd <= fr.seq && !wr; rd++) {
                struct ring_frame g;

                if (ring_get(rg, rd, &g) != 1)
                    continue;
                wr = mux_frame(&mx, g.data, g.len, NULL, 0, g.pts, g.key);
                if (!wr)
                    frames++;
            }
            seg_bytes = mx.bytes;
            if (wr) {                               /* ENOSPC and the like: close the file, space is store's job, then a new one */
                int e = errno;

                errs++;
                if (t - err_t >= 30) {
                    msg("%s: write %s: %s (%lu errors), file closed, next segment at the next key frame",
                        pipe_name(p), name, strerror(e), errs);
                    err_t = t;
                }
                close_segment(p, f, name, nosync_t0);
                f = NULL;
                store_kick(e == ENOSPC);
                rd = fr.seq + 1;                    /* do not repeat what was not fully written: a new file from a new keyframe */
                want_new = 1;
                hal_venc_request_idr(p);
            }
        }
stats:
        if (t - stat_t0 >= 10) {
            pthread_mutex_lock(&g_smtx);
            p->fps_now = stat_frames / (t - stat_t0);
            p->kbps_now = stat_bytes * 8 / 1024.0 / (t - stat_t0);
            p->frames = frames;
            p->clients = rtsp_clients(p->rtsp);
            p->wclients = webrtc_clients(p->webrtc);
            pthread_mutex_unlock(&g_smtx);
            char lat[48] = "";

            if (lat_sum > 0)                        /* less than zero — PTS has its own clock, latency cannot be derived from it */
                snprintf(lat, sizeof(lat), "latency avg %.0f max %.0f ms, ", lat_sum / stat_frames, lat_max);
            msg("%s: %lu frames recorded, %.1f fps, %.0f kbit/s, %d rtsp + %d webrtc clients, "
                "%spts step max %.0f ms, frame gap max %.0f ms, frame max %u B",
                pipe_name(p), frames, p->fps_now, p->kbps_now, p->clients, p->wclients,
                lat, step_max, get_gap_max * 1000, size_max);
            stat_t0 = t;
            stat_frames = stat_bytes = 0;
            lat_sum = lat_max = step_max = get_gap_max = 0;
            size_max = 0;
        }
    }
    if (f)
        close_segment(p, f, name, nosync_t0);
    if (ms_on)
        hal_motion_disable(p);
    rtsp_ring(p->rtsp, NULL);                       /* before ring_free: the live555 thread reads the ring */
    ring_free(rg);
    pthread_mutex_lock(&g_smtx);
    p->file[0] = '\0';
    p->fps_now = p->kbps_now = 0;
    p->clients = p->wclients = 0;
    p->frames = frames;
    if (!p->stop)
        p->state = "stopped";
    pthread_mutex_unlock(&g_smtx);
    msg("%s: stopped after %lu frames, %.0f s", pipe_name(p), frames, now_sec() - t0);
    p->done = 1;
    return NULL;
}
