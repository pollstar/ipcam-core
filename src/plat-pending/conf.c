/*
 * conf.c — настройки vrec (ROADMAP_SD 5.5): значения по умолчанию, vrec.conf, ключи командной строки, проверки,
 * объект "config" для /tmp/vrec.json.
 */
#define LOG_TAG "vrec"
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/core.h"
#include "webrtc.h"
#include "yolo.h"

struct vrec_cfg cfg = {
    .sensor_fps = 25, .gun_ae_min_fps = -1, .zoom = 1, .width = 1280, .height = 720, .fps = 25, .kbps = 0, .gop_sec = 2, .seg_sec = 300,
    .rec = 1, .rtsp_port = 554, .webrtc_port = 8555, .rtsp_path = "stream", .status = VREC_STATUS,
    .zoom_ratio = 283, .zoom_limit = 430, .zoom_y = -20,   /* mulzoomInfo из заводского default_cfg.txt */
    .lbc = 1, .gun = 1, .gun_width = 1280, .gun_height = 720, .gun_fps = 25, .gun_kbps = 0, .gun_rec = 1,
    .gun_rtsp_path = "gun",
    .min_free_mb = 1024, .full_policy = "oldest", .container = "ts", .photo_quality = 85, .photo_gun = 1, .photo_zoom = 1,
    .white_bright = 100, .white_sec = 30, .light_night = 900, .light_day = 1600, .light_hold = 10,
    .motion_min = 2, .npu_rate = 3, .npu_thr = 50, .npu_photo = 1, .npu_gun = 1, .gun_npu_thr = 50, .gun_npu_photo = 1, .event_pre = 5, .event_post = 15,
    .ptz = 1, .ptz_pan_steps = 1040, .ptz_tilt_steps = 157, .ptz_pan_deg = 276, .ptz_tilt_deg = 110,
    .npu_model = "/usr/bin/ai/v5lite_320_192_person_yuv.nb", .npu_classes = "person",
    .ptz_period = 0x9F, .ptz_pan_shift = 547, .ptz_tilt_shift = 1302,   /* замер 2026-11-19: pan +40 → 35/160 кадра */                 /* PTZ.md: середина pan на 520 шагах от упора, tilt 157 — проверено 2026-11-17 */
    .audio = "off", .audio_rate = 16000, .audio_kbps = 32, .audio_live = 1,
    .agc_target = -12, .agc_max_gain = 24, .agc_speed = 6, .agc_noise_floor = -28,   /* 5.21: громче для разговора, с ANS */
    .aec = 1, .ans = 1, .ans_mode = 1,
    .mic_gain = 20,                     /* ROADMAP_SD 5.20, шаг 0: при 31 дБ речь у камеры обрезается */
    .spk = 1, .spk_volume = 70, .spk_max = 100, .spk_talk_volume = 100, .spk_talk_agc = 1,
    .osd = 1, .osd_items = "time", .osd_time_fmt = "%Y-%m-%d %H:%M:%S", .osd_pos = "tl",
    .gun_osd = 1, .gun_osd_items = "time", .gun_osd_time_fmt = "%Y-%m-%d %H:%M:%S", .gun_osd_pos = "tl",
};

/* Размеры кадра: только эти пары width x height (и gun_width x gun_height). 16:9, как сенсор, не больше 1280x720.
 * 1920x1080 убран (2026-11-18): два 1080p вместе с NPU, звуком и WebRTC в 64 МБ не помещаются — после старта gun
 * оставалось 1.7 МБ при пороге 6 МБ, и gun выключался. Старый vrec.conf с 1920x1080 понижается до 1280x720 (check_cfg).
 * При масштабировании в VIPP обе стороны кратны 16: с 960x540 кадров нет, и VI не поднимается до перезагрузки.
 * kbps — битрейт при bitrate=0 (авто) и 15 fps, примерно по площади кадра. Сенсор всегда читает 1920x1080, меньшие
 * размеры — масштаб в VIPP, поэтому предел fps у всех размеров один — частота сенсора sensor_fps: у стокового драйвера
 * GC2083 15 (63.6 МГц / (3140 x 1350)), с режимом sensor.c 25 (120 МГц / (3556 x 1350), ROADMAP_SD 5.23).
 * Частота ниже сенсорной — пропуск кадров в VENC по PTS (venc_start). */
#define FPS_MAX 25
static const struct { int w, h, kbps; } frame_sizes[] = {
    { 1280, 720, 1024 }, { 1024, 576, 768 }, { 768, 432, 512 },
    { 512, 288, 256 },
};
#define NSIZES (sizeof(frame_sizes) / sizeof(frame_sizes[0]))
static const int fps_steps[] = { 5, 10, 15, 20, 25 };  /* допустимые fps, не выше sensor_fps */
#define NFPS (sizeof(fps_steps) / sizeof(fps_steps[0]))

static int size_idx(int w, int h)
{
    for (unsigned i = 0; i < NSIZES; i++)
        if (frame_sizes[i].w == w && frame_sizes[i].h == h)
            return i;
    return -1;
}

static void print_sizes(FILE *f)
{
    for (unsigned i = 0; i < NSIZES; i++)
        fprintf(f, "%s%dx%d", i ? " " : "", frame_sizes[i].w, frame_sizes[i].h);
}

static void print_fps(FILE *f, int i)
{
    for (unsigned j = 0, n = 0; j < NFPS; j++)
        if (fps_steps[j] <= cfg.sensor_fps)
            fprintf(f, "%s%d", n++ ? "," : "", fps_steps[j]);
}

/* Авто-битрейт: по размеру, при меньшей частоте меньше, но не пропорционально (кадры реже — разница между ними
 * больше): 15 fps — 100 %, 10 — 75 %, 5 — 50 %, 20 — 125 %, 25 — 150 %. */
int auto_kbps(int w, int h, int fps)
{
    int i = size_idx(w, h), k = i < 0 ? 2048 : frame_sizes[i].kbps;

    return k * (fps + 5) / 20;
}

static int check_size(const char *what, int w, int h, const char *fwhat, int fps)
{
    int i = size_idx(w, h);
    unsigned j;

    if (i < 0) {
        fprintf(stderr, "vrec: %s %dx%d is not allowed, use one of: ", what, w, h);
        print_sizes(stderr);
        fputc('\n', stderr);
        return -1;
    }
    for (j = 0; j < NFPS && !(fps_steps[j] == fps && fps <= cfg.sensor_fps); j++)
        ;
    if (j == NFPS) {
        fprintf(stderr, "vrec: %s %d is not allowed for %dx%d, use one of: ", fwhat, fps, w, h);
        print_fps(stderr, i);
        fputc('\n', stderr);
        return -1;
    }
    return 0;
}

/* Настройки: имя в vrec.conf и JSON, ключ командной строки, допустимые значения. */
enum { T_INT, T_STR };
struct opt {
    const char *key;
    char flag, type;
    void *p;
    int min, max;                       /* T_INT — диапазон, T_STR — размер буфера */
};
static const struct opt opts[] = {
    { "vipp",      'v', T_INT, &cfg.vipp,      0, 1 },        /* два GC2083; vipp 2, 3 на этой камере нет */
    { "width",     'W', T_INT, &cfg.width,     512, 1920 },      /* только пары из frame_sizes; 1920x1080 → 1280x720 */
    { "height",    'H', T_INT, &cfg.height,    288, 1080 },
    { "sensor_fps", 0,  T_INT, &cfg.sensor_fps, 15, 25 },     /* 15 — стоковый режим GC2083, 25 — sensor.c (5.23) */
    { "ae_min_fps", 0,  T_INT, &cfg.ae_min_fps, 0, 25 },      /* AE не растягивает кадр ниже этой частоты; 0 — как в профиле ISP */
    { "gun_ae_min_fps", 0, T_INT, &cfg.gun_ae_min_fps, -1, 25 },  /* то же для gun; -1 — как ae_min_fps */
    { "fps",       'f', T_INT, &cfg.fps,       1, FPS_MAX },     /* только fps_steps, не выше sensor_fps */
    { "bitrate",   'b', T_INT, &cfg.kbps,      0, 16384 },      /* кбит/с, 0 — по размеру кадра (frame_sizes) */
    { "gop",       'g', T_INT, &cfg.gop_sec,   1, 60 },         /* секунд между I-кадрами */
    { "segment",   's', T_INT, &cfg.seg_sec,   0, 86400 },      /* секунд в файле, 0 — без предела по времени */
    { "segment_mb",'m', T_INT, &cfg.seg_mb,    0, SEG_MAX_MB }, /* МиБ в файле, 0 — только предел FAT32 */
    { "min_free_mb",'x', T_INT, &cfg.min_free_mb, 0, 1000000 },  /* порог свободного места, МиБ */
    { "min_free_pct",'y', T_INT, &cfg.min_free_pct, 0, 90 },     /* или % раздела — берётся больший */
    { "max_rec_mb",'q', T_INT, &cfg.max_rec_mb, 0, 10000000 },   /* предел своих записей (видео + фото), 0 — нет */
    { "keep_days", 'k', T_INT, &cfg.keep_days, 0, 3650 },       /* удалять записи старше, 0 — без срока */
    { "full_policy",'E', T_STR, cfg.full_policy, 0, sizeof(cfg.full_policy) },  /* oldest | all | stop | photo */
    { "photo_interval",'I', T_INT, &cfg.photo_interval, 0, 86400 },  /* фото раз в N с, 0 — только по команде */
    { "photo_quality",'J', T_INT, &cfg.photo_quality, 10, 99 },
    { "photo_gun", 'O', T_INT, &cfg.photo_gun, 0, 1 },          /* по таймеру снимать и gun */
    { "photo_zoom",'U', T_INT, &cfg.photo_zoom, 0, 1 },         /* фото основного сенсора с зумом, как видео */
    { "duration",  't', T_INT, &cfg.total_sec, 0, INT_MAX },    /* 0 — без ограничения */
    { "rotate",    'r', T_INT, &cfg.rot180,    0, 1 },
    { "ir",        'n', T_INT, &cfg.ir,        0, 2 },          /* устарело: при пустом light 1 и 2 → ir_mono */
    { "light",     0,   T_STR, cfg.light,      0, sizeof(cfg.light) },  /* подсветка (5.30, 5.31): см. LIGHT_MODES */
    { "light_night",0,  T_INT, &cfg.light_night, 0, 4095 },     /* датчик (GPADC) не выше — ночь */
    { "light_day", 0,   T_INT, &cfg.light_day, 0, 4095 },       /* не ниже — день (между — гистерезис) */
    { "light_hold",0,   T_INT, &cfg.light_hold, 1, 600 },       /* с, сколько условие должно держаться */
    { "white_bright",0, T_INT, &cfg.white_bright, 1, 100 },     /* яркость белого в режиме white, %; иначе 100 */
    { "white_sec", 0,   T_INT, &cfg.white_sec, 1, 3600 },       /* с горения по движению (white_auto) и по кнопке */
    { "motion_min",0,   T_INT, &cfg.motion_min, 1, MS_COLS * MS_ROWS },   /* white_auto: ячеек MotionSearch с движением */
    { "isp_cfg",   'i', T_STR, cfg.ispcfg,     0, sizeof(cfg.ispcfg) },
    { "record",    'w', T_INT, &cfg.rec,       0, 1 },
    { "outdir",    'o', T_STR, cfg.outdir,     0, sizeof(cfg.outdir) },
    { "rtsp_port", 'p', T_INT, &cfg.rtsp_port, 0, 65535 },
    { "rtsp_path", 'P', T_STR, cfg.rtsp_path,  0, sizeof(cfg.rtsp_path) },
    { "rtsp_auth", 'a', T_STR, cfg.rtsp_auth,  0, sizeof(cfg.rtsp_auth) },
    { "log_level", 'l', T_INT, &mpp_log_level, 0, 3 },
    { "log_burst", 'u', T_INT, &mpp_log_burst, 0, 1000000 },   /* сообщений MPP с одного места, дальше счётчик; 0 — все */
    { "zoom",      'z', T_INT, &cfg.zoom,      0, 10 },         /* ступень 1..10; 0 — зум выключен (только vrec.conf: экономит память, LBC) */
    { "zoom_ratio",'Z', T_INT, &cfg.zoom_ratio, 110, 1000 },    /* во сколько раз B уже A, x100 */
    { "zoom_limit",'L', T_INT, &cfg.zoom_limit, 100, 800 },     /* предел цифрового зума на B, x100 */
    { "zoom_x",    'X', T_INT, &cfg.zoom_x,    -200, 200 },     /* сдвиг центра A к оси B, пиксели */
    { "zoom_y",    'Y', T_INT, &cfg.zoom_y,    -200, 200 },
    { "ae_trace",  'e', T_INT, &cfg.ae_trace,  0, 1 },          /* отладка: AE по кадрам после переключения A/B */
    { "lbc",       'j', T_INT, &cfg.lbc,       0, 1 },          /* кадры VI → VENC в сжатом LBC 2.0x, а не NV21 */
    { "gun",       'G', T_INT, &cfg.gun,       0, 1 },          /* второй конвейер: vipp 1 (gun) */
    { "gun_width", 'K', T_INT, &cfg.gun_width, 512, 1920 },      /* только пары из frame_sizes; 1920x1080 → 1280x720 */
    { "gun_height",'M', T_INT, &cfg.gun_height, 288, 1080 },
    { "gun_fps",   'F', T_INT, &cfg.gun_fps,   1, FPS_MAX },
    { "gun_bitrate",'B', T_INT, &cfg.gun_kbps, 0, 16384 },
    { "gun_rotate",'R', T_INT, &cfg.gun_rot180, 0, 1 },
    { "gun_record",'D', T_INT, &cfg.gun_rec,   0, 1 },
    { "gun_rtsp_path",'Q', T_STR, cfg.gun_rtsp_path, 0, sizeof(cfg.gun_rtsp_path) },
    { "npu",       'N', T_INT, &cfg.npu,       0, 1 },          /* детекция людей на NPU: основной сенсор */
    { "npu_rate",  'A', T_INT, &cfg.npu_rate,  1, 15 }, /* прогонов NPU в секунду */
    { "npu_thr",   'C', T_INT, &cfg.npu_thr,   10, 95 },        /* порог score, % */
    { "npu_model", 'V', T_STR, cfg.npu_model,  0, sizeof(cfg.npu_model) },
    { "npu_photo", 'd', T_INT, &cfg.npu_photo, 0, 1 },          /* фото при появлении людей */
    { "npu_classes", 0, T_STR, cfg.npu_classes, 0, sizeof(cfg.npu_classes) },   /* person,car,dog,... */
    { "npu_gun",   0,   T_INT, &cfg.npu_gun,   0, 1 },          /* искать людей на gun (при gun=1), независимо от npu */
    { "gun_npu_thr", 0, T_INT, &cfg.gun_npu_thr, 10, 95 },      /* порог score на gun, % */
    { "gun_npu_photo", 0, T_INT, &cfg.gun_npu_photo, 0, 1 },    /* фото при появлении людей на gun */
    /* буквы кончились — цифры */
    { "rec_mode",  '1', T_INT, &cfg.rec_mode,  0, 2 },          /* 0 — непрерывно, 1 — по событию NPU, 2 — зон */
    { "event_pre", '2', T_INT, &cfg.event_pre, 0, 10 },         /* с до события (предбуфер в RAM) */
    { "event_post",'3', T_INT, &cfg.event_post, 3, 600 },       /* с после последней детекции */
    { "ptz",       '4', T_INT, &cfg.ptz,       0, 1 },          /* моторы поворота и наклона (ptz.c) */
    { "ptz_pan_steps",'5', T_INT, &cfg.ptz_pan_steps, 100, 8000 },   /* полный ход pan между упорами, шагов */
    { "ptz_tilt_steps",'6', T_INT, &cfg.ptz_tilt_steps, 50, 8000 },  /* полный ход tilt, шагов */
    { "ptz_pan_deg",'7', T_INT, &cfg.ptz_pan_deg, 10, 360 },    /* полный ход pan, градусов (для показа) */
    { "ptz_tilt_deg",'8', T_INT, &cfg.ptz_tilt_deg, 10, 360 },  /* полный ход tilt, градусов */
    { "ptz_period",'9', T_INT, &cfg.ptz_period, 1, 255 },       /* парсер берёт 1..255 (старые vrec.conf), в работе — 155..159 (check_cfg): 0x9B..0x9F (~82..73 шага/с). Выше 0x9F
        скорость немонотонна (0xA0 снова быстрый, PTZ.md); быстрее 155 оценка скорости для масок (vrec.c, 14000/период)
        ниже реальной (~2300/((период&0x1F)+1) по замерам) — маска отстаёт при повороте; от 136 мотор теряет шаги */
    { "container", '0', T_STR, cfg.container,  0, sizeof(cfg.container) },  /* ts | h264 (mux.c) */
    /* и цифры кончились */
    { "webrtc_port",'@', T_INT, &cfg.webrtc_port, 0, 65535 },  /* UDP WebRTC (webrtc.c), 0 — выкл. */
    { "ptz_pan_reverse",'#', T_INT, &cfg.ptz_pan_reverse, 0, 1 },   /* left/right в API наоборот (только cgi-bin/api) */
    { "ptz_pan_shift", 0, T_INT, &cfg.ptz_pan_shift, -5000, 5000 },  /* зоны за сценой: доля кадра на шаг pan × 1e5 */
    { "ptz_tilt_shift", 0, T_INT, &cfg.ptz_tilt_shift, -5000, 5000 },  /* то же на шаг tilt; 0 — зоны не едут */
    { "audio",     '$', T_STR, cfg.audio,      0, sizeof(cfg.audio) },   /* off | aac | g711a (audio.c, 5.20) */
    { "audio_rate",'%', T_INT, &cfg.audio_rate, 8000, 16000 }, /* Гц: 8000 или 16000 */
    { "audio_bitrate",'^', T_INT, &cfg.audio_kbps, 16, 128 },  /* AAC, кбит/с */
    { "mic_gain",  '&', T_INT, &cfg.mic_gain,   0, 31 },          /* аналоговое усиление микрофона, дБ */
    { "audio_dump",'*', T_STR, cfg.audio_dump, 0, sizeof(cfg.audio_dump) },  /* проверка: пакеты звука в файл */
    { "audio_record",'(', T_INT, &cfg.audio_record, 0, 1 },   /* звук в файлы .ts (только audio=aac) */
    { "audio_live",')', T_INT, &cfg.audio_live, 0, 1 },       /* звук в RTSP и WebRTC */
    { "agc",       '[', T_INT, &cfg.agc,       0, 1 },          /* АРУ звука (audio.c) */
    { "agc_target",']', T_INT, &cfg.agc_target, -40, -3 },      /* целевой уровень, dBFS (RMS) */
    { "agc_max_gain",'{', T_INT, &cfg.agc_max_gain, 0, 30 },    /* предел усиления АРУ, дБ */
    { "agc_speed", '}', T_INT, &cfg.agc_speed, 1, 30 },         /* подъём усиления, дБ/с */
    { "agc_noise_floor",'~', T_INT, &cfg.agc_noise_floor, -80, -20 },   /* ниже — не усиливать дальше, dBFS */
    { "aec",       0,   T_INT, &cfg.aec,       0, 1 },          /* подавление эха динамика (AEC MPP, 5.21) */
    { "aec_delay", 0,   T_INT, &cfg.aec_delay, 0, 500 },        /* задержка опоры AEC, мс */
    { "ans",       0,   T_INT, &cfg.ans,       0, 1 },          /* шумоподавление MPP (до АРУ) */
    { "ans_mode",  0,   T_INT, &cfg.ans_mode,  0, 3 },          /* 0..3: сильнее — больше искажений голоса */
    { "osd",       '!', T_INT, &cfg.osd,       0, 1 },          /* OSD на картинке (osd.c, 5.28) */
    { "osd_items", '=', T_STR, cfg.osd_items,  0, sizeof(cfg.osd_items) },  /* time,text,res,fps,kbps,rec,file,boxes */
    { "osd_text",  '<', T_STR, cfg.osd_text,   0, sizeof(cfg.osd_text) },   /* свой текст: латиница, кириллица, цифры, знаки */
    { "osd_time_fmt",'+', T_STR, cfg.osd_time_fmt, 0, sizeof(cfg.osd_time_fmt) },   /* strftime */
    { "osd_pos",   '>', T_STR, cfg.osd_pos,    0, sizeof(cfg.osd_pos) },    /* tl | tr | bl | br */
    { "mask",      '|', T_STR, cfg.mask,       0, sizeof(cfg.mask) },       /* маски основного: x0,y0,x1,y1 | p:x,y,...; % */
    { "gun_mask",  '.', T_STR, cfg.gun_mask,   0, sizeof(cfg.gun_mask) },   /* маски gun */
    { "gun_osd",   0,   T_INT, &cfg.gun_osd,   0, 1 },          /* OSD gun: те же ключи с gun_, свои значения */
    { "gun_osd_items", 0, T_STR, cfg.gun_osd_items, 0, sizeof(cfg.gun_osd_items) },
    { "gun_osd_text", 0, T_STR, cfg.gun_osd_text, 0, sizeof(cfg.gun_osd_text) },
    { "gun_osd_time_fmt", 0, T_STR, cfg.gun_osd_time_fmt, 0, sizeof(cfg.gun_osd_time_fmt) },
    { "gun_osd_pos", 0, T_STR, cfg.gun_osd_pos, 0, sizeof(cfg.gun_osd_pos) },
    { "spk",       0,   T_INT, &cfg.spk,       0, 1 },          /* динамик (speaker.c, 5.21) */
    { "spk_volume",0,   T_INT, &cfg.spk_volume, 0, 100 },       /* громкость: 100 = 0 дБ, шаг 0.4 дБ */
    { "spk_max",   0,   T_INT, &cfg.spk_max,   0, 100 },        /* предел громкости */
    { "spk_talk_volume",0, T_INT, &cfg.spk_talk_volume, 0, 100 },  /* громкость разговора (домофон) */
    { "spk_talk_agc",0,  T_INT, &cfg.spk_talk_agc, 0, 1 },     /* АРУ голоса из браузера */
};
#define NOPTS (sizeof(opts) / sizeof(opts[0]))

/* ---------- vrec.conf и ключи ---------- */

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

/* key=value, # — комментарий. must = 0: файла может не быть. Возвращает 0, 1 — файла нет, -1 — ошибка. */
int load_conf(const char *path, int must)
{
    char line[512], where[300];
    unsigned i, n = 0;
    FILE *f;
    int rc = 0;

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

/* Проверки, в которых участвует больше одной настройки. */
static int check_cfg(void)
{
    if (!cfg.light[0])                  /* старый vrec.conf: ir=0|1|2 */
        snprintf(cfg.light, sizeof(cfg.light), "%s", LIGHT_MODES[cfg.ir ? L_IR_MONO : L_OFF]);
    if (!strcmp(cfg.light, "ir_color"))  /* режим убран, старый vrec.conf не должен оставить камеру без видео */
        snprintf(cfg.light, sizeof(cfg.light), "%s", LIGHT_MODES[L_IR_MONO]);
    /* ptz_period: до 2026-11-24 принимались 1..255 — старый vrec.conf не должен оставить камеру без видео, поэтому
     * значение вне 155..159 (почему так — у ptz_period в opts) приводится к ближайшей границе. */
    if (cfg.ptz_period < 155 || cfg.ptz_period > 159) {
        int p = cfg.ptz_period < 155 ? 155 : 159;

        if (cfg.ptz)                    /* PTZ выключен — молча: старое значение не должно пугать при каждом старте */
            fprintf(stderr, "vrec: ptz_period=%d is out of 155..159, using %d\n", cfg.ptz_period, p);
        cfg.ptz_period = p;
    }
    if (light_mode_idx(cfg.light) < 0) {
        fprintf(stderr, "vrec: light must be off, ir_mono, white, white_night or white_auto\n");
        return -1;
    }
    if (cfg.light_night >= cfg.light_day) {
        fprintf(stderr, "vrec: light_night must be below light_day\n");
        return -1;
    }
    /* 1920x1080 был до 2026-11-18: в старом vrec.conf — понизить, а не оставить камеру без видео. */
    if (cfg.width == 1920 && cfg.height == 1080) {
        fprintf(stderr, "vrec: width x height 1920x1080 no longer fits in memory, using 1280x720\n");
        cfg.width = 1280;
        cfg.height = 720;
    }
    if (cfg.gun_width == 1920 && cfg.gun_height == 1080) {
        fprintf(stderr, "vrec: gun_width x gun_height 1920x1080 no longer fits in memory, using 1280x720\n");
        cfg.gun_width = 1280;
        cfg.gun_height = 720;
    }
    if (cfg.sensor_fps != 15 && cfg.sensor_fps != 25) {
        fprintf(stderr, "vrec: sensor_fps must be 15 or 25\n");
        return -1;
    }
    /* sensor_fps снизили, а fps остались прежние — понизить, а не оставить камеру без видео. */
    if (cfg.fps > cfg.sensor_fps) {
        fprintf(stderr, "vrec: fps %d above sensor_fps %d, using %d\n", cfg.fps, cfg.sensor_fps, cfg.sensor_fps);
        cfg.fps = cfg.sensor_fps;
    }
    if (cfg.gun_fps > cfg.sensor_fps) {
        fprintf(stderr, "vrec: gun_fps %d above sensor_fps %d, using %d\n", cfg.gun_fps, cfg.sensor_fps, cfg.sensor_fps);
        cfg.gun_fps = cfg.sensor_fps;
    }
    if (check_size("width x height", cfg.width, cfg.height, "fps", cfg.fps) ||
        check_size("gun_width x gun_height", cfg.gun_width, cfg.gun_height, "gun_fps", cfg.gun_fps))
        return -1;
    if ((cfg.kbps && cfg.kbps < 64) || (cfg.gun_kbps && cfg.gun_kbps < 64)) {
        fprintf(stderr, "vrec: bitrate and gun_bitrate: 0 (by frame size) or 64..16384 kbit/s\n");
        return -1;
    }
    if (!cfg.rec && !cfg.rtsp_port && !cfg.webrtc_port) {
        fprintf(stderr, "vrec: record=0 and rtsp_port=0, webrtc_port=0: nothing to do\n");
        return -1;
    }
    {                                       /* npu_classes: имена COCO (yolo.c) или classN, через запятую */
        char buf[sizeof(cfg.npu_classes)], *t, *save = NULL;

        snprintf(buf, sizeof(buf), "%s", cfg.npu_classes);
        for (t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            while (*t == ' ')
                t++;
            if (yolo_coco_index(t) < 0 && (strncmp(t, "class", 5) || t[5] < '0' || t[5] > '9')) {
                fprintf(stderr, "vrec: npu_classes: unknown class '%s' (COCO names: person, car, truck, bus, "
                        "motorbike, bicycle, cat, dog, bird, ...)\n", t);
                return -1;
            }
        }
    }
    if (cfg.rec_mode == 1 && !cfg.npu && !(cfg.npu_gun && cfg.gun)) {   /* rec_mode=2 — по зонам: без NPU работает движение */
        fprintf(stderr, "vrec: rec_mode=1 (record on person events) needs npu=1 or npu_gun=1\n");
        return -1;
    }
    if (cfg.rtsp_port && !cfg.rtsp_path[0]) {
        fprintf(stderr, "vrec: empty rtsp_path\n");
        return -1;
    }
    if (cfg.zoom && cfg.vipp != 0) {
        fprintf(stderr, "vrec: zoom needs vipp 0 (sensor pair A/B)\n");
        return -1;
    }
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
    if (audio_codec_parse(cfg.audio) < 0) {
        fprintf(stderr, "vrec: audio must be off, aac or g711a\n");
        return -1;
    }
    if (cfg.audio_rate != 8000 && cfg.audio_rate != 16000) {
        fprintf(stderr, "vrec: audio_rate must be 8000 or 16000\n");
        return -1;
    }
    if (cfg.audio_record && strcmp(cfg.audio, "aac")) {
        fprintf(stderr, "vrec: audio_record=1 needs audio=aac (sound in MPEG-TS files)\n");
        return -1;
    }
    if (cfg.audio_record && strcmp(cfg.container, "ts")) {
        fprintf(stderr, "vrec: audio_record=1 needs container=ts\n");
        return -1;
    }
    if (!strcmp(cfg.audio, "g711a") && cfg.audio_rate != 8000) {
        fprintf(stderr, "vrec: audio=g711a needs audio_rate=8000\n");
        return -1;
    }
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
    if (osd_pos_parse(cfg.osd_pos) < 0 || osd_pos_parse(cfg.gun_osd_pos) < 0) {
        fprintf(stderr, "vrec: osd_pos, gun_osd_pos must be tl, tr, bl or br\n");
        return -1;
    }
    if (osd_mask_check(cfg.mask, 0) < 0 || osd_mask_check(cfg.gun_mask, 1) < 0) {
        fprintf(stderr, "vrec: mask, gun_mask: up to 4 shapes separated by ';', in %% of the frame (0..100): "
                "rectangle x0,y0,x1,y1 (x1 > x0, y1 > y0) or polygon p:x,y,x,y,x,y,... (3..8 points); optional tail "
                "@pan,tilt (mask only, not gun_mask: PTZ head position in steps 0..8191; then -100..200 %% allowed)\n");
        return -1;
    }
    if (osd_items_parse(cfg.osd_items) < 0 || osd_items_parse(cfg.gun_osd_items) < 0) {
        fprintf(stderr, "vrec: osd_items, gun_osd_items: comma-separated list of time, text, res, fps, kbps, rec, file, boxes\n");
        return -1;
    }
    if (osd_text_check(cfg.osd_text) || osd_text_check(cfg.osd_time_fmt) || osd_text_check(cfg.gun_osd_text) ||
        osd_text_check(cfg.gun_osd_time_fmt)) {
        fprintf(stderr, "vrec: osd_text, osd_time_fmt (and gun_): UTF-8 with Latin, Cyrillic, digits, punctuation, No and degree sign only (the OSD font has no other letters), without \" \\ { }\n");
        return -1;
    }
    if (cfg.rtsp_auth[0] && (!strchr(cfg.rtsp_auth, ':') || cfg.rtsp_auth[0] == ':')) {
        fprintf(stderr, "vrec: rtsp_auth must be user:password\n");
        return -1;
    }
    return 0;
}

/* Все настройки одним объектом. Пароль RTSP не выводится: "user:*". */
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

static void usage(void)
{
    fprintf(stderr,
        "usage: vrec [-c conf] [-T] [-S status.json] [-v vipp] [-W width] [-H height] [-f fps] [-b kbit/s]\n"
        "            [-j 0|1] [-G 0|1] [-K gun_width] [-M gun_height] [-F gun_fps] [-B gun_kbit/s] [-R 0|1] [-D 0|1] [-Q path]\n"
        "            [-g gop_sec] [-s segment_sec] [-t total_sec] [-r 0|1] [-o dir] [-w 0|1]\n"
        "            [-p rtsp_port] [-P rtsp_path] [-a user:pass] [-l mpp_log_level 0..3] [-u log_burst]\n"
        "            [-n 0|1|2] [-i isp_cfg_dir|-] [-z grade] [-Z ratio] [-L limit] [-X x] [-Y y]\n"
        "            [-m segment_mb] [-x min_free_mb] [-y min_free_pct] [-q max_rec_mb] [-k keep_days]\n"
        "            [-E oldest|all|stop] [-I photo_interval] [-J photo_quality] [-O 0|1] [-U 0|1]\n"
        "defaults: -c " VREC_CONF " (if exists), -S " VREC_STATUS ",\n"
        "          -v 0 -W 1280 -H 720 -f 15 -b 0 (by frame size) -g 2 -s 300 -t 0 (forever), -r 0 (no rotation),\n"
        "          dir = $(cat " REC_READY ")/video, -w 1 (record to SD), -p 554 (0 = no RTSP),\n"
        "          -P stream, no RTSP auth, log level 1 (warn),\n"
        "          -n 0 (IR LEDs off; 1 or 2 = IR LEDs + mono ISP),\n"
        "          isp_cfg_dir = " ISP_CFG_DIR "/gc2083_{color|ir}_{cj (vipp 0)|gj},\n"
        "          -i - = built-in SDK tuning (gc2053)\n"
        "          -z 0 (no zoom; 1..10 = zoom grade, vipp 0 only), -Z 283 -L 430 -X 0 -Y -20 (factory mulzoomInfo)\n"
        "          -e 0 (1 = log AE per frame for 3 s after A/B switch)\n"
        "          -j 1 (VI frames in LBC 2.0x, 0 = NV21: +3 MB RAM per pipeline)\n"
        "          -G 1 (second pipeline: vipp 1 \"gun\"; 0 = off), -K 1280 -M 720 -F 15 -B 0 -R 0 (gun size,\n"
        "          fps, kbit/s, rotation), -D 1 (record gun: files *_gun.ts), -Q gun (rtsp://ip/gun)\n"
        "          -0 ts (container: ts = MPEG-TS, h264 = raw Annex-B)\n"
        "          -@ 8555 (WebRTC UDP port, 0 = off; signaling via " WEBRTC_DIR ", see webrtc.c)\n"
        "          -m 0 (segment MiB, 0 = only the FAT32 limit %d), -x 1024 (min free MiB) -y 0 (min free %%),\n"
        "          -q 0 (max MiB of own recordings, 0 = no limit), -k 0 (keep days, 0 = forever),\n"
        "          -E oldest (when full: oldest = delete oldest, all = delete all, stop = stop recording)\n"
        "          -I 0 (photo every N s, 0 = on command only: SIGHUP + " "/tmp/vrec.photo" "), -J 85 (JPEG quality),\n"
        "          -O 1 (timer photos from gun too), -U 1 (zoom on main photos, like the video)\n"
        "          -! 1 (OSD on the picture), -= time (OSD items: time,text,res,fps,kbps,rec,file,boxes), -< text,\n"
        "          -+ \"%%Y-%%m-%%d %%H:%%M:%%S\" (OSD time, strftime), -> tl (OSD corner: tl|tr|bl|br)\n"
        "-T: check settings, print them as JSON and exit\n"
        "frame sizes (-W x -H, -K x -M): ", SEG_MAX_MB);
    print_sizes(stderr);
    fprintf(stderr, "\nfps by size (-f, -F):");
    for (unsigned i = 0; i < NSIZES; i++) {
        fprintf(stderr, " %dx%d=", frame_sizes[i].w, frame_sizes[i].h);
        print_fps(stderr, i);
    }
    fprintf(stderr, "\nbitrate 0 (auto) at 15 fps by size, x(fps+5)/20 at other fps:");
    for (unsigned i = 0; i < NSIZES; i++)
        fprintf(stderr, " %dx%d=%d", frame_sizes[i].w, frame_sizes[i].h, frame_sizes[i].kbps);
    fprintf(stderr, "\nconf keys (key=value):");
    for (unsigned i = 0; i < NOPTS; i++)
        if (opts[i].flag)
            fprintf(stderr, " %s(-%c)", opts[i].key, opts[i].flag);
        else
            fprintf(stderr, " %s", opts[i].key);           /* только в vrec.conf */
    fputc('\n', stderr);
}

/* Ключи командной строки. Файл настроек (-c) читается раньше, в main, чтобы ключи его перекрывали. */
int parse_args(int argc, char **argv, int *test)
{
    char optstr[2 * NOPTS + 8], where[4];
    unsigned i, n = 0;
    int opt;

    for (i = 0; i < NOPTS; i++) {
        if (!opts[i].flag)                  /* ключ только для vrec.conf: букв и цифр не осталось */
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
