/*
 * hal_video.h — video pipeline: sensor → VI/ISP → encoder → stream. This is the only place where the common
 * code touches the platform MPP; the implementation is in <project>/app/src/hal/.
 *
 * The model, common to Allwinner MPP (V851SE) and Fullhan MPP (FH8852): a pipeline is a capture channel
 * bound to an encoder channel. The common code owns the pipeline (struct pipe), while its HAL creates and
 * tears it down. The common code takes ready frames from the encoder (hal_venc_get/_release) and distributes them
 * to files, RTSP and WebRTC — that part does not concern the platform.
 *
 * All functions return 0 on success and -1 on error, except where noted.
 * Threading: pipe_*, hal_vi_* and hal_venc_create are called by the main thread; hal_venc_get/_release —
 * only by the encoder thread of this pipeline.
 */
#ifndef IPCAM_HAL_VIDEO_H
#define IPCAM_HAL_VIDEO_H

#include <stdint.h>

#include "core/board.h"

struct pipe;
struct json;

/* ---------- subsystem life cycle ---------- */

int hal_video_init(void);               /* before any pipeline: MPP SYS, video memory */
void hal_video_deinit(void);

/* ---------- capture: sensor + ISP ---------- */

int hal_vi_start(struct pipe *p);
void hal_vi_stop(struct pipe *p);

/* Rotation by 180° without stopping capture. -1 — the board cannot do this or it failed: the picture is as before, the rotation
 * will be applied by a restart. */
int hal_vi_rotate(struct pipe *p, int rot180);

/* ISP profile: day/night/white light. Called at start and on the fly after the illumination mode changes.
 * A platform without switchable profiles implements this as an empty function. */
void hal_isp_load_cfg(const struct pipe *p, int ir_mode);

/* ---------- encoder ---------- */

/*
 * Order: hal_vi_start → hal_venc_create → hal_venc_start → frames → hal_venc_stop → hal_venc_destroy →
 * hal_vi_stop. Start is separated from creation because frames accumulate after it, and they are taken by a thread that
 * must be about to start by this time; stop is separate because the overlay is removed from an encoder that no longer
 * accepts frames but is still alive. Each stop function is safe even without its counterpart: after a failed
 * start the common code calls all of them.
 */
int hal_venc_create(struct pipe *p);    /* encoder channel and the binding of capture to it */
int hal_venc_start(struct pipe *p);     /* frames are flowing */
void hal_venc_stop(struct pipe *p);
void hal_venc_destroy(struct pipe *p);

/* SPS/PPS of the ready encoder (Annex-B): for the file header, RTSP and WebRTC. Called after hal_venc_start; a platform
 * that learns them only from the first keyframe waits for it right there. The buffer belongs to the HAL and lives until
 * hal_venc_destroy. -1 — no header (yet). */
int hal_venc_header(const struct pipe *p, const void **data, unsigned *len);

/* One frame from the encoder. Blocking, with a timeout; a frame consists of at most two pieces
 * (the ring buffer may have wrapped), b == NULL — there is one piece. SPS and PPS are not part of the frame, even if the encoder
 * sends them in the stream: the receiver puts them before a keyframe, taking them from hal_venc_header.
 *   1  — frame received
 *   0  — timeout, no frame (not an error)
 *  -1  — encoder failure
 * A received frame must be returned with hal_venc_release. */
struct hal_frame {
    const void *a; unsigned la;
    const void *b; unsigned lb;
    uint64_t pts_us;                    /* platform clock: monotonic on Allwinner, own and drifting on Fullhan */
    int key;                            /* keyframe (IDR) */
    void *priv;                         /* the HAL puts its own data here; the common code does not touch it */
};
int hal_venc_get(struct pipe *p, struct hal_frame *f, int timeout_ms);
void hal_venc_release(struct pipe *p, struct hal_frame *f);

int hal_venc_request_idr(struct pipe *p);           /* the next frame is a keyframe */
int hal_venc_set_bitrate(struct pipe *p, int kbps); /* on the fly; -1 — the platform cannot */

/* ---------- state ---------- */

/* Append own keys to the open /tmp/vrec.json object (json_obj, json_int, ...). Called from any thread. */
void hal_video_json(struct json *j);

/* ---------- JPEG snapshot ---------- */

/* Fresh pipeline frame as JPEG, same as in video: with rotation, zoom and overlay. Called only by the photo thread while
 * the pipeline is running; does not disturb the encoder thread.
 *   width — desired width, 0 — full frame. The HAL takes the nearest size it can do, not narrower than width; what
 *           came out is in s->w, s->h.
 *   quality 1..100.
 * 0 — the snapshot is ready, data lives until hal_snap_release (must be returned, the next snapshot comes after that);
 * -1 — failed, nothing to return. */
struct hal_snap {
    const void *data;
    unsigned len;
    int w, h;
};
int hal_snap_get(struct pipe *p, int width, int quality, struct hal_snap *s);
void hal_snap_release(struct pipe *p, struct hal_snap *s);

#endif
