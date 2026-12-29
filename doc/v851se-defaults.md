**English** | [Русский](v851se-defaults.ru.md)

# V851SE defaults (for the future src/plat/defaults.c of this board)

When `conf.c` was moved into `src/core/` (separating it from the constants of one camera), the table of
defaults and the table of frame sizes were taken out of it: these are properties of the camera, not of the parsing mechanics.

The V851SE project (`openipc_v851se/`) **does not use** the common code yet — it has its own
full copy of all modules, including `conf.c`. So its `defaults.c` has not been written yet, and
the values are preserved here verbatim, so that when the board is moved to `ipcam-core` they do not have to be
reconstructed from history.

The mapping to fields is direct: each line of the initializer becomes an assignment in
`board_defaults`, strings via `snprintf`. Sizes and frame rates go into `board_frame_sizes`.

## Defaults (the former `struct vrec_cfg cfg = { ... }`)

```c
struct vrec_cfg cfg = {
    .sensor_fps = 25, .gun_ae_min_fps = -1, .zoom = 1, .width = 1280, .height = 720, .fps = 25, .kbps = 0, .gop_sec = 2, .seg_sec = 300,
    .rec = 1, .rtsp_port = 554, .webrtc_port = 8555, .rtsp_path = "stream", .status = VREC_STATUS,
    .zoom_ratio = 283, .zoom_limit = 430, .zoom_y = -20,   /* mulzoomInfo from the factory default_cfg.txt */
    .lbc = 1, .gun = 1, .gun_width = 1280, .gun_height = 720, .gun_fps = 25, .gun_kbps = 0, .gun_rec = 1,
    .gun_rtsp_path = "gun",
    .min_free_mb = 1024, .full_policy = "oldest", .container = "ts", .photo_quality = 85, .photo_gun = 1, .photo_zoom = 1,
    .white_bright = 100, .white_sec = 30, .light_night = 900, .light_day = 1600, .light_hold = 10,
    .motion_min = 2, .npu_rate = 3, .npu_thr = 50, .npu_photo = 1, .npu_gun = 1, .gun_npu_thr = 50, .gun_npu_photo = 1, .event_pre = 5, .event_post = 15,
    .ptz = 1, .ptz_pan_steps = 1040, .ptz_tilt_steps = 157, .ptz_pan_deg = 276, .ptz_tilt_deg = 110,
    .npu_model = "/usr/bin/ai/v5lite_320_192_person_yuv.nb", .npu_classes = "person",
    .ptz_period = 0x9F, .ptz_pan_shift = 547, .ptz_tilt_shift = 1302,   /* measured 2026-11-19: pan +40 → 35/160 of the frame */                 /* PTZ.md: middle of pan 520 steps from the end stop, tilt 157 — verified 2026-11-17 */
    .audio = "off", .audio_rate = 16000, .audio_kbps = 32, .audio_live = 1,
    .agc_target = -12, .agc_max_gain = 24, .agc_speed = 6, .agc_noise_floor = -28,   /* 5.21: louder for conversation, with ANS */
    .aec = 1, .ans = 1, .ans_mode = 1,
    .mic_gain = 20,                     /* ROADMAP_SD 5.20, step 0: at 31 dB speech close to the camera is clipped */
    .spk = 1, .spk_volume = 70, .spk_max = 100, .spk_talk_volume = 100, .spk_talk_agc = 1,
    .osd = 1, .osd_items = "time", .osd_time_fmt = "%Y-%m-%d %H:%M:%S", .osd_pos = "tl",
    .gun_osd = 1, .gun_osd_items = "time", .gun_osd_time_fmt = "%Y-%m-%d %H:%M:%S", .gun_osd_pos = "tl",
};
```

## Frame sizes and rates (the former `frame_sizes`, `fps_steps`, `FPS_MAX`)

```c
/* Frame sizes: only these width x height pairs (and gun_width x gun_height). 16:9 like the sensor, no larger than 1280x720.
 * 1920x1080 removed (2026-11-18): two 1080p together with NPU, audio and WebRTC do not fit into 64 MB — after gun started
 * 1.7 MB remained with a threshold of 6 MB, and gun was turned off. An old vrec.conf with 1920x1080 is lowered to 1280x720 (check_cfg).
 * When scaling in VIPP both sides are multiples of 16: with 960x540 there are no frames, and VI does not come up until reboot.
 * kbps is the bitrate at bitrate=0 (auto) and 15 fps, roughly by frame area. The sensor always reads 1920x1080, smaller
 * sizes are scaled in VIPP, so the fps limit is the same for all sizes — the sensor rate sensor_fps: with the stock driver
 * of the GC2083 it is 15 (63.6 MHz / (3140 x 1350)), with the sensor.c mode 25 (120 MHz / (3556 x 1350), ROADMAP_SD 5.23).
 * A rate below the sensor's is done by skipping frames in VENC by PTS (venc_start). */
#define FPS_MAX 25
static const struct { int w, h, kbps; } frame_sizes[] = {
    { 1280, 720, 1024 }, { 1024, 576, 768 }, { 768, 432, 512 },
    { 512, 288, 256 },
};
#define NSIZES (sizeof(frame_sizes) / sizeof(frame_sizes[0]))
static const int fps_steps[] = { 5, 10, 15, 20, 25 };  /* allowed fps, not above sensor_fps */
#define NFPS (sizeof(fps_steps) / sizeof(fps_steps[0]))```

The reference frame rate for bitrates (`fps_ref`) on this board is 15: in the former `auto_kbps` this was
hardcoded as `k * (fps + 5) / 20`, i.e. `fps_ref + 5`.

## The `usage` help text

The former `usage()` listed the defaults by hand ("-W 1280 -H 720 -f 15 ..."). That list was not
carried over: now the help prints what is actually in `cfg` after `board_defaults`,
so it is correct on every board by itself. The text of the former variant is in the git history,
in the commit that moved `conf.c`.
