/*
 * HAL stubs for make check: the whole include/hal contract without hardware. The headers are included, so
 * a changed signature breaks the build here, and a new call without a stub breaks linking. There are no frames.
 */
#include <string.h>

#include "core/core.h"
#include "hal/hal_audio.h"
#include "hal/hal_light.h"
#include "hal/hal_motion.h"
#include "hal/hal_npu.h"
#include "hal/hal_overlay.h"
#include "hal/hal_ptz.h"
#include "hal/hal_video.h"

/* ---------- video ---------- */

int hal_video_init(void) { return 0; }
void hal_video_deinit(void) {}
int hal_vi_start(struct pipe *p) { return 0; }
void hal_vi_stop(struct pipe *p) {}
int hal_vi_rotate(struct pipe *p, int rot180) { return -1; }
void hal_isp_load_cfg(const struct pipe *p, int ir_mode) {}
int hal_venc_create(struct pipe *p) { return 0; }
int hal_venc_start(struct pipe *p) { return 0; }
void hal_venc_stop(struct pipe *p) {}
void hal_venc_destroy(struct pipe *p) {}
int hal_venc_header(const struct pipe *p, const void **data, unsigned *len) { return -1; }
int hal_venc_get(struct pipe *p, struct hal_frame *f, int timeout_ms) { return 0; }
void hal_venc_release(struct pipe *p, struct hal_frame *f) {}
int hal_venc_request_idr(struct pipe *p) { return 0; }
int hal_venc_set_bitrate(struct pipe *p, int kbps) { return -1; }
void hal_video_json(struct json *j) { json_obj(j, "sensor"); json_end(j); }
int hal_snap_get(struct pipe *p, int width, int quality, struct hal_snap *s) { return -1; }
void hal_snap_release(struct pipe *p, struct hal_snap *s) {}

/* ---------- audio ---------- */

int hal_ai_start(const struct hal_audio_cfg *c) { return -1; }
void hal_ai_stop(void) {}
int hal_ai_gain(int mic_gain) { return -1; }
int hal_ai_get(const void **data, unsigned *len, uint64_t *pts_us, int timeout_ms) { return 0; }
void hal_ai_release(void) {}
int hal_ao_start(const struct hal_audio_cfg *c) { return -1; }
void hal_ao_stop(void) {}
int hal_ao_send(const void *data, unsigned len) { return -1; }
int hal_ao_volume(int percent) { return -1; }
int hal_ao_drain(void) { return 0; }

/* ---------- light ---------- */

int hal_light_init(void) { return 0; }
void hal_light_deinit(void) {}
int hal_ircut_set(int mode) { return 0; }
int hal_ir_led(int on) { return 0; }
int hal_white_led(int percent) { return 0; }
int hal_light_sensor(int *value) { return -1; }
int hal_light_sensor_sat(void) { return 4095; }

/* ---------- motion ---------- */

int hal_motion_enable(struct pipe *p) { return 0; }
void hal_motion_disable(struct pipe *p) {}
int hal_motion_poll(struct pipe *p, struct hal_motion_map *m) { return 0; }

/* ---------- neural accelerator ---------- */

int hal_npu_init(const char *model_path) { return -1; }
void hal_npu_deinit(void) {}
int hal_npu_info(struct hal_npu_info *info) { return -1; }
const char *hal_npu_label(int cls, char *buf, size_t size) { snprintf(buf, size, "class%d", cls); return buf; }
int hal_npu_open(struct pipe *p) { return -1; }
void hal_npu_close(struct pipe *p) {}
int hal_npu_run(struct pipe *p, float thr, const unsigned char *on, struct hal_npu_result *res)
{
    memset(res, 0, sizeof(*res));
    return 0;
}
int hal_npu_frame(struct pipe *p, FILE *f) { return -1; }
void hal_npu_release(struct pipe *p) {}

/* ---------- overlay ---------- */

int hal_overlay_create(int target, int chn, int x, int y, int w, int h) { return -1; }
int hal_overlay_update(int handle, const uint16_t *argb1555, int w, int h) { return -1; }
int hal_overlay_show(int handle, int on) { return -1; }
void hal_overlay_destroy(int handle) {}
void hal_overlay_forget(int handle) {}
int hal_mask_set(int chn, const int *rects, int n) { return -1; }
int hal_box_set(int target, int chn, const int *rects, int n, int thick) { return -1; }

/* ---------- motors ---------- */

int hal_ptz_init(const struct hal_ptz_cfg *c) { return -1; }
void hal_ptz_deinit(void) {}
int hal_ptz_move(int axis, int steps) { return -1; }
int hal_ptz_stop(int axis) { return 0; }
int hal_ptz_moving(int axis) { return 0; }
int hal_ptz_pos(int axis, int *pos) { return -1; }
int hal_ptz_set_pos(int axis, int pos) { return -1; }
int hal_ptz_needs_homing(void) { return 0; }
