/* Defaults of the nominal board for make check: what check_cfg requires (core/defaults.h). */
#include "core/core.h"
#include "core/defaults.h"

int board_log_level = 1;
int board_log_burst = 0;

static const struct frame_size sizes[] = { { 1280, 720, 1024 }, { 640, 480, 512 } };
static const int fps_steps[] = { 5, 10, 15, 20, 25 };

const struct frame_size *board_frame_sizes(int *n, const int **steps, int *nfps, int *fps_ref)
{
    *n = sizeof(sizes) / sizeof(sizes[0]);
    *steps = fps_steps;
    *nfps = sizeof(fps_steps) / sizeof(fps_steps[0]);
    *fps_ref = 25;
    return sizes;
}

#define SET(field, s) snprintf(c->field, sizeof(c->field), "%s", s)

void board_defaults(struct vrec_cfg *c)
{
    c->width = 1280;
    c->height = 720;
    c->fps = c->sensor_fps = 25;
    c->gop_sec = 2;
    c->seg_sec = 300;
    c->rec = 1;
    c->rtsp_port = 554;
    SET(status, VREC_STATUS);           /* not written here: main.c sets -S */
    SET(rtsp_path, "stream");
    SET(container, "ts");
    SET(full_policy, "oldest");
    SET(osd_items, "time");
    SET(osd_time_fmt, "%H:%M:%S");
    SET(osd_pos, "tl");
#if FEAT_LIGHT
    c->light_night = 1200;
    c->light_day = 1500;
#endif
#if FEAT_NPU
    SET(npu_classes, "person");
#endif
#if FEAT_AUDIO
    c->audio_rate = 16000;
    SET(audio, "off");
#endif
#if FEAT_GUN
    c->gun = 1;
    c->gun_width = 1280;
    c->gun_height = 720;
    c->gun_fps = 25;
    SET(gun_rtsp_path, "gun");
    SET(gun_osd_items, "time");
    SET(gun_osd_time_fmt, "%H:%M:%S");
    SET(gun_osd_pos, "tl");
#endif
}
