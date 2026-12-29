/*
 * core.h — common application state: settings and pipelines. There are no platform types here:
 * everything that was ISP_DEV/VENC_CHN/VencHeaderData is hidden behind hal_priv.
 *
 * Came from openipc_v851se/app/src/vrec/core.h; the gun_* and zoom_* fields were removed where
 * the board does not have them (FEAT_GUN, FEAT_ZOOM), and the dependency on MPP headers was broken.
 */
#ifndef IPCAM_CORE_H
#define IPCAM_CORE_H

#include <pthread.h>
#include <signal.h>

#include "core/board.h"
#include "core/ipcam.h"

enum { IR_OFF, IR_MONO };               /* IR off; on + black and white */

struct vrec_cfg {
    /* ---------- main pipeline video ---------- */
    int sensor_fps, ae_min_fps;
    int vipp, width, height, fps, kbps, gop_sec, seg_sec, total_sec, rot180, rec;
    int rtsp_port, webrtc_port, ir;
    int lbc;

    /* ---------- recording and space ---------- */
    int seg_mb, min_free_mb, min_free_pct, max_rec_mb, keep_days;
    int rec_mode, event_pre, event_post;
    char outdir[256], full_policy[8], container[8];

    /* ---------- photo ---------- */
    int photo_interval, photo_quality;

    /* ---------- network ---------- */
    char rtsp_path[64], rtsp_auth[64];

    /* ---------- OSD and masks ---------- */
    int osd;
    char osd_items[64], osd_text[128], osd_time_fmt[128], osd_pos[4];
    char mask[384];                     /* "x0,y0,x1,y1[@pan,tilt];p:x,y,...;..." in % of the frame */

    char ispcfg[256];
    char status[128];

#if FEAT_PTZ
    int ptz, ptz_pan_steps, ptz_tilt_steps, ptz_pan_deg, ptz_tilt_deg, ptz_period;
    int ptz_pan_reverse, ptz_pan_shift, ptz_tilt_shift, ptz_pan_backlash, ptz_tilt_backlash;
#endif
#if FEAT_ZOOM
    int zoom, zoom_ratio, zoom_limit, zoom_x, zoom_y, ae_trace;
    int photo_zoom;                     /* photos of the main sensor with zoom, like video (photo.c) */
#endif
#if FEAT_NPU
    int npu, npu_rate, npu_thr, npu_photo;
    char npu_model[128], npu_classes[160];
#endif
#if FEAT_MOTION
    int motion_min;
#endif
#if FEAT_AUDIO
    int audio_rate, audio_kbps, mic_gain, audio_record, audio_live;
    int agc, agc_target, agc_max_gain, agc_speed, agc_noise_floor;
    int aec, aec_delay, ans, ans_mode;
    char audio[8], audio_dump[128];
#endif
#if FEAT_SPEAKER
    int spk, spk_volume, spk_max, spk_talk_volume, spk_talk_agc;
#endif
#if FEAT_LIGHT
    int white_bright, white_sec, light_night, light_day, light_hold;
    char light[16];
#endif
#if FEAT_GUN
    int gun, gun_width, gun_height, gun_fps, gun_kbps, gun_rot180, gun_rec;
    int gun_osd, photo_gun, gun_npu_thr, gun_npu_photo, npu_gun, gun_ae_min_fps;
    char gun_osd_items[64], gun_osd_text[128], gun_osd_time_fmt[128], gun_osd_pos[4];
    char gun_mask[384], gun_rtsp_path[64];
#endif
};
extern struct vrec_cfg cfg;

/*
 * Pipeline: sensor → VI + ISP → encoder → files, RTSP, WebRTC.
 * 0 — main, 1 — gun (only with FEAT_GUN).
 *
 * Platform descriptors (ISP channel, encoder channel, stream header) are in hal_priv:
 * only the HAL creates, reads and frees it.
 */
struct pipe {
    int id, vipp, width, height, fps, kbps, rot180, rec;
    const char *rtsp_path, *suffix;     /* suffix — in the file name after the time */

    void *hal_priv;

    int isp_on;                         /* ISP is running: the profile can be changed on the fly */
    int vipp_on, chn_on, venc_on, bound, recv_on, thread_on;
    const void *hdr;                    /* encoder SPS/PPS (hal_venc_header), HAL memory */
    unsigned hdr_len;                   /* 0 — no header */

    int rtsp;                           /* RTSP stream id or -1 */
    int webrtc;                         /* WebRTC stream id or -1 */

    pthread_t th;
    volatile int done;                  /* encoder thread has finished */
    volatile int stop;                  /* stop only this pipeline */

    /* For /tmp/vrec.json, under g_smtx. */
    const char *state;                  /* starting, running, stopped, error, low_memory */
    double fps_now, kbps_now;
    volatile int sec_fps, sec_kbps;     /* over the last second: for OSD, without g_smtx */
    volatile double last_frame;         /* now_sec() of the last frame from the encoder: watchdog */
    unsigned long frames, no_frame;
    int clients, wclients;              /* RTSP, WebRTC */
    char file[300];
};
extern struct pipe pipes[NPIPES];
extern int npipes;

static inline const char *pipe_name(const struct pipe *p)
{
#if FEAT_GUN
    return p->id ? "gun" : "main";
#else
    (void)p; return "main";
#endif
}

/* ---------- conf.c: settings — vrec.conf, command line switches, checks ---------- */

#define REC_READY "/tmp/rec.ready"      /* start.sh: the recordings partition is mounted, the file holds the path */
#define VREC_STATUS "/tmp/vrec.json"
#ifndef VREC_CONF
#define VREC_CONF "/media/custom/app/vrec.conf"
#endif
#ifndef PTZ_PRESETS
#define PTZ_PRESETS "/media/custom/app/ptz.conf"    /* PTZ presets: written by cgi-bin/api, ptz.c reads the "boot" slot */
#endif
#ifndef PTZ_LAST
#define PTZ_LAST "/media/custom/app/ptz.last"       /* last PTZ position: survives a reboot (ptz.c) */
#endif

int load_conf(const char *path, int must);
int parse_args(int argc, char **argv, int *test);
void json_config(FILE *f);
int auto_kbps(int w, int h, int fps);

/* ---------- status.c: /tmp/vrec.json ---------- */

extern pthread_mutex_t g_smtx;
void status_init(void);
void status_write(const char *state);

/* ---------- pipe.c: the pipeline as a whole (common; hardware — via HAL) ---------- */

void pipe_init(struct pipe *p, int id);
int pipe_start(struct pipe *p);         /* assemble: capture, encoder, overlay; frames do not flow yet */
int pipe_run(struct pipe *p);           /* start the frames; hdr exists after it */
void pipe_stop(struct pipe *p);         /* tear down everything that managed to be assembled */
int pipe_running(const struct pipe *p);

/* ---------- record.c: encoder thread — frames to RTSP, WebRTC and files ---------- */

#define SEG_MAX_MB 4000                 /* FAT32: a file under 4 GiB; margin for a GOP */
void *record_thread(void *arg);         /* arg — struct pipe * */

/* ---------- vrec.c: main ---------- */

extern volatile sig_atomic_t g_stop;
extern char photo_dir[256];
extern char thumb_dir[256];

#endif
