/*
 * ipcam.h — interfaces of the platform-independent common modules: they are also included by modules
 * that know nothing about the video pipeline (store.c, mux.c, zones.c, ...). Shared state is
 * in core.h, hardware is in include/hal/.
 *
 * Came from openipc_v851se/app/src/vrec/vrec.h. Differences:
 *   — sections under FEAT_*: the functions of a subsystem the board lacks are declared as stubs
 *     (static inline), so the calling code is not wrapped in #if; a *_json stub must
 *     print null — the key before it is already written (json_raw), and an empty spot breaks the whole JSON;
 *   — ptz_* no longer mentions TMI8150: the chip is hal_ptz's business;
 *   — the encoder's MotionSearch is replaced by the motion map from hal_motion (same grid).
 */
#ifndef IPCAM_H
#define IPCAM_H

#include <signal.h>
#include <stdint.h>
#include <stdio.h>

#include "core/board.h"
#include "core/log.h"

struct pipe;                            /* core.h; needed here only as a pointer */
/* ---------- json.c: JSON writing (ROADMAP_SD 5.46) ---------- */

void json_str(FILE *f, const char *s);  /* quoted string with escaping */

#define JSON_DEPTH_MAX 31
struct json {
    FILE *f;
    int depth, over;                    /* over — levels beyond JSON_DEPTH_MAX */
    unsigned comma;                     /* level bit: it already holds a value, a comma goes before the next one */
};
void json_open(struct json *j, FILE *f);
void json_obj(struct json *j, const char *key);     /* { ; key is NULL at the top level and in an array */
void json_end(struct json *j);                      /* } */
void json_arr(struct json *j, const char *key);     /* [ */
void json_arr_end(struct json *j);                  /* ] */
void json_int(struct json *j, const char *key, long long v);
void json_uint(struct json *j, const char *key, unsigned long long v);
void json_num(struct json *j, const char *key, double v, int prec);    /* prec digits after the decimal point; nan, inf — null */
void json_bool(struct json *j, const char *key, int v);
void json_null(struct json *j, const char *key);
void json_str_kv(struct json *j, const char *key, const char *s);       /* s == NULL — null */
FILE *json_raw(struct json *j, const char *key);    /* comma and key; the value is printed by the caller into the FILE */

/* ---------- util.c: log, clock, directories, memory ---------- */

void msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int file_commit(FILE *f, const char *tmp, const char *path);     /* fclose + rename; write error — unlink(tmp), -1 */
double now_sec(void);                   /* CLOCK_MONOTONIC, s */
int msg_due(double *last, double sec);  /* 1 — sec s have passed since the last message (or there was none): OK to write */
int mkdir_p(const char *path);          /* directory with all its parents; -1 and errno on error */
void parent_rmdir(const char *path);    /* remove the directory of file path if it is empty */
/* The clock is set (ntpd, HTTP Date or by hand). There may be no RTC: until then time() counts from 1970. */
#define CLOCK_SANE 1700000000           /* earlier means the clock is not set */
int clock_set(void);
void ion_pool_drop(void);               /* drop the ION pool so that MemAvailable shows the real headroom */
long mem_available_kb(void);            /* MemAvailable, KB; -1 — not read */

/* ---------- record.c ---------- */

int vrec_preroll_sec(void);             /* how many seconds back an event file may start; 0 — no event recording */

/* ---------- pipe.c ---------- */

int vrec_file_open(const char *path);   /* 1 — one of the pipelines is writing the file now: do not delete */

/* ---------- mux.c: segment writing, raw H.264 or MPEG-TS (ROADMAP_SD 5.12) ---------- */

enum { CONT_H264, CONT_TS };

struct mux {
    FILE *f;
    int type;                           /* CONT_* */
    const void *hdr;                    /* encoder SPS/PPS (Annex-B) */
    unsigned hdr_len;
    uint8_t cc_pat, cc_pmt, cc_vid, cc_aud;    /* continuity_counter TS */
    int audio;                          /* the file has audio (AAC, PID 0x101) */
    unsigned long long aseq;            /* last audio packet written (audio_rec_drain) */
    int based;
    uint64_t pts0;                      /* encoder PTS of the first frame, us */
    unsigned long long bytes;           /* written to the file */
};

const char *mux_ext(int type);          /* ".h264", ".ts" */
int mux_parse(const char *s);           /* "h264" | "ts" → CONT_*, otherwise -1 */
int mux_open(struct mux *m, FILE *f, int type, const void *hdr, unsigned hdr_len, int audio);  /* -1 — write error */
int mux_audio(struct mux *m, const uint8_t *p, unsigned len, uint64_t pts_us);  /* AAC frame with ADTS */
int mux_frame(struct mux *m, const void *a, unsigned la, const void *b, unsigned lb, uint64_t pts_us, int key);

/* ---------- store.c: recording partition (ROADMAP_SD 5.8) ---------- */

enum { POLICY_OLDEST, POLICY_ALL, POLICY_STOP, POLICY_PHOTO };   /* photo — video is stopped, photos are still written */

struct store_cfg {
    const char *base;                   /* mount point (statvfs) */
    const char *video;                  /* video directory: <YYYYMMDD_HHMMSS>[_suffix].h264 */
    const char *photo;                  /* photo directory: <YYYYMMDD>/<HHMMSS>[_suffix].jpg */
    const char *thumb;                  /* thumbnails: video/<YYYYMMDD>/<segment name>.jpg, photo/<YYYYMMDD>/<photo name> */
    int min_free_mb, min_free_pct;      /* free space threshold: the larger of the two */
    int max_rec_mb;                     /* size limit of own recordings (video + photos), 0 — none */
    int keep_days;                      /* retention period, 0 — unlimited */
    int policy;                         /* POLICY_* — what to do when the threshold is reached */
    long long reserve;                  /* reserve above the threshold, bytes (about one segment of all pipelines) */
};

int store_start(const struct store_cfg *c);
void store_stop(void);
void store_kick(int enospc);            /* check now; enospc — a write ran out of space */
int store_full(void);                   /* nothing may be written: policy stop at the threshold, photo — less than 64 MB free */
int store_video_full(void);             /* do not write video: policy stop or photo, threshold reached */
void store_video_closed(const char *path);
void store_photo_saved(const char *path);
void store_photo_renamed(const char *from, const char *to);    /* already renamed: move it in the accounting */
void store_json(FILE *f);               /* object for /tmp/vrec.json */

/* ---------- npu.c: object detection on the neural accelerator; hardware — hal_npu ---------- */

#if FEAT_NPU
struct npu_cfg {
    struct pipe *pipe[2];               /* where to search: 0 — main, 1 — gun; NULL — do not search */
    int thr_pct[2];                     /* score threshold, % */
    int rate;                           /* runs per second per pipeline */
    const char *model;                  /* model file, the format is the board's (hal_npu) */
    const char *classes;                /* npu_classes: comma-separated names; not needed for a single-class model */
};

int npu_start(const struct npu_cfg *c); /* after the pipelines start */
void npu_stop(void);                    /* before the pipelines stop */
void npu_drop(int src);                 /* before pipeline src is stopped on the fly (gun when memory is short) */
void npu_json(FILE *f, int src);        /* object for /tmp/vrec.json: src 0 — "npu", 1 — "npu_gun" */
void vrec_person_seen(int src);         /* event.c: people in the src frame on this run (extends the recording event) */

#else
static inline int npu_start(const void *c) { (void)c; return 0; }
static inline void npu_stop(void) {}
static inline void npu_drop(int src) { (void)src; }
static inline void npu_json(FILE *f, int src) { (void)src; fputs("null", f); }
#endif

/* ---------- ptz.c: head pan and tilt; motors — hal_ptz ---------- */

#if FEAT_PTZ
struct ptz_cfg {
    int pan_steps, tilt_steps;          /* full travel between end stops, steps */
    int pan_deg, tilt_deg;              /* full travel in degrees (for display only) */
    int period;                         /* step period, platform units */
    int pan_reverse;
    int pan_backlash, tilt_backlash;    /* backlash, steps; 0 — ignore */
    int home_pan, home_tilt;            /* home position after homing, steps; -1 — middle of pan, 64 % of tilt travel */
    const char *presets;                /* preset file (cgi-bin/api): "boot N" — go to slot N after homing */
    const char *last;                   /* last position on the SD card: go there after homing */
};

int ptz_start(const struct ptz_cfg *c); /* PTZ thread: initialization, homing (if needed), commands from /tmp/vrec.ptz */
void ptz_stop(void);                    /* stop the motors and the thread */
int ptz_moving(void);                   /* a move or homing is in progress */
int ptz_homing(void);                   /* homing in progress: do not enable the high fps mode */
int ptz_pos(int *pan, int *tilt);       /* the head is still (homing done, no move in progress): 1 and the position; otherwise 0 */
double ptz_still_since(void);           /* since which now_sec the head has been still: -1 — moving, 0 — position unknown */
int ptz_now(int *pan, int *tilt);       /* position, also while moving: -2 homing, -1 unknown, 0 still,
                                         * bits 1 pan, 2 tilt — moving */
int ptz_wait(unsigned *seq, long us);   /* sleep up to us microseconds or until an axis starts moving (1) */
#else
struct ptz_cfg { int unused; };
static inline int ptz_start(const struct ptz_cfg *c) { (void)c; return 0; }
static inline void ptz_stop(void) {}
static inline int ptz_moving(void) { return 0; }
static inline int ptz_homing(void) { return 0; }
static inline int ptz_pos(int *pan, int *tilt) { (void)pan; (void)tilt; return 0; }
static inline double ptz_still_since(void) { return 0; }
static inline int ptz_now(int *pan, int *tilt) { (void)pan; (void)tilt; return -1; }
static inline int ptz_wait(unsigned *seq, long us) { (void)seq; (void)us; return 0; }
#endif

/* ---------- audio.c: microphone audio; hardware — hal_audio ---------- */

#if FEAT_AUDIO
enum { AUDIO_OFF, AUDIO_AAC, AUDIO_G711A };

struct audio_cfg {
    int codec;                          /* AUDIO_* */
    int rate;                           /* Hz: 8000 | 16000 */
    int kbps;                           /* AAC, kbit/s */
    int mic_gain;                       /* dB, 0..31 (MIC1 gain volume) */
    int record, live;                   /* audio to files (AAC only), to RTSP and WebRTC; change on the fly */
    int agc, agc_target, agc_max_gain, agc_speed, agc_noise_floor;   /* AGC: on, dBFS, dB, dB/s, dBFS; on the fly */
    char dump[128];                     /* step 2: all packets to this file, "" — none */
    int aec, aec_delay;                 /* speaker echo cancellation (5.21): AEC MPP, I2S loopback; reference delay, ms */
    int ans, ans_mode;                  /* MPP noise reduction (WebRTC NS) before AGC; mode 0..3 — higher is stronger */
};

int audio_codec_parse(const char *s);
void audio_mute(unsigned long long from_us, unsigned long long to_us);  /* mute window (us, CLOCK_MONOTONIC); to ~0 — until cancelled */
int audio_aec_on(void);                 /* capture runs with AEC: the speaker echo is subtracted */
int audio_rec_on(void);                 /* audio to files is currently enabled (audio_record=1, AAC, capture running) */
int audio_rec_drain(struct mux *m, uint64_t upto_pts);   /* audio from the ring buffer to the file up to upto_pts; -1 — error */   /* "off" | "aac" | "g711a" → AUDIO_*, otherwise -1 */
int audio_start(const struct audio_cfg *c);   /* after hal_video_init; with codec off does nothing */
void audio_stop(void);
void audio_json(FILE *f);               /* object for /tmp/vrec.json */
unsigned long long vrec_video_pts(void);      /* record.c: PTS of the last frame of the main pipeline, us (0 — none yet) */

#else
enum { AUDIO_OFF, AUDIO_AAC, AUDIO_G711A };
struct audio_cfg { int unused; };
static inline int audio_codec_parse(const char *s) { (void)s; return AUDIO_OFF; }
static inline void audio_mute(unsigned long long f, unsigned long long t) { (void)f; (void)t; }
static inline int audio_aec_on(void) { return 0; }
static inline int audio_rec_on(void) { return 0; }
struct mux;
static inline int audio_rec_drain(struct mux *m, uint64_t upto) { (void)m; (void)upto; return 0; }
static inline int audio_start(const struct audio_cfg *c) { (void)c; return 0; }
static inline void audio_stop(void) {}
static inline void audio_json(FILE *f) { fputs("null", f); }
#endif

/* ---------- speaker.c: speaker — prompts, siren, sounds from files ---------- */

#if FEAT_SPEAKER
struct spk_cfg {
    int on;                             /* 0 — the speaker is not used */
    int volume, max;                    /* 0..100, digital volume (100 = 0 dB, step 0.4 dB) and limit */
    int talk_volume;                    /* 0..100, talk volume (intercom) — separate from prompts */
    int talk_agc;                       /* AGC for voice from the browser: pull up to TALK_AGC_TARGET, peak limiter */
};

int spk_start(const struct spk_cfg *c); /* speaker thread: commands from /tmp/vrec.spk, state in /tmp/vrec.spk.json */
void spk_stop(void);
int spk_play(const char *what, int sec, int vol, int repeat);   /* siren | chime | tone:Hz:ms | file name; vol −1 — spk_volume */
int spk_talk_ok(void);                  /* the speaker is enabled: accept voice from the browser */
void spk_talk(int who, const uint8_t *alaw, int n);   /* webrtc.c: RTP PCMA payload of session who */

#else
struct spk_cfg { int unused; };
static inline int spk_start(const struct spk_cfg *c) { (void)c; return 0; }
static inline void spk_stop(void) {}
static inline int spk_play(const char *w, int s, int v, int r) { (void)w; (void)s; (void)v; (void)r; return -1; }
static inline int spk_talk_ok(void) { return 0; }
static inline void spk_talk(int who, const uint8_t *a, int n) { (void)who; (void)a; (void)n; }
#endif

/* ---------- osd.c: date, time, text and video state on the picture ---------- */

#if FEAT_OSD
enum { OSD_TL, OSD_TR, OSD_BL, OSD_BR };   /* bit 0 — right, bit 1 — bottom */
enum { OSD_I_TIME = 1, OSD_I_TEXT = 2, OSD_I_RES = 4, OSD_I_FPS = 8, OSD_I_KBPS = 16, OSD_I_REC = 32, OSD_I_FILE = 64,
       OSD_I_BOXES = 128 };

struct osd_cfg {
    int on;
    int pos;                            /* OSD_* */
    int items;                          /* OSD_I_* */
    char text[128];                     /* custom text, UTF-8 (font characters: ASCII, Cyrillic, №, °) */
    char time_fmt[128];                 /* strftime, UTF-8 */
};

struct osd_info {                       /* vrec_osd_info: pipeline state for line 2 */
    int w, h, fps, kbps;
    int rec;                            /* 0 — recording off, 1 — waiting (event, space), 2 — a file is being written */
    char file[48];                      /* file name without directory, "" — none */
};

int osd_pos_parse(const char *s);       /* "tl" | "tr" | "bl" | "br" → OSD_*, otherwise -1 */
int osd_items_parse(const char *s);     /* "time,text,res,fps,kbps,rec,file,boxes" → OSD_I_*, otherwise -1 */
int osd_text_check(const char *s);      /* 0 — UTF-8 made of font characters without quote, backslash, curly braces */
int osd_start(const struct osd_cfg c[2]);  /* [0] main, [1] gun; after hal_video_init, before the first osd_attach */
void osd_stop(void);                    /* before the pipelines stop */
int osd_attach(int ch, int src, int w, int h, int zoomed);  /* VENC channel ch of pipeline src is created and the encoder is up;
                                                               zoomed — the channel has GDC zoom (masks go through the crop) */
int osd_mask_check(const char *s, int src);  /* "x0,y0,x1,y1[@pan,tilt];p:x,y,...[@pan,tilt];..." (%, up to 4; @ — only
                                                  src 0, main) → count or -1 */
void osd_masks_set(int src, const char *s);         /* before osd_start: mask (src 0), gun_mask (src 1) */
void osd_mask_crop(int src, float x0, float y0, float x1, float y1);   /* zoom crop in fractions of the unzoomed frame */
void osd_mask_ptz(float kx, float ky, float vmax);  /* before osd_start: scene shift per pan / tilt step (frame fractions) for main
                                        * masks with @; vmax — maximum axis speed, steps/s (margin at the start of a move) */
void osd_detach(int ch);                /* before hal_venc_destroy */
void osd_forget(int ch);                /* the channel is hung: forget it without RGN calls (photo.c) */
int osd_attach_vi(int src, int vipp, int w, int h);  /* people boxes on VI of pipeline src, after hal_vi_start */
void osd_detach_vi(int src);            /* before VI of pipeline src is stopped */
void osd_boxes(int src, const float (*r)[4], int n); /* npu.c: boxes x0, y0, x1, y1 (frame fractions) of pipeline src after a run */
void osd_json(FILE *f);                 /* object for /tmp/vrec.json: current settings (change on the fly) */
void vrec_osd_info(int src, struct osd_info *i);   /* record.c */
#else
/* Boards without overlay: conf.c parses the same keys and does not differ between boards, but nothing
 * is put on the picture. The string parsers live in osd.c itself, so here they are stubbed too: the setting is taken
 * as invalid (-1), and conf.c reports it to the log exactly as for any wrong value. */
struct osd_cfg { int on, pos, items; char text[128], time_fmt[128]; };
struct osd_info { int w, h, fps, kbps, rec; char file[48]; };
static inline int osd_pos_parse(const char *s) { (void)s; return -1; }
static inline int osd_items_parse(const char *s) { (void)s; return -1; }
static inline int osd_text_check(const char *s) { (void)s; return -1; }
static inline int osd_start(const struct osd_cfg c[2]) { (void)c; return 0; }
static inline void osd_stop(void) {}
static inline int osd_attach(int ch, int src, int w, int h, int zoomed)
{ (void)ch; (void)src; (void)w; (void)h; (void)zoomed; return 0; }
static inline int osd_mask_check(const char *s, int src) { (void)s; (void)src; return -1; }
static inline void osd_masks_set(int src, const char *s) { (void)src; (void)s; }
static inline void osd_mask_crop(int src, float x0, float y0, float x1, float y1)
{ (void)src; (void)x0; (void)y0; (void)x1; (void)y1; }
static inline void osd_mask_ptz(float kx, float ky, float vmax) { (void)kx; (void)ky; (void)vmax; }
static inline void osd_detach(int ch) { (void)ch; }
static inline void osd_forget(int ch) { (void)ch; }
static inline int osd_attach_vi(int src, int vipp, int w, int h)
{ (void)src; (void)vipp; (void)w; (void)h; return 0; }
static inline void osd_detach_vi(int src) { (void)src; }
static inline void osd_boxes(int src, const float (*r)[4], int n) { (void)src; (void)r; (void)n; }
static inline void osd_json(FILE *f) { fputs("null", f); }
#endif


/* ---------- zones.c: zone monitoring — motion and objects in polygons ---------- */

#ifndef ZONES_CONF
#define ZONES_CONF "/media/custom/app/zones.conf"
#endif

#if FEAT_MOTION
/* Motion map grid: the same 16 x 9 as in MotionSearch of the Allwinner encoder — cells are whole
 * macroblocks at all frame sizes. Zones do not know how the map is computed: hal_motion provides it. */
#define MS_COLS 16
#define MS_ROWS 9
int zones_check(const char *path);      /* vrec -Z: check the zones file, JSON to stdout; 0 — valid */
int zones_start(const char *conf, const char *presets, int rec_mode, float kx, float ky);   /* before the pipelines;
                                           kx, ky — scene shift in the frame per pan/tilt step (frame fractions) */
void zones_stop(void);
void zones_tick(void);                  /* main thread, every 200 ms */
void zones_motion(int src, const unsigned char *cells, int cols, int rows);  /* motion map of the frame (hal_motion) */
void zones_boxes(int src, const float (*r)[4], int n);    /* npu.c: boxes (fractions of the sensor frame) after a run */
void zones_mute(int src, double sec);   /* the frame changes by itself (PTZ, zoom, lamps): do not judge for sec s; src −1 — both */
void zones_geom(int src, const float view[4], const float sensor[4]);   /* encoder crop and sensor frame in fractions of the unzoomed frame */
void zones_photo_done(int src, const char *path);   /* the event photo is taken (photo.c) */
void zones_photo_renamed(const char *from, const char *to);    /* the event photo is renamed: the clock has been set */
int zones_active(int src);              /* an event is active in at least one zone of pipeline src */
void vrec_zone_seen(int src);           /* event.c: a zone event is active — extend the event recording (rec_mode=2) */
#else
static inline int zones_check(const char *path) { (void)path; return 0; }
static inline int zones_start(const char *c, const char *p, int r, float kx, float ky)
{ (void)c; (void)p; (void)r; (void)kx; (void)ky; return 0; }
static inline void zones_stop(void) {}
static inline void zones_tick(void) {}
static inline void zones_motion(int src, const unsigned char *cells, int cols, int rows)
{ (void)src; (void)cells; (void)cols; (void)rows; }
static inline void zones_boxes(int src, const float (*r)[4], int n) { (void)src; (void)r; (void)n; }
static inline void zones_mute(int src, double sec) { (void)src; (void)sec; }
static inline int zones_active(int src) { (void)src; return 0; }
#endif

/* ---------- light.c: illumination — IR, IR-cut, white light, day/night; hardware — hal_light ---------- */

#if FEAT_LIGHT
enum { L_OFF, L_IR_MONO, L_WHITE, L_WHITE_NIGHT, L_WHITE_AUTO, L_N };
extern const char *const LIGHT_MODES[];
int light_mode_idx(const char *m);      /* -1 — no such mode */
extern int ir_hw_mode;                  /* IR mode in hardware and in ISP: IR_OFF, IR_MONO */
extern volatile sig_atomic_t g_light_cmd;
void light_start(void);
void light_tick(void);                  /* main thread, every 200 ms */
void light_command(void);
void light_motion(int n, int moving);   /* encoder thread: motion map result of the frame */
void light_stop(void);
void light_json(FILE *f);
#else
enum { L_OFF, L_N };
enum { g_light_cmd = 0 };               /* there is no illumination command: SIGUSR2 does nothing */
enum { ir_hw_mode = 0 };                /* IR_OFF: the ISP profile is always the day one */
static inline int light_mode_idx(const char *m) { (void)m; return -1; }
static inline void light_start(void) {}
static inline void light_tick(void) {}
static inline void light_command(void) {}
static inline void light_motion(int n, int moving) { (void)n; (void)moving; }
static inline void light_stop(void) {}
static inline void light_json(FILE *f) { fputs("null", f); }
#endif

/* ---------- zoom.c: main pipeline zoom ---------- */

#if FEAT_ZOOM
extern volatile sig_atomic_t g_zoom_cmd;    /* SIGUSR1: a new zoom step in /tmp/vrec.zoom */
void zoom_start(struct pipe *p);        /* after the main pipeline is built: the step from the settings */
void zoom_stop(void);
void zoom_command(void);                /* encoder thread: read the step from /tmp/vrec.zoom */
int zoom_tick(void);                    /* encoder thread, once per frame: animation step; 1 — an IDR is needed */
void zoom_json(FILE *f);                /* "zoom" object for /tmp/vrec.json */
int vrec_zoom_grade(void);              /* the zoom step we are on; 0 — no zoom or animation in progress */
#else
enum { g_zoom_cmd = 0 };
static inline void zoom_start(struct pipe *p) { (void)p; }
static inline void zoom_stop(void) {}
static inline void zoom_command(void) {}
static inline int zoom_tick(void) { return 0; }
static inline void zoom_json(FILE *f) { fputs("null", f); }
static inline int vrec_zoom_grade(void) { return 0; }
#endif

/* ---------- photo.c: photos, thumbnails, snapshots over HTTP ---------- */

#if FEAT_PHOTO
extern volatile sig_atomic_t g_photo_cmd;   /* SIGHUP: a command in /tmp/vrec.photo */
int photo_start(void);                      /* photo thread, after the pipelines; -1 — did not start */
void photo_stop(void);
int photo_stuck(void);                      /* the JPEG encoder is holding a VI frame: a restart is needed */
int photo_exit_claim(void);                 /* 1 — OK to exit, 0 — the hung-photo watchdog is exiting */
void photo_lock(void);
int photo_trylock(void);                    /* 1 — lock taken */
void photo_unlock(void);
void video_thumb_request(const struct pipe *p, const char *video);
void video_thumb_renamed(const struct pipe *p, const char *from, const char *to);
void photo_json(FILE *f);
void snap_json(FILE *f);
void vrec_person_event(int src);        /* people appeared in the frame of pipeline src (from the NPU thread) */
void vrec_zone_photo(int src);          /* start of a zone event — take a photo from sensor src */
#else
static inline int photo_start(void) { return 0; }
static inline void photo_stop(void) {}
static inline int photo_stuck(void) { return 0; }
static inline int photo_exit_claim(void) { return 1; }
static inline void photo_lock(void) {}
static inline int photo_trylock(void) { return 1; }
static inline void photo_unlock(void) {}
static inline void video_thumb_request(const struct pipe *p, const char *v) { (void)p; (void)v; }
static inline void video_thumb_renamed(const struct pipe *p, const char *from, const char *to)
{ (void)p; (void)from; (void)to; }
static inline void photo_json(FILE *f) { fputs("null", f); }
static inline void snap_json(FILE *f) { fputs("null", f); }
static inline void vrec_person_event(int src) { (void)src; }
static inline void vrec_zone_photo(int src) { (void)src; }
#endif

/* ---------- event.c: recording event window ---------- */

int event_active(int src);
double event_left(int src);
void event_json(FILE *f);

#endif
