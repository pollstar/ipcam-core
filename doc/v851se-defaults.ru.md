[English](v851se-defaults.md) | **Русский**

# Умолчания V851SE (для будущего src/plat/defaults.c этой платы)

Когда `conf.c` переносили в `src/core/` (отделение от констант одной камеры), из него вынули
таблицу умолчаний и таблицу размеров кадра: это свойство камеры, а не механики разбора.

Проект V851SE (`openipc_v851se/`) собственный общий код пока **не использует** — у него своя
полная копия всех модулей, включая `conf.c`. Поэтому его `defaults.c` ещё не написан, и
значения сохранены здесь дословно, чтобы при переводе платы на `ipcam-core` их не пришлось
восстанавливать по истории.

Соответствие полям — прямое: каждая строка инициализатора становится присваиванием в
`board_defaults`, строки — через `snprintf`. Размеры и частоты — в `board_frame_sizes`.

## Умолчания (бывший `struct vrec_cfg cfg = { ... }`)

```c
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
```

## Размеры кадра и частоты (бывшие `frame_sizes`, `fps_steps`, `FPS_MAX`)

```c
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
#define NFPS (sizeof(fps_steps) / sizeof(fps_steps[0]))```

Опорная частота для битрейтов (`fps_ref`) у этой платы — 15: в прежнем `auto_kbps` это было
зашито как `k * (fps + 5) / 20`, то есть `fps_ref + 5`.

## Подсказка `usage`

Прежний `usage()` перечислял умолчания от руки («-W 1280 -H 720 -f 15 ...»). Этот список не
переносился: теперь подсказка печатает то, что реально лежит в `cfg` после `board_defaults`,
поэтому на каждой плате она верна сама собой. Текст прежнего варианта — в истории git,
коммит с переносом `conf.c`.
