/*
 * core.h — общее состояние приложения: настройки и конвейеры. Платформенных типов здесь нет:
 * всё, что было ISP_DEV/VENC_CHN/VencHeaderData, спрятано за hal_priv.
 *
 * Пришло из openipc_v851se/app/src/vrec/core.h; оттуда убраны поля gun_* и zoom_* там, где
 * плата их не имеет (FEAT_GUN, FEAT_ZOOM), и разорвана зависимость от заголовков MPP.
 */
#ifndef IPCAM_CORE_H
#define IPCAM_CORE_H

#include <pthread.h>
#include <signal.h>

#include "core/board.h"
#include "core/ipcam.h"

enum { IR_OFF, IR_MONO };               /* ИК выкл; вкл + ч/б */

struct vrec_cfg {
    /* ---------- видео основного конвейера ---------- */
    int sensor_fps, ae_min_fps;
    int vipp, width, height, fps, kbps, gop_sec, seg_sec, total_sec, rot180, rec;
    int rtsp_port, webrtc_port, ir;
    int lbc;

    /* ---------- запись и место ---------- */
    int seg_mb, min_free_mb, min_free_pct, max_rec_mb, keep_days;
    int rec_mode, event_pre, event_post;
    char outdir[256], full_policy[8], container[8];

    /* ---------- фото ---------- */
    int photo_interval, photo_quality;

    /* ---------- сеть ---------- */
    char rtsp_path[64], rtsp_auth[64];

    /* ---------- OSD и маски ---------- */
    int osd;
    char osd_items[64], osd_text[128], osd_time_fmt[128], osd_pos[4];
    char mask[384];                     /* "x0,y0,x1,y1[@pan,tilt];p:x,y,...;..." в % кадра */

    char ispcfg[256];
    char status[128];

#if FEAT_PTZ
    int ptz, ptz_pan_steps, ptz_tilt_steps, ptz_pan_deg, ptz_tilt_deg, ptz_period;
    int ptz_pan_reverse, ptz_pan_shift, ptz_tilt_shift, ptz_pan_backlash, ptz_tilt_backlash;
#endif
#if FEAT_ZOOM
    int zoom, zoom_ratio, zoom_limit, zoom_x, zoom_y, ae_trace;
    int photo_zoom;                     /* фото основного сенсора с зумом, как видео (photo.c) */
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
 * Конвейер: сенсор → VI + ISP → энкодер → файлы, RTSP, WebRTC.
 * 0 — основной, 1 — gun (только при FEAT_GUN).
 *
 * Платформенные дескрипторы (канал ISP, канал кодера, заголовок потока) лежат в hal_priv:
 * его заводит, читает и освобождает только HAL.
 */
struct pipe {
    int id, vipp, width, height, fps, kbps, rot180, rec;
    const char *rtsp_path, *suffix;     /* suffix — в имени файла после времени */

    void *hal_priv;

    int isp_on;                         /* ISP запущен: профиль можно менять на ходу */
    int vipp_on, chn_on, venc_on, bound, recv_on, thread_on;
    const void *hdr;                    /* SPS/PPS кодера (hal_venc_header), память HAL */
    unsigned hdr_len;                   /* 0 — заголовка нет */

    int rtsp;                           /* id потока RTSP или -1 */
    int webrtc;                         /* id потока WebRTC или -1 */

    pthread_t th;
    volatile int done;                  /* поток кодера закончил */
    volatile int stop;                  /* остановить только этот конвейер */

    /* Для /tmp/vrec.json, под g_smtx. */
    const char *state;                  /* starting, running, stopped, error, low_memory */
    double fps_now, kbps_now;
    volatile int sec_fps, sec_kbps;     /* за последнюю секунду: для OSD, без g_smtx */
    volatile double last_frame;         /* now_sec() последнего кадра из кодера: сторож */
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

/* ---------- conf.c: настройки — vrec.conf, ключи командной строки, проверки ---------- */

#define REC_READY "/tmp/rec.ready"      /* start.sh: раздел записей смонтирован, в файле — путь */
#define VREC_STATUS "/tmp/vrec.json"
#ifndef VREC_CONF
#define VREC_CONF "/media/custom/app/vrec.conf"
#endif
#ifndef PTZ_PRESETS
#define PTZ_PRESETS "/media/custom/app/ptz.conf"    /* пресеты PTZ: пишет cgi-bin/api, ptz.c читает слот «boot» */
#endif
#ifndef PTZ_LAST
#define PTZ_LAST "/media/custom/app/ptz.last"       /* последнее положение PTZ: переживает перезагрузку (ptz.c) */
#endif

int load_conf(const char *path, int must);
int parse_args(int argc, char **argv, int *test);
void json_config(FILE *f);
int auto_kbps(int w, int h, int fps);

/* ---------- status.c: /tmp/vrec.json ---------- */

extern pthread_mutex_t g_smtx;
void status_init(void);
void status_write(const char *state);

/* ---------- pipe.c: конвейер как целое (общий; железо — через HAL) ---------- */

void pipe_init(struct pipe *p, int id);
int pipe_start(struct pipe *p);         /* собрать: захват, кодер, наложение; кадры ещё не идут */
int pipe_run(struct pipe *p);           /* пустить кадры; после него есть hdr */
void pipe_stop(struct pipe *p);         /* разобрать всё, что успело собраться */
int pipe_running(const struct pipe *p);

/* ---------- record.c: поток кодера — кадры в RTSP, WebRTC и файлы ---------- */

#define SEG_MAX_MB 4000                 /* FAT32: файл меньше 4 ГиБ; запас на GOP */
void *record_thread(void *arg);         /* arg — struct pipe * */

/* ---------- vrec.c: main ---------- */

extern volatile sig_atomic_t g_stop;
extern char photo_dir[256];
extern char thumb_dir[256];

#endif
