/*
 * ipcam.h — интерфейсы общих модулей, не зависящих от платформы: их включают и модули,
 * ничего не знающие о видеотракте (store.c, mux.c, zones.c, ...). Общее состояние —
 * в core.h, железо — в include/hal/.
 *
 * Пришло из openipc_v851se/app/src/vrec/vrec.h. Отличия:
 *   — секции под FEAT_*: функции отсутствующей на плате подсистемы объявлены заглушками
 *     (static inline), так что вызывающий код не обкладывается #if; заглушка *_json обязана
 *     напечатать null — ключ перед ней уже стоит (json_raw), и пустое место ломает весь JSON;
 *   — ptz_* больше не упоминает TMI8150: чип — дело hal_ptz;
 *   — MotionSearch кодера заменён на карту движения от hal_motion (сетка та же).
 */
#ifndef IPCAM_H
#define IPCAM_H

#include <signal.h>
#include <stdint.h>
#include <stdio.h>

#include "core/board.h"
#include "core/log.h"

struct pipe;                            /* core.h; здесь нужен только указателем */
/* ---------- json.c: запись JSON (ROADMAP_SD 5.46) ---------- */

void json_str(FILE *f, const char *s);  /* строка в кавычках с экранированием */

#define JSON_DEPTH_MAX 31
struct json {
    FILE *f;
    int depth, over;                    /* over — уровней сверх JSON_DEPTH_MAX */
    unsigned comma;                     /* бит уровня: на нём уже есть значение, перед следующим — запятая */
};
void json_open(struct json *j, FILE *f);
void json_obj(struct json *j, const char *key);     /* { ; key — NULL на верхнем уровне и в массиве */
void json_end(struct json *j);                      /* } */
void json_arr(struct json *j, const char *key);     /* [ */
void json_arr_end(struct json *j);                  /* ] */
void json_int(struct json *j, const char *key, long long v);
void json_uint(struct json *j, const char *key, unsigned long long v);
void json_num(struct json *j, const char *key, double v, int prec);    /* prec знаков после запятой; nan, inf — null */
void json_bool(struct json *j, const char *key, int v);
void json_null(struct json *j, const char *key);
void json_str_kv(struct json *j, const char *key, const char *s);       /* s == NULL — null */
FILE *json_raw(struct json *j, const char *key);    /* запятая и ключ; значение печатает вызывающий в FILE */

/* ---------- util.c: лог, часы, каталоги, память ---------- */

void msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int file_commit(FILE *f, const char *tmp, const char *path);     /* fclose + rename; ошибка записи — unlink(tmp), -1 */
double now_sec(void);                   /* CLOCK_MONOTONIC, с */
int msg_due(double *last, double sec);  /* 1 — с прошлого сообщения прошло sec с (или его не было): можно писать */
int mkdir_p(const char *path);          /* каталог со всеми родителями; -1 и errno — ошибка */
void parent_rmdir(const char *path);    /* убрать каталог файла path, если он пуст */
/* Часы выставлены (ntpd, HTTP Date или руками). RTC может не быть: до этого time() идёт с 1970. */
#define CLOCK_SANE 1700000000           /* раньше — часы не выставлены */
int clock_set(void);
void ion_pool_drop(void);               /* сбросить пул ION, чтобы MemAvailable показал реальный запас */
long mem_available_kb(void);            /* MemAvailable, КБ; -1 — не прочитан */

/* ---------- record.c ---------- */

int vrec_preroll_sec(void);             /* на сколько с назад может начаться файл события; 0 — записи по событию нет */

/* ---------- pipe.c ---------- */

int vrec_file_open(const char *path);   /* 1 — файл сейчас пишет один из конвейеров: не удалять */

/* ---------- mux.c: запись сегмента, сырой H.264 или MPEG-TS (ROADMAP_SD 5.12) ---------- */

enum { CONT_H264, CONT_TS };

struct mux {
    FILE *f;
    int type;                           /* CONT_* */
    const void *hdr;                    /* SPS/PPS кодера (Annex-B) */
    unsigned hdr_len;
    uint8_t cc_pat, cc_pmt, cc_vid, cc_aud;    /* continuity_counter TS */
    int audio;                          /* в файле есть звук (AAC, PID 0x101) */
    unsigned long long aseq;            /* последний записанный пакет звука (audio_rec_drain) */
    int based;
    uint64_t pts0;                      /* PTS кодера первого кадра, мкс */
    unsigned long long bytes;           /* записано в файл */
};

const char *mux_ext(int type);          /* ".h264", ".ts" */
int mux_parse(const char *s);           /* "h264" | "ts" → CONT_*, иначе -1 */
int mux_open(struct mux *m, FILE *f, int type, const void *hdr, unsigned hdr_len, int audio);  /* -1 — ошибка записи */
int mux_audio(struct mux *m, const uint8_t *p, unsigned len, uint64_t pts_us);  /* кадр AAC с ADTS */
int mux_frame(struct mux *m, const void *a, unsigned la, const void *b, unsigned lb, uint64_t pts_us, int key);

/* ---------- store.c: раздел записей (ROADMAP_SD 5.8) ---------- */

enum { POLICY_OLDEST, POLICY_ALL, POLICY_STOP, POLICY_PHOTO };   /* photo — видео стоит, фото пишутся */

struct store_cfg {
    const char *base;                   /* точка монтирования (statvfs) */
    const char *video;                  /* каталог видео: <ГГГГММДД_ччммсс>[_суффикс].h264 */
    const char *photo;                  /* каталог фото: <ГГГГММДД>/<ччммсс>[_суффикс].jpg */
    const char *thumb;                  /* миниатюры: video/<ГГГГММДД>/<имя сегмента>.jpg, photo/<ГГГГММДД>/<имя фото> */
    int min_free_mb, min_free_pct;      /* порог свободного места: больший из двух */
    int max_rec_mb;                     /* предел объёма своих записей (видео + фото), 0 — нет */
    int keep_days;                      /* срок хранения, 0 — без срока */
    int policy;                         /* POLICY_* — что делать при достижении порога */
    long long reserve;                  /* запас сверх порога, байт (примерно один сегмент всех конвейеров) */
};

int store_start(const struct store_cfg *c);
void store_stop(void);
void store_kick(int enospc);            /* проверить сейчас; enospc — запись упёрлась в конец места */
int store_full(void);                   /* писать нельзя ничего: policy stop на пороге, photo — свободно < 64 МБ */
int store_video_full(void);             /* видео не писать: policy stop или photo, порог достигнут */
void store_video_closed(const char *path);
void store_photo_saved(const char *path);
void store_photo_renamed(const char *from, const char *to);    /* уже переименовано: перенести в учёте */
void store_json(FILE *f);               /* объект для /tmp/vrec.json */

/* ---------- npu.c: детекция объектов на нейроускорителе; железо — hal_npu ---------- */

#if FEAT_NPU
struct npu_cfg {
    int vipp, fps, rot180;              /* основной конвейер: VIPP, fps, поворот */
    int rate;                           /* прогонов NPU в секунду на сенсор */
    int main;                           /* искать людей на основном (иначе только на gun) */
    int thr_pct, gun_thr_pct;           /* порог score, %: основной, gun */
    const char *model;                  /* модель NBG: стоковая людей или darknet YOLO (npu/yolo.h) */
    int gun, gun_vipp, gun_fps, gun_rot180;  /* gun: искать людей и на нём (его конвейер запущен) */
    int width, height, gun_width, gun_height;   /* кадры конвейеров: пропорции для letterbox */
    char classes[160];                  /* npu_classes: имена COCO через запятую; у модели с одним классом не нужен */
};

int npu_start(const struct npu_cfg *c); /* после запуска конвейеров */
void npu_stop(void);                    /* до остановки конвейеров */
void npu_drop(int src);                 /* до остановки VI конвейера src на ходу (gun при нехватке памяти) */
void npu_json(FILE *f, int src);        /* объект для /tmp/vrec.json: src 0 — "npu", 1 — "npu_gun" */
void vrec_person_seen(int src);         /* event.c: люди в кадре src на этом прогоне (продлевает событие записи) */

#else
static inline int npu_start(const void *c) { (void)c; return 0; }
static inline void npu_stop(void) {}
static inline void npu_drop(int src) { (void)src; }
static inline void npu_json(FILE *f, int src) { (void)src; fputs("null", f); }
#endif

/* ---------- ptz.c: поворот и наклон головы; моторы — hal_ptz ---------- */

#if FEAT_PTZ
struct ptz_cfg {
    int pan_steps, tilt_steps;          /* полный ход между упорами, шагов */
    int pan_deg, tilt_deg;              /* полный ход в градусах (только для показа) */
    int period;                         /* период шага, единицы платформы */
    int pan_reverse;
    int home_pan, home_tilt;            /* исходное после хоминга, шагов; -1 — середина pan, 64 % хода tilt */
    const char *presets;                /* файл пресетов (cgi-bin/api): «boot N» — после хоминга ехать в слот N */
    const char *last;                   /* последнее положение на карте: после хоминга ехать в него */
};

int ptz_start(const struct ptz_cfg *c); /* поток PTZ: инициализация, хоминг (если нужен), команды из /tmp/vrec.ptz */
void ptz_stop(void);                    /* остановить моторы и поток */
int ptz_moving(void);                   /* идёт ход или хоминг */
int ptz_homing(void);                   /* идёт хоминг: режим высокого fps не включать */
int ptz_pos(int *pan, int *tilt);       /* голова стоит (хоминг прошёл, ход не идёт): 1 и положение; иначе 0 */
double ptz_still_since(void);           /* с какого now_sec голова стоит: -1 — едет, 0 — положение неизвестно */
int ptz_now(int *pan, int *tilt);       /* положение и на ходу: -2 хоминг, -1 неизвестно, 0 стоит,
                                         * биты 1 pan, 2 tilt — едет */
int ptz_wait(unsigned *seq, long us);   /* спать до us мкс или до начала хода оси (1) */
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

/* ---------- audio.c: звук с микрофона; железо — hal_audio ---------- */

#if FEAT_AUDIO
enum { AUDIO_OFF, AUDIO_AAC, AUDIO_G711A };

struct audio_cfg {
    int codec;                          /* AUDIO_* */
    int rate;                           /* Гц: 8000 | 16000 */
    int kbps;                           /* AAC, кбит/с */
    int mic_gain;                       /* дБ, 0..31 (MIC1 gain volume) */
    int record, live;                   /* звук в файлы (только AAC), в RTSP и WebRTC; меняются на ходу */
    int agc, agc_target, agc_max_gain, agc_speed, agc_noise_floor;   /* АРУ: вкл, dBFS, дБ, дБ/с, dBFS; на ходу */
    char dump[128];                     /* шаг 2: все пакеты в этот файл, "" — нет */
    int aec, aec_delay;                 /* подавление эха динамика (5.21): AEC MPP, петля I2S; задержка опоры, мс */
    int ans, ans_mode;                  /* шумоподавление MPP (WebRTC NS) до АРУ; режим 0..3 — сильнее */
};

int audio_codec_parse(const char *s);
void audio_mute(unsigned long long from_us, unsigned long long to_us);  /* окно глушения (мкс, CLOCK_MONOTONIC); to ~0 — до отмены */
int audio_aec_on(void);                 /* захват идёт с AEC: эхо динамика вычитается */
int audio_rec_on(void);                 /* звук в файлы сейчас включён (audio_record=1, AAC, захват идёт) */
int audio_rec_drain(struct mux *m, uint64_t upto_pts);   /* звук из кольцевого буфера в файл до upto_pts; -1 — ошибка */   /* "off" | "aac" | "g711a" → AUDIO_*, иначе -1 */
int audio_start(const struct audio_cfg *c);   /* после hal_video_init; codec off — ничего не делает */
void audio_stop(void);
void audio_json(FILE *f);               /* объект для /tmp/vrec.json */
unsigned long long vrec_video_pts(void);      /* record.c: PTS последнего кадра основного конвейера, мкс (0 — ещё нет) */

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

/* ---------- speaker.c: динамик — подсказки, сирена, звуки из файлов ---------- */

#if FEAT_SPEAKER
struct spk_cfg {
    int on;                             /* 0 — динамик не используется */
    int volume, max;                    /* 0..100, цифровая громкость (100 = 0 дБ, шаг 0.4 дБ) и предел */
    int talk_volume;                    /* 0..100, громкость разговора (домофон) — отдельно от подсказок */
    int talk_agc;                       /* АРУ голоса из браузера: подтянуть к TALK_AGC_TARGET, ограничитель пиков */
};

int spk_start(const struct spk_cfg *c); /* поток динамика: команды из /tmp/vrec.spk, состояние в /tmp/vrec.spk.json */
void spk_stop(void);
int spk_play(const char *what, int sec, int vol, int repeat);   /* siren | chime | tone:Гц:мс | имя файла; vol −1 — spk_volume */
int spk_talk_ok(void);                  /* динамик включён: принимать голос из браузера */
void spk_talk(int who, const uint8_t *alaw, int n);   /* webrtc.c: полезная нагрузка RTP PCMA сессии who */

#else
struct spk_cfg { int unused; };
static inline int spk_start(const struct spk_cfg *c) { (void)c; return 0; }
static inline void spk_stop(void) {}
static inline int spk_play(const char *w, int s, int v, int r) { (void)w; (void)s; (void)v; (void)r; return -1; }
static inline int spk_talk_ok(void) { return 0; }
static inline void spk_talk(int who, const uint8_t *a, int n) { (void)who; (void)a; (void)n; }
#endif

/* ---------- osd.c: дата, время, текст и состояние видео на картинке ---------- */

#if FEAT_OSD
enum { OSD_TL, OSD_TR, OSD_BL, OSD_BR };   /* бит 0 — справа, бит 1 — снизу */
enum { OSD_I_TIME = 1, OSD_I_TEXT = 2, OSD_I_RES = 4, OSD_I_FPS = 8, OSD_I_KBPS = 16, OSD_I_REC = 32, OSD_I_FILE = 64,
       OSD_I_BOXES = 128 };

struct osd_cfg {
    int on;
    int pos;                            /* OSD_* */
    int items;                          /* OSD_I_* */
    char text[128];                     /* свой текст, UTF-8 (символы шрифта: ASCII, кириллица, №, °) */
    char time_fmt[128];                 /* strftime, UTF-8 */
};

struct osd_info {                       /* vrec_osd_info: состояние конвейера для строки 2 */
    int w, h, fps, kbps;
    int rec;                            /* 0 — запись выключена, 1 — ждёт (событие, место), 2 — пишется файл */
    char file[48];                      /* имя файла без каталога, "" — нет */
};

int osd_pos_parse(const char *s);       /* "tl" | "tr" | "bl" | "br" → OSD_*, иначе -1 */
int osd_items_parse(const char *s);     /* "time,text,res,fps,kbps,rec,file,boxes" → OSD_I_*, иначе -1 */
int osd_text_check(const char *s);      /* 0 — UTF-8 из символов шрифта без кавычки, обратной косой, фигурных скобок */
int osd_start(const struct osd_cfg c[2]);  /* [0] основной, [1] gun; после hal_video_init, до первого osd_attach */
void osd_stop(void);                    /* до остановки конвейеров */
int osd_attach(int ch, int src, int w, int h, int zoomed);  /* канал VENC ch конвейера src создан и кодер поднят;
                                                               zoomed — у канала GDC-зум (маски — через кроп) */
int osd_mask_check(const char *s, int src);  /* "x0,y0,x1,y1[@pan,tilt];p:x,y,...[@pan,tilt];..." (%, до 4; @ — только
                                                  src 0, main) → число или -1 */
void osd_masks_set(int src, const char *s);         /* до osd_start: mask (src 0), gun_mask (src 1) */
void osd_mask_crop(int src, float x0, float y0, float x1, float y1);   /* кроп зума в долях кадра без зума */
void osd_mask_ptz(float kx, float ky, float vmax);  /* до osd_start: сдвиг сцены на шаг pan / tilt (доли кадра) для масок
                                        * main с @; vmax — наибольшая скорость оси, шагов/с (запас в начале хода) */
void osd_detach(int ch);                /* до hal_venc_destroy */
void osd_forget(int ch);                /* канал завис: забыть без вызовов RGN (photo.c) */
int osd_attach_vi(int src, int vipp, int w, int h);  /* рамки людей (boxes) на VI конвейера src, после hal_vi_start */
void osd_detach_vi(int src);            /* до остановки VI конвейера src */
void osd_boxes(int src, const float (*r)[4], int n); /* npu.c: рамки x0, y0, x1, y1 (доли кадра) конвейера src после прогона */
void osd_json(FILE *f);                 /* объект для /tmp/vrec.json: настройки сейчас (меняются на ходу) */
void vrec_osd_info(int src, struct osd_info *i);   /* record.c */
#else
/* Платы без наложения: conf.c разбирает те же ключи и не расходится между платами, но на картинку ничего
 * не ложится. Разборщики строк живут в самой osd.c, поэтому здесь они тоже заглушены: настройка принимается
 * как негодная (-1), и conf.c скажет об этом в лог ровно так же, как о любом неверном значении. */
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


/* ---------- zones.c: контроль зон — движение и объекты в многоугольниках ---------- */

#ifndef ZONES_CONF
#define ZONES_CONF "/media/custom/app/zones.conf"
#endif

#if FEAT_MOTION
/* Сетка карты движения: та же 16 x 9, что была у MotionSearch кодера Allwinner — ячейки целыми
 * макроблоками при всех размерах кадра. Чем карта посчитана, зоны не знают: её даёт hal_motion. */
#define MS_COLS 16
#define MS_ROWS 9
int zones_check(const char *path);      /* vrec -Z: проверить файл зон, JSON в stdout; 0 — годен */
int zones_start(const char *conf, const char *presets, int rec_mode, float kx, float ky);   /* до конвейеров;
                                           kx, ky — сдвиг сцены в кадре на шаг pan/tilt (доли кадра) */
void zones_stop(void);
void zones_tick(void);                  /* главный поток, раз в 200 мс */
void zones_motion(int src, const unsigned char *cells, int cols, int rows);  /* карта движения кадра (hal_motion) */
void zones_boxes(int src, const float (*r)[4], int n);    /* npu.c: рамки (доли кадра сенсора) после прогона */
void zones_mute(int src, double sec);   /* кадр меняется сам (PTZ, зум, лампы): не судить sec с; src −1 — оба */
void zones_geom(int src, const float view[4], const float sensor[4]);   /* кроп кодера и кадр сенсора в долях кадра без зума */
void zones_photo_done(int src, const char *path);   /* фото события снято (photo.c) */
void zones_photo_renamed(const char *from, const char *to);    /* фото события переименовано: часы выставлены */
int zones_active(int src);              /* идёт событие хоть одной зоны конвейера src */
void vrec_zone_seen(int src);           /* event.c: событие зоны идёт — продлить запись по событию (rec_mode=2) */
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

/* ---------- light.c: подсветка — ИК, IR-cut, белый свет, день/ночь; железо — hal_light ---------- */

#if FEAT_LIGHT
enum { L_OFF, L_IR_MONO, L_WHITE, L_WHITE_NIGHT, L_WHITE_AUTO, L_N };
extern const char *const LIGHT_MODES[];
int light_mode_idx(const char *m);      /* -1 — такого режима нет */
extern int ir_hw_mode;                  /* режим ИК на железе и в ISP: IR_OFF, IR_MONO */
extern volatile sig_atomic_t g_light_cmd;
void light_start(void);
void light_tick(void);                  /* главный поток, раз в 200 мс */
void light_command(void);
void light_motion(int n, int moving);   /* поток кодера: итог карты движения кадра */
void light_stop(void);
void light_json(FILE *f);
#else
enum { L_OFF, L_N };
enum { g_light_cmd = 0 };               /* команды подсветки нет: SIGUSR2 ничего не делает */
enum { ir_hw_mode = 0 };                /* IR_OFF: профиль ISP всегда дневной */
static inline int light_mode_idx(const char *m) { (void)m; return -1; }
static inline void light_start(void) {}
static inline void light_tick(void) {}
static inline void light_command(void) {}
static inline void light_motion(int n, int moving) { (void)n; (void)moving; }
static inline void light_stop(void) {}
static inline void light_json(FILE *f) { fputs("null", f); }
#endif

/* ---------- zoom.c: зум основного конвейера ---------- */

#if FEAT_ZOOM
extern volatile sig_atomic_t g_zoom_cmd;    /* SIGUSR1: в /tmp/vrec.zoom новая ступень */
void zoom_start(struct pipe *p);        /* после сборки основного конвейера: ступень из настроек */
void zoom_stop(void);
void zoom_command(void);                /* поток кодера: прочитать ступень из /tmp/vrec.zoom */
int zoom_tick(void);                    /* поток кодера, раз в кадр: шаг анимации; 1 — нужен IDR */
void zoom_json(FILE *f);                /* объект "zoom" для /tmp/vrec.json */
int vrec_zoom_grade(void);              /* ступень зума, на которой стоим; 0 — зума нет или идёт анимация */
#else
enum { g_zoom_cmd = 0 };
static inline void zoom_start(struct pipe *p) { (void)p; }
static inline void zoom_stop(void) {}
static inline void zoom_command(void) {}
static inline int zoom_tick(void) { return 0; }
static inline void zoom_json(FILE *f) { fputs("null", f); }
static inline int vrec_zoom_grade(void) { return 0; }
#endif

/* ---------- photo.c: фото, миниатюры, снимки по HTTP ---------- */

#if FEAT_PHOTO
extern volatile sig_atomic_t g_photo_cmd;   /* SIGHUP: в /tmp/vrec.photo команда */
int photo_start(void);                      /* поток фото, после конвейеров; -1 — не запустился */
void photo_stop(void);
int photo_stuck(void);                      /* кодер JPEG держит кадр VI: нужен перезапуск */
int photo_exit_claim(void);                 /* 1 — выходить можно, 0 — выходит сторож зависшего фото */
void photo_lock(void);
int photo_trylock(void);                    /* 1 — замок взят */
void photo_unlock(void);
void video_thumb_request(const struct pipe *p, const char *video);
void video_thumb_renamed(const struct pipe *p, const char *from, const char *to);
void photo_json(FILE *f);
void snap_json(FILE *f);
void vrec_person_event(int src);        /* люди появились в кадре конвейера src (из потока NPU) */
void vrec_zone_photo(int src);          /* начало события зоны — снять фото сенсора src */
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

/* ---------- event.c: окно события записи ---------- */

int event_active(int src);
double event_left(int src);
void event_json(FILE *f);

#endif
