/*
 * conf.c — vrec settings (ROADMAP_SD 5.5): vrec.conf, command line keys, checks, the "config" object
 * for /tmp/vrec.json.
 *
 * Only the mechanics are here. The default values themselves and the frame size table are a property of the camera, given by
 * the board project: board_defaults, board_frame_sizes (include/core/defaults.h).
 */
#define LOG_TAG "vrec"
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/core.h"
#include "core/defaults.h"
#include "webrtc.h"
#include "coco.h"

struct vrec_cfg cfg;                    /* filled by board_defaults from load_conf / parse_args */

/* Board table: taken once, at the first access (board_sizes). */
static const struct frame_size *sizes;
static int nsizes;
static const int *fps_steps;
static int nfps, fps_ref;

/*
 * Board defaults. Applied once and before everything else: both load_conf and parse_args call this function
 * as their first line, because the call order is set by each board's main (vrec.c), not by the common code, and cannot
 * be relied on. A second call does nothing — otherwise command line keys would be overwritten by the defaults.
 */
static void defaults_once(void)
{
    static int done;

    if (done)
        return;
    done = 1;
    board_defaults(&cfg);
    if (!cfg.status[0]) {               /* before parsing the keys: after it, empty may also be by request, -S "" */
        fprintf(stderr, "vrec: board_defaults() left status empty\n");
        exit(1);
    }
}

static void board_sizes(void)
{
    if (sizes)
        return;
    sizes = board_frame_sizes(&nsizes, &fps_steps, &nfps, &fps_ref);
    if (!sizes || nsizes <= 0 || !fps_steps || nfps <= 0 || fps_ref <= 0) {
        fprintf(stderr, "vrec: board_frame_sizes() returned nothing usable "
                "(sizes=%d, fps steps=%d, reference fps=%d)\n", nsizes, nfps, fps_ref);
        exit(1);                        /* a board build error, not a settings one: there is nowhere to go from here */
    }
}


/* Frame sizes, allowed rates and the reference rate of the bitrate come from the board (board_frame_sizes).
 * The board knows why the set is exactly this: it has its own memory limits and its own requirements for
 * divisibility of the sides when scaling. */

static int size_idx(int w, int h)
{
    board_sizes();
    for (int i = 0; i < nsizes; i++)
        if (sizes[i].w == w && sizes[i].h == h)
            return i;
    return -1;
}

static void print_sizes(FILE *f)
{
    board_sizes();
    for (int i = 0; i < nsizes; i++)
        fprintf(f, "%s%dx%d", i ? " " : "", sizes[i].w, sizes[i].h);
}

/* Rates that are valid at the current sensor_fps. i (size) is not used: the rate limit is set by
 * the sensor, not the frame size — smaller sizes are obtained by scaling an already read frame. */
static void print_fps(FILE *f, int i)
{
    (void)i;
    board_sizes();
    for (int j = 0, n = 0; j < nfps; j++)
        if (fps_steps[j] <= cfg.sensor_fps)
            fprintf(f, "%s%d", n++ ? "," : "", fps_steps[j]);
}

/*
 * Auto bitrate: by frame size, and lower at a rate below the reference one, but not proportionally (frames are rarer,
 * so the difference between neighbours is larger, and each weighs more). Counted from the board's fps_ref: at fps_ref = 15
 * that gives 15 fps — 100 %, 10 — 75 %, 5 — 50 %, 20 — 125 %, 25 — 150 %.
 *
 * A size not in the table (i < 0) must not get here — check_size rejects it — but if it does, we take
 * the bitrate of the largest known size: better an excessive stream than a broken-up picture.
 */
int auto_kbps(int w, int h, int fps)
{
    int i = size_idx(w, h), k;

    k = i >= 0 ? sizes[i].kbps : sizes[0].kbps;
    return k * (fps + 5) / (fps_ref + 5);
}

static int check_size(const char *what, int w, int h, const char *fwhat, int fps)
{
    int i = size_idx(w, h);             /* it will also call board_sizes: from here on nfps and fps_steps are ready */
    int j;

    if (i < 0) {
        fprintf(stderr, "vrec: %s %dx%d is not allowed, use one of: ", what, w, h);
        print_sizes(stderr);
        fputc('\n', stderr);
        return -1;
    }
    for (j = 0; j < nfps && !(fps_steps[j] == fps && fps <= cfg.sensor_fps); j++)
        ;
    if (j == nfps) {
        fprintf(stderr, "vrec: %s %d is not allowed for %dx%d, use one of: ", fwhat, fps, w, h);
        print_fps(stderr, i);
        fputc('\n', stderr);
        return -1;
    }
    return 0;
}

/* Settings: name in vrec.conf and JSON, command line key, allowed values. */
enum { T_INT, T_STR };
struct opt {
    const char *key;
    char flag, type;
    void *p;
    int min, max;                       /* T_INT — range, T_STR — buffer size */
};
static const struct opt opts[] = {
    { "vipp",      'v', T_INT, &cfg.vipp,      0, 7 },        /* number of the board's input channel; how many there are is known to the HAL */
    /* The width and height limits here are deliberately wide: the board lists the valid pairs (board_frame_sizes),
     * and the real check is check_size. Here only obvious nonsense like negative numbers is filtered out. */
    { "width",     'W', T_INT, &cfg.width,     128, 8192 },
    { "height",    'H', T_INT, &cfg.height,    96, 8192 },
    { "sensor_fps", 0,  T_INT, &cfg.sensor_fps, 1, 240 },     /* sensor readout rate; the board checks the valid values */
    { "ae_min_fps", 0,  T_INT, &cfg.ae_min_fps, 0, 240 },     /* AE does not stretch the frame below this rate; 0 — as in the ISP profile */
#if FEAT_GUN
    { "gun_ae_min_fps", 0, T_INT, &cfg.gun_ae_min_fps, -1, 240 },  /* same for gun; -1 — as ae_min_fps */
#endif
    { "fps",       'f', T_INT, &cfg.fps,       1, 240 },         /* valid — the board's fps_steps, not above sensor_fps (check_size) */
    { "bitrate",   'b', T_INT, &cfg.kbps,      0, 16384 },      /* kbit/s, 0 — by frame size (frame_sizes) */
    { "gop",       'g', T_INT, &cfg.gop_sec,   1, 60 },         /* seconds between I-frames */
    { "segment",   's', T_INT, &cfg.seg_sec,   0, 86400 },      /* seconds per file, 0 — no time limit */
    { "segment_mb",'m', T_INT, &cfg.seg_mb,    0, SEG_MAX_MB }, /* MiB per file, 0 — only the FAT32 limit */
    { "min_free_mb",'x', T_INT, &cfg.min_free_mb, 0, 1000000 },  /* free space threshold, MiB */
    { "min_free_pct",'y', T_INT, &cfg.min_free_pct, 0, 90 },     /* or % of the partition — the larger is taken */
    { "max_rec_mb",'q', T_INT, &cfg.max_rec_mb, 0, 10000000 },   /* limit of own recordings (video + photos), 0 — none */
    { "keep_days", 'k', T_INT, &cfg.keep_days, 0, 3650 },       /* delete recordings older than this, 0 — unlimited */
    { "full_policy",'E', T_STR, cfg.full_policy, 0, sizeof(cfg.full_policy) },  /* oldest | all | stop | photo */
    { "photo_interval",'I', T_INT, &cfg.photo_interval, 0, 86400 },  /* a photo every N s, 0 — on command only */
    { "photo_quality",'J', T_INT, &cfg.photo_quality, 10, 99 },
#if FEAT_GUN
    { "photo_gun", 'O', T_INT, &cfg.photo_gun, 0, 1 },          /* on the timer, shoot gun too */
#endif
#if FEAT_ZOOM
    { "photo_zoom",'U', T_INT, &cfg.photo_zoom, 0, 1 },         /* photos of the main sensor with zoom, like the video */
#endif
    { "duration",  't', T_INT, &cfg.total_sec, 0, INT_MAX },    /* 0 — no limit */
    { "rotate",    'r', T_INT, &cfg.rot180,    0, 1 },
#if FEAT_LIGHT
    { "ir",        'n', T_INT, &cfg.ir,        0, 2 },          /* deprecated: with empty light, 1 and 2 → ir_mono */
    { "light",     0,   T_STR, cfg.light,      0, sizeof(cfg.light) },  /* illumination (5.30, 5.31): see LIGHT_MODES */
    { "light_night",0,  T_INT, &cfg.light_night, 0, 4095 },     /* sensor (GPADC) not above this — night */
    { "light_day", 0,   T_INT, &cfg.light_day, 0, 4095 },       /* not below this — day (in between — hysteresis) */
    { "light_hold",0,   T_INT, &cfg.light_hold, 1, 600 },       /* s, how long the condition must hold */
    { "white_bright",0, T_INT, &cfg.white_bright, 1, 100 },     /* white brightness in white mode, %; otherwise 100 */
    { "white_sec", 0,   T_INT, &cfg.white_sec, 1, 3600 },       /* s of light on motion (white_auto) and on a button */
#endif
#if FEAT_MOTION
    { "motion_min",0,   T_INT, &cfg.motion_min, 1, MS_COLS * MS_ROWS },   /* white_auto: MotionSearch cells with motion */
#endif
    { "isp_cfg",   'i', T_STR, cfg.ispcfg,     0, sizeof(cfg.ispcfg) },
    { "record",    'w', T_INT, &cfg.rec,       0, 1 },
    { "outdir",    'o', T_STR, cfg.outdir,     0, sizeof(cfg.outdir) },
    { "rtsp_port", 'p', T_INT, &cfg.rtsp_port, 0, 65535 },
    { "rtsp_path", 'P', T_STR, cfg.rtsp_path,  0, sizeof(cfg.rtsp_path) },
    { "rtsp_auth", 'a', T_STR, cfg.rtsp_auth,  0, sizeof(cfg.rtsp_auth) },
    /* Verbosity of the platform SDK's own log: what the levels mean is known only to it, so the variables
     * are given by the board (board_log_level, board_log_burst in defaults.h). A board without its own log gives stubs,
     * and the keys simply affect nothing — but stay, so that vrec.conf does not differ between cameras. */
    { "log_level", 'l', T_INT, &board_log_level, 0, 3 },
    { "log_burst", 'u', T_INT, &board_log_burst, 0, 1000000 },   /* messages from one place, then a counter; 0 — all */
#if FEAT_ZOOM
    { "zoom",      'z', T_INT, &cfg.zoom,      0, 10 },         /* step 1..10; 0 — zoom off (vrec.conf only: saves memory, LBC) */
    { "zoom_ratio",'Z', T_INT, &cfg.zoom_ratio, 110, 1000 },    /* how many times narrower B is than A, x100 */
    { "zoom_limit",'L', T_INT, &cfg.zoom_limit, 100, 800 },     /* digital zoom limit on B, x100 */
    { "zoom_x",    'X', T_INT, &cfg.zoom_x,    -200, 200 },     /* shift of the A centre to the B axis, pixels */
    { "zoom_y",    'Y', T_INT, &cfg.zoom_y,    -200, 200 },
    { "ae_trace",  'e', T_INT, &cfg.ae_trace,  0, 1 },          /* debugging: per-frame AE after switching A/B */
#endif
    { "lbc",       'j', T_INT, &cfg.lbc,       0, 1 },          /* VI → VENC frames in compressed LBC 2.0x, not NV21 */
#if FEAT_GUN
    { "gun",       'G', T_INT, &cfg.gun,       0, 1 },          /* second pipeline: vipp 1 (gun) */
    { "gun_width", 'K', T_INT, &cfg.gun_width, 128, 8192 },      /* like width/height: valid pairs come from the board */
    { "gun_height",'M', T_INT, &cfg.gun_height, 96, 8192 },
    { "gun_fps",   'F', T_INT, &cfg.gun_fps,   1, 240 },
    { "gun_bitrate",'B', T_INT, &cfg.gun_kbps, 0, 16384 },
    { "gun_rotate",'R', T_INT, &cfg.gun_rot180, 0, 1 },
    { "gun_record",'D', T_INT, &cfg.gun_rec,   0, 1 },
    { "gun_rtsp_path",'Q', T_STR, cfg.gun_rtsp_path, 0, sizeof(cfg.gun_rtsp_path) },
#endif
#if FEAT_NPU
    { "npu",       'N', T_INT, &cfg.npu,       0, 1 },          /* people detection on NPU: main sensor */
    { "npu_rate",  'A', T_INT, &cfg.npu_rate,  1, 15 }, /* NPU runs per second */
    { "npu_thr",   'C', T_INT, &cfg.npu_thr,   10, 95 },        /* score threshold, % */
    { "npu_model", 'V', T_STR, cfg.npu_model,  0, sizeof(cfg.npu_model) },
    { "npu_photo", 'd', T_INT, &cfg.npu_photo, 0, 1 },          /* photo when people appear */
    { "npu_classes", 0, T_STR, cfg.npu_classes, 0, sizeof(cfg.npu_classes) },   /* person,car,dog,... */
#endif
#if FEAT_GUN
    { "npu_gun",   0,   T_INT, &cfg.npu_gun,   0, 1 },          /* search for people on gun (with gun=1), independently of npu */
    { "gun_npu_thr", 0, T_INT, &cfg.gun_npu_thr, 10, 95 },      /* score threshold on gun, % */
    { "gun_npu_photo", 0, T_INT, &cfg.gun_npu_photo, 0, 1 },    /* photo when people appear on gun */
    /* out of letters — digits */
#endif
    { "rec_mode",  '1', T_INT, &cfg.rec_mode,  0, 2 },          /* 0 — continuous, 1 — on NPU event, 2 — on zone event */
    { "event_pre", '2', T_INT, &cfg.event_pre, 0, 10 },         /* s before the event (pre-buffer in RAM) */
    { "event_post",'3', T_INT, &cfg.event_post, 3, 600 },       /* s after the last detection */
#if FEAT_PTZ
    { "ptz",       '4', T_INT, &cfg.ptz,       0, 1 },          /* pan and tilt motors (ptz.c) */
    { "ptz_pan_steps",'5', T_INT, &cfg.ptz_pan_steps, 100, 8000 },   /* full pan travel between end stops, steps */
    { "ptz_tilt_steps",'6', T_INT, &cfg.ptz_tilt_steps, 50, 8000 },  /* full tilt travel, steps */
    { "ptz_pan_deg",'7', T_INT, &cfg.ptz_pan_deg, 10, 360 },    /* full pan travel, degrees (for display) */
    { "ptz_tilt_deg",'8', T_INT, &cfg.ptz_tilt_deg, 10, 360 },  /* full tilt travel, degrees */
    { "ptz_period",'9', T_INT, &cfg.ptz_period, 1, 255 },       /* step period in board units; the working range is held by its hal_ptz.c */
#endif
    { "container", '0', T_STR, cfg.container,  0, sizeof(cfg.container) },  /* ts | h264 (mux.c) */
    /* out of digits too */
#if FEAT_WEBRTC
    { "webrtc_port",'@', T_INT, &cfg.webrtc_port, 0, 65535 },  /* UDP WebRTC (webrtc.c), 0 — off */
#endif
#if FEAT_PTZ
    { "ptz_pan_reverse",'#', T_INT, &cfg.ptz_pan_reverse, 0, 1 },   /* left/right reversed in the API (cgi-bin/api only) */
    { "ptz_pan_shift", 0, T_INT, &cfg.ptz_pan_shift, -5000, 5000 },  /* zones follow the scene: frame fraction per pan step × 1e5 */
    { "ptz_tilt_shift", 0, T_INT, &cfg.ptz_tilt_shift, -5000, 5000 },  /* same per tilt step; 0 — zones do not move */
    { "ptz_pan_backlash", 0, T_INT, &cfg.ptz_pan_backlash, 0, 200 },    /* pan backlash, steps (ptz.c); 0 — ignore */
    { "ptz_tilt_backlash", 0, T_INT, &cfg.ptz_tilt_backlash, 0, 200 },  /* same for tilt */
#endif
#if FEAT_AUDIO
    { "audio",     '$', T_STR, cfg.audio,      0, sizeof(cfg.audio) },   /* off | aac | g711a (audio.c, 5.20) */
    { "audio_rate",'%', T_INT, &cfg.audio_rate, 8000, 16000 }, /* Hz: 8000 or 16000 */
    { "audio_bitrate",'^', T_INT, &cfg.audio_kbps, 16, 128 },  /* AAC, kbit/s */
    { "mic_gain",  '&', T_INT, &cfg.mic_gain,   0, 31 },          /* analog microphone gain, dB */
    { "audio_dump",'*', T_STR, cfg.audio_dump, 0, sizeof(cfg.audio_dump) },  /* check: audio packets into a file */
    { "audio_record",'(', T_INT, &cfg.audio_record, 0, 1 },   /* audio into .ts files (audio=aac only) */
    { "audio_live",')', T_INT, &cfg.audio_live, 0, 1 },       /* audio into RTSP and WebRTC */
    { "agc",       '[', T_INT, &cfg.agc,       0, 1 },          /* audio AGC (audio.c) */
    { "agc_target",']', T_INT, &cfg.agc_target, -40, -3 },      /* target level, dBFS (RMS) */
    { "agc_max_gain",'{', T_INT, &cfg.agc_max_gain, 0, 30 },    /* AGC gain limit, dB */
    { "agc_speed", '}', T_INT, &cfg.agc_speed, 1, 30 },         /* gain rise, dB/s */
    { "agc_noise_floor",'~', T_INT, &cfg.agc_noise_floor, -80, -20 },   /* below this — do not amplify further, dBFS */
    { "aec",       0,   T_INT, &cfg.aec,       0, 1 },          /* speaker echo cancellation (AEC MPP, 5.21) */
    { "aec_delay", 0,   T_INT, &cfg.aec_delay, 0, 500 },        /* AEC reference delay, ms */
    { "ans",       0,   T_INT, &cfg.ans,       0, 1 },          /* MPP noise reduction (before AGC) */
    { "ans_mode",  0,   T_INT, &cfg.ans_mode,  0, 3 },          /* 0..3: stronger — more voice distortion */
#endif
#if FEAT_OSD
    { "osd",       '!', T_INT, &cfg.osd,       0, 1 },          /* OSD on the picture (osd.c, 5.28) */
    { "osd_items", '=', T_STR, cfg.osd_items,  0, sizeof(cfg.osd_items) },  /* time,text,res,fps,kbps,rec,file,boxes */
    { "osd_text",  '<', T_STR, cfg.osd_text,   0, sizeof(cfg.osd_text) },   /* custom text: Latin, Cyrillic, digits, punctuation */
    { "osd_time_fmt",'+', T_STR, cfg.osd_time_fmt, 0, sizeof(cfg.osd_time_fmt) },   /* strftime */
    { "osd_pos",   '>', T_STR, cfg.osd_pos,    0, sizeof(cfg.osd_pos) },    /* tl | tr | bl | br */
    { "mask",      '|', T_STR, cfg.mask,       0, sizeof(cfg.mask) },       /* main masks: x0,y0,x1,y1 | p:x,y,...; % */
#endif
#if FEAT_GUN
    { "gun_mask",  '.', T_STR, cfg.gun_mask,   0, sizeof(cfg.gun_mask) },   /* gun masks */
    { "gun_osd",   0,   T_INT, &cfg.gun_osd,   0, 1 },          /* gun OSD: the same keys with gun_, own values */
    { "gun_osd_items", 0, T_STR, cfg.gun_osd_items, 0, sizeof(cfg.gun_osd_items) },
    { "gun_osd_text", 0, T_STR, cfg.gun_osd_text, 0, sizeof(cfg.gun_osd_text) },
    { "gun_osd_time_fmt", 0, T_STR, cfg.gun_osd_time_fmt, 0, sizeof(cfg.gun_osd_time_fmt) },
    { "gun_osd_pos", 0, T_STR, cfg.gun_osd_pos, 0, sizeof(cfg.gun_osd_pos) },
#endif
#if FEAT_SPEAKER
    { "spk",       0,   T_INT, &cfg.spk,       0, 1 },          /* speaker (speaker.c, 5.21) */
    { "spk_volume",0,   T_INT, &cfg.spk_volume, 0, 100 },       /* volume: 100 = 0 dB, step 0.4 dB */
    { "spk_max",   0,   T_INT, &cfg.spk_max,   0, 100 },        /* volume limit */
    { "spk_talk_volume",0, T_INT, &cfg.spk_talk_volume, 0, 100 },  /* talk volume (intercom) */
    { "spk_talk_agc",0,  T_INT, &cfg.spk_talk_agc, 0, 1 },     /* AGC for voice from the browser */
#endif
};
#define NOPTS (sizeof(opts) / sizeof(opts[0]))

/* ---------- vrec.conf and keys ---------- */

static int set_opt(const struct opt *o, const char *val, const char *where)
{
    const char *c;

    if (o->type == T_INT) {
        char *end;
        long v;

        errno = 0;
        v = strtol(val, &end, 10);
        if (errno || end == val || *end || v < o->min || v > o->max) {
            fprintf(stderr, "vrec: %s: %s=%s: need integer %d..%d\n", where, o->key, val, o->min, o->max);
            return -1;
        }
        *(int *)o->p = (int)v;
        return 0;
    }
    if (strlen(val) >= (size_t)o->max) {
        fprintf(stderr, "vrec: %s: %s: longer than %d chars\n", where, o->key, o->max - 1);
        return -1;
    }
    for (c = val; *c; c++) {
        if ((unsigned char)*c < 0x20) {
            fprintf(stderr, "vrec: %s: %s: control character\n", where, o->key);
            return -1;
        }
    }
    strcpy(o->p, val);
    return 0;
}

static char *trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

/* key=value, # — comment. must = 0: the file may be absent. Returns 0, 1 — no file, -1 — error. */
int load_conf(const char *path, int must)
{
    char line[512], where[300];
    unsigned i, n = 0;
    FILE *f;
    int rc = 0;

    defaults_once();
    f = fopen(path, "r");
    if (!f) {
        if (!must && errno == ENOENT)
            return 1;
        fprintf(stderr, "vrec: %s: %s\n", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        char *s, *eq;

        n++;
        snprintf(where, sizeof(where), "%s:%u", path, n);
        if (!strchr(line, '\n') && !feof(f)) {
            fprintf(stderr, "vrec: %s: line too long\n", where);
            rc = -1;
            break;
        }
        s = trim(line);
        if (!*s || *s == '#')
            continue;
        eq = strchr(s, '=');
        if (!eq) {
            fprintf(stderr, "vrec: %s: need key=value\n", where);
            rc = -1;
            break;
        }
        *eq = '\0';
        s = trim(s);
        for (i = 0; i < NOPTS && strcmp(opts[i].key, s); i++)
            ;
        if (i == NOPTS) {
            fprintf(stderr, "vrec: %s: unknown key '%s'\n", where, s);
            rc = -1;
            break;
        }
        if (set_opt(&opts[i], trim(eq + 1), where)) {
            rc = -1;
            break;
        }
    }
    fclose(f);
    return rc;
}

/* Checks that involve more than one setting. */
static int check_cfg(void)
{
    /*
     * First, what the camera cannot come up without and what the board had to set (defaults.h). This is not
     * a user error but a board build error, so it speaks plainly of board_defaults: otherwise
     * the first symptom would be a division by zero or an empty path somewhere in the encoder.
     */
    if (cfg.width <= 0 || cfg.height <= 0 || cfg.fps <= 0 || cfg.sensor_fps <= 0) {
        fprintf(stderr, "vrec: board_defaults() left the frame unset (%dx%d @ %d, sensor %d): "
                "a board must set width, height, fps and sensor_fps\n",
                cfg.width, cfg.height, cfg.fps, cfg.sensor_fps);
        return -1;
    }
    if (!cfg.container[0] || !cfg.full_policy[0]) {     /* status is not included here: -S "" — "do not write" (api) */
        fprintf(stderr, "vrec: board_defaults() left container or full_policy empty\n");
        return -1;
    }
#if FEAT_LIGHT
    if (!cfg.light[0])                  /* old vrec.conf: ir=0|1|2 */
        snprintf(cfg.light, sizeof(cfg.light), "%s", LIGHT_MODES[cfg.ir ? L_IR_MONO : L_OFF]);
    if (!strcmp(cfg.light, "ir_color"))  /* the mode is removed, an old vrec.conf must not leave the camera without video */
        snprintf(cfg.light, sizeof(cfg.light), "%s", LIGHT_MODES[L_IR_MONO]);
    if (light_mode_idx(cfg.light) < 0) {
        fprintf(stderr, "vrec: light must be off, ir_mono, white, white_night or white_auto\n");
        return -1;
    }
    if (cfg.light_night >= cfg.light_day) {
        fprintf(stderr, "vrec: light_night must be below light_day\n");
        return -1;
    }
#endif
    /*
     * A size not from the board table — lower it to the largest one the board accepts, rather than leave
     * the camera without video: vrec.conf may still hold a value from a previous firmware (that is how on V851SE
     * 1920x1080, which stopped fitting in memory, was removed). The board lists sizes in descending order, so the valid
     * maximum is the first entry.
     */
    board_sizes();
    if (size_idx(cfg.width, cfg.height) < 0) {
        fprintf(stderr, "vrec: width x height %dx%d is not supported by this board, using %dx%d\n",
                cfg.width, cfg.height, sizes[0].w, sizes[0].h);
        cfg.width = sizes[0].w;
        cfg.height = sizes[0].h;
    }
#if FEAT_GUN
    if (size_idx(cfg.gun_width, cfg.gun_height) < 0) {
        fprintf(stderr, "vrec: gun_width x gun_height %dx%d is not supported by this board, using %dx%d\n",
                cfg.gun_width, cfg.gun_height, sizes[0].w, sizes[0].h);
        cfg.gun_width = sizes[0].w;
        cfg.gun_height = sizes[0].h;
    }
#endif
    /* sensor_fps was lowered but fps stayed the same — lower it rather than leave the camera without video. */
    if (cfg.fps > cfg.sensor_fps) {
        fprintf(stderr, "vrec: fps %d above sensor_fps %d, using %d\n", cfg.fps, cfg.sensor_fps, cfg.sensor_fps);
        cfg.fps = cfg.sensor_fps;
    }
#if FEAT_GUN
    if (cfg.gun_fps > cfg.sensor_fps) {
        fprintf(stderr, "vrec: gun_fps %d above sensor_fps %d, using %d\n", cfg.gun_fps, cfg.sensor_fps, cfg.sensor_fps);
        cfg.gun_fps = cfg.sensor_fps;
    }
#endif
    if (check_size("width x height", cfg.width, cfg.height, "fps", cfg.fps))
        return -1;
    if (cfg.kbps && cfg.kbps < 64) {
        fprintf(stderr, "vrec: bitrate: 0 (by frame size) or 64..16384 kbit/s\n");
        return -1;
    }
#if FEAT_GUN
    if (check_size("gun_width x gun_height", cfg.gun_width, cfg.gun_height, "gun_fps", cfg.gun_fps))
        return -1;
    if (cfg.gun_kbps && cfg.gun_kbps < 64) {
        fprintf(stderr, "vrec: gun_bitrate: 0 (by frame size) or 64..16384 kbit/s\n");
        return -1;
    }
#endif
    if (!cfg.rec && !cfg.rtsp_port && !cfg.webrtc_port) {
        fprintf(stderr, "vrec: record=0 and rtsp_port=0, webrtc_port=0: nothing to do\n");
        return -1;
    }
#if FEAT_NPU
    {                                       /* npu_classes: COCO names (coco.c) or classN, comma-separated */
        char buf[sizeof(cfg.npu_classes)], *t, *save = NULL;

        snprintf(buf, sizeof(buf), "%s", cfg.npu_classes);
        for (t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            while (*t == ' ')
                t++;
            if (coco_index(t) < 0 && (strncmp(t, "class", 5) || t[5] < '0' || t[5] > '9')) {
                fprintf(stderr, "vrec: npu_classes: unknown class '%s' (COCO names: person, car, truck, bus, "
                        "motorbike, bicycle, cat, dog, bird, ...)\n", t);
                return -1;
            }
        }
    }
    /* rec_mode=1 — recording on people, only the NPU gives that. rec_mode=2 — on zones: motion works there. */
    if (cfg.rec_mode == 1 && !cfg.npu
# if FEAT_GUN
        && !(cfg.npu_gun && cfg.gun)
# endif
        ) {
        fprintf(stderr, "vrec: rec_mode=1 (record on person events) needs npu=1"
# if FEAT_GUN
                " or npu_gun=1"
# endif
                "\n");
        return -1;
    }
#else
    if (cfg.rec_mode == 1) {
        fprintf(stderr, "vrec: rec_mode=1 (record on person events) needs a board with an NPU\n");
        return -1;
    }
#endif
    if (cfg.rtsp_port && !cfg.rtsp_path[0]) {
        fprintf(stderr, "vrec: empty rtsp_path\n");
        return -1;
    }
#if FEAT_ZOOM
    if (cfg.zoom && cfg.vipp != 0) {
        fprintf(stderr, "vrec: zoom needs vipp 0 (sensor pair A/B)\n");
        return -1;
    }
#endif
#if FEAT_GUN
    if (cfg.gun && cfg.vipp != 0) {
        fprintf(stderr, "vrec: gun=1 runs vipp 1 as the second pipeline, the main one must be vipp 0\n");
        return -1;
    }
    if (cfg.gun && cfg.rtsp_port && (!cfg.gun_rtsp_path[0] || !strcmp(cfg.gun_rtsp_path, cfg.rtsp_path))) {
        fprintf(stderr, "vrec: gun_rtsp_path must be non-empty and differ from rtsp_path\n");
        return -1;
    }
    if (cfg.gun && !cfg.gun_rec && !cfg.rtsp_port && !cfg.webrtc_port) {
        fprintf(stderr, "vrec: gun_record=0 and rtsp_port=0, webrtc_port=0: nothing to do for gun\n");
        return -1;
    }
#endif
#if FEAT_AUDIO
    if (audio_codec_parse(cfg.audio) < 0) {
        fprintf(stderr, "vrec: audio must be off, aac or g711a\n");
        return -1;
    }
    if (cfg.audio_rate != 8000 && cfg.audio_rate != 16000) {
        fprintf(stderr, "vrec: audio_rate must be 8000 or 16000\n");
        return -1;
    }
    /* With audio=off, audio recording is just a saved choice: otherwise sound could not be turned off without unsetting it. */
    if (cfg.audio_record && strcmp(cfg.audio, "aac") && strcmp(cfg.audio, "off")) {
        fprintf(stderr, "vrec: audio_record=1 needs audio=aac (sound in MPEG-TS files)\n");
        return -1;
    }
    if (cfg.audio_record && strcmp(cfg.audio, "off") && strcmp(cfg.container, "ts")) {
        fprintf(stderr, "vrec: audio_record=1 needs container=ts\n");
        return -1;
    }
    if (!strcmp(cfg.audio, "g711a") && cfg.audio_rate != 8000) {
        fprintf(stderr, "vrec: audio=g711a needs audio_rate=8000\n");
        return -1;
    }
#endif
    if (mux_parse(cfg.container) < 0) {
        fprintf(stderr, "vrec: container must be ts or h264\n");
        return -1;
    }
    if (strcmp(cfg.full_policy, "oldest") && strcmp(cfg.full_policy, "all") && strcmp(cfg.full_policy, "stop") &&
        strcmp(cfg.full_policy, "photo")) {
        fprintf(stderr, "vrec: full_policy must be oldest, all, stop or photo\n");
        return -1;
    }
    if (cfg.photo_interval && !cfg.rec) {
        fprintf(stderr, "vrec: photo_interval needs record=1 (photos go to the recordings partition)\n");
        return -1;
    }
    if (cfg.photo_interval && cfg.photo_interval < 5) {
        fprintf(stderr, "vrec: photo_interval: 0 (off) or at least 5 s\n");
        return -1;
    }
#if FEAT_OSD
    if (osd_pos_parse(cfg.osd_pos) < 0
# if FEAT_GUN
        || osd_pos_parse(cfg.gun_osd_pos) < 0
# endif
        ) {
        fprintf(stderr, "vrec: osd_pos must be tl, tr, bl or br\n");
        return -1;
    }
    if (osd_mask_check(cfg.mask, 0) < 0
# if FEAT_GUN
        || osd_mask_check(cfg.gun_mask, 1) < 0
# endif
        ) {
        fprintf(stderr, "vrec: mask: up to 4 shapes separated by ';', in %% of the frame (0..100): "
                "rectangle x0,y0,x1,y1 (x1 > x0, y1 > y0) or polygon p:x,y,x,y,x,y,... (3..8 points); optional tail "
                "@pan,tilt (main mask only: PTZ head position in steps 0..8191; then -100..200 %% allowed)\n");
        return -1;
    }
    if (osd_items_parse(cfg.osd_items) < 0
# if FEAT_GUN
        || osd_items_parse(cfg.gun_osd_items) < 0
# endif
        ) {
        fprintf(stderr, "vrec: osd_items: comma-separated list of time, text, res, fps, kbps, rec, file, boxes\n");
        return -1;
    }
    if (osd_text_check(cfg.osd_text) || osd_text_check(cfg.osd_time_fmt)
# if FEAT_GUN
        || osd_text_check(cfg.gun_osd_text) || osd_text_check(cfg.gun_osd_time_fmt)
# endif
        ) {
        fprintf(stderr, "vrec: osd_text, osd_time_fmt: UTF-8 with Latin, Cyrillic, digits, punctuation, No and degree sign only (the OSD font has no other letters), without \" \\ { }\n");
        return -1;
    }
#endif
    if (cfg.rtsp_auth[0] && (!strchr(cfg.rtsp_auth, ':') || cfg.rtsp_auth[0] == ':')) {
        fprintf(stderr, "vrec: rtsp_auth must be user:password\n");
        return -1;
    }
    return 0;
}

/* All settings as one object. The RTSP password is not output: "user:*". */
void json_config(FILE *f)
{
    struct json j;
    unsigned i;

    json_open(&j, f);
    json_obj(&j, NULL);
    for (i = 0; i < NOPTS; i++) {
        const struct opt *o = &opts[i];

        if (o->type == T_INT) {
            json_int(&j, o->key, *(int *)o->p);
        } else if (o->p == cfg.rtsp_auth && cfg.rtsp_auth[0]) {
            char user[sizeof(cfg.rtsp_auth) + 2];

            snprintf(user, sizeof(user), "%.*s:*", (int)strcspn(cfg.rtsp_auth, ":"), cfg.rtsp_auth);
            json_str_kv(&j, o->key, user);
        } else {
            json_str_kv(&j, o->key, o->p);
        }
    }
    json_end(&j);
}

/*
 * Help text. There used to be a hand-written list of defaults here ("-W 1280 -H 720 -f 15 ..."); now
 * the defaults are set by the board, so such a list would lie on any other camera. The numbers printed are those
 * now in cfg: usage is called after board_defaults, that is, these are the board defaults (and if -c has already
 * been read — what will result).
 *
 * The list of keys is not duplicated either: it is derived from the opts table, which is the only source
 * of truth here about which keys exist.
 */
static void usage(void)
{
    board_sizes();
    fprintf(stderr, "usage: vrec [-c conf] [-T] [-S status.json] [-h]");
    for (unsigned i = 0; i < NOPTS; i++)
        if (opts[i].flag)
            fprintf(stderr, " [-%c %s]", opts[i].flag, opts[i].key);
    fprintf(stderr,
            "\n  -c conf        settings file (default " VREC_CONF ", used if it exists)\n"
            "  -S status.json where to write the status (default %s)\n"
            "  -T             check the settings, print them as JSON and exit\n"
            "  -h             this help\n",
            cfg.status);

    fprintf(stderr, "\nframe sizes (-W x -H, -K x -M): ");
    print_sizes(stderr);
    fprintf(stderr, "\nfps (-f, -F), not above sensor_fps=%d: ", cfg.sensor_fps);
    print_fps(stderr, 0);
    fprintf(stderr, "\nfps by size (-f, -F): ");         /* this line is parsed by cgi-bin/api (vrec_help) */
    for (int i = 0; i < nsizes; i++) {
        fprintf(stderr, "%s%dx%d=", i ? " " : "", sizes[i].w, sizes[i].h);
        print_fps(stderr, 0);
    }
    fprintf(stderr, "\nbitrate 0 (auto) at %d fps by size, x(fps+5)/%d at other fps:", fps_ref, fps_ref + 5);
    for (int i = 0; i < nsizes; i++)
        fprintf(stderr, " %dx%d=%d", sizes[i].w, sizes[i].h, sizes[i].kbps);
    fprintf(stderr, "\nsegment MiB limit: %d (FAT32)\n", SEG_MAX_MB);

    /* Keys and what is in them now: the board default is visible right here, no need to make it up. */
    fprintf(stderr, "\nconf keys (key=value in " VREC_CONF ", or the flag), current values:\n");
    for (unsigned i = 0; i < NOPTS; i++) {
        const struct opt *o = &opts[i];

        fprintf(stderr, "  %-18s", o->key);
        if (o->flag)
            fprintf(stderr, " -%c ", o->flag);
        else
            fprintf(stderr, "    ");    /* a vrec.conf-only key: no letters or digits left */
        if (o->type == T_INT)
            fprintf(stderr, " = %-10d  (%d..%d)", *(int *)o->p, o->min, o->max);
        else if (o->p == cfg.rtsp_auth && cfg.rtsp_auth[0])
            fprintf(stderr, " = user:*");   /* the password is not shown, as in json_config */
        else
            fprintf(stderr, " = %s", (const char *)o->p);
        fputc('\n', stderr);
    }
}

/* Command line keys. The settings file (-c) is read earlier, in main, so that the keys override it. */
int parse_args(int argc, char **argv, int *test)
{
    char optstr[2 * NOPTS + 8], where[4];
    unsigned i, n = 0;
    int opt;

    defaults_once();                    /* vrec.conf might not exist: load_conf then returned earlier */

    for (i = 0; i < NOPTS; i++) {
        if (!opts[i].flag)                  /* a vrec.conf-only key: no letters or digits left */
            continue;
        optstr[n++] = opts[i].flag;
        optstr[n++] = ':';
    }
    strcpy(optstr + n, "c:S:Th");
    while ((opt = getopt(argc, argv, optstr)) != -1) {
        switch (opt) {
        case 'c': break;
        case 'S': snprintf(cfg.status, sizeof(cfg.status), "%s", optarg); break;
        case 'T': *test = 1; break;
        default:
            for (i = 0; i < NOPTS && (!opts[i].flag || opts[i].flag != opt); i++)
                ;
            if (i == NOPTS) {
                usage();
                return -1;
            }
            snprintf(where, sizeof(where), "-%c", opt);
            if (set_opt(&opts[i], optarg, where))
                return -1;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "vrec: extra argument '%s'\n", argv[optind]);
        return -1;
    }
    return check_cfg();
}
