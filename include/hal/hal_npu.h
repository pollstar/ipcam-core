/*
 * hal_npu.h — neural accelerator: frame → list of detected objects.
 *
 * Boards have different accelerators and networks, and the models are not interchangeable:
 *
 *   V851SE: VeriSilicon (VIPLite, NBG), YOLO networks — the output is parsed by yolo.c, called by the board HAL.
 *   ST426:  Fullhan's own (nna.ko, FH_NNA_*, own .nbg format), the detector is not YOLO —
 *           own output parsing.
 *
 * So the HAL returns READY BOXES. On the platform side: the model, frame input, tensor parsing
 * (anchors, quantization), threshold, duplicate suppression (NMS), conversion to frame fractions without
 * the letterbox margins. On the common code side (src/core/npu.c): run rate, holding boxes between runs,
 * events, zones, photos, text overlays.
 *
 * Order: hal_npu_init → hal_npu_open of each pipeline → { hal_npu_run → [hal_npu_frame] →
 * hal_npu_release } → hal_npu_close → hal_npu_deinit. All from one thread, the pipelines are running
 * during this time (after hal_venc_start, before hal_venc_stop).
 */
#ifndef IPCAM_HAL_NPU_H
#define IPCAM_HAL_NPU_H

#include <stddef.h>
#include <stdio.h>

struct pipe;

#define HAL_NPU_MAX_BOX   16
#define HAL_NPU_LABEL_LEN 16
#define HAL_NPU_MAX_CLASS 80

/* Box in fractions of the pipeline frame, 0..1, clipped to the frame: x0 < x1, y0 < y1. */
struct hal_npu_box {
    float x0, y0, x1, y1;
    float score;                        /* confidence 0..1 */
    int cls;                            /* model class number, 0..classes-1; the name is hal_npu_label */
};

struct hal_npu_result {
    struct hal_npu_box box[HAL_NPU_MAX_BOX];    /* by descending score */
    int n;
    float infer_ms, post_ms;            /* network run and output parsing */
    int w, h;                           /* sensor picture in the run frame (hal_npu_frame), pixels, even */
};

struct hal_npu_info {
    int w, h;                           /* model input, pixels: for display only, boxes are already in fractions */
    int classes;                        /* no more than HAL_NPU_MAX_CLASS */
    const char *kind;                   /* network type for display: "yolo", "v5lite", "ssd"; the string always lives */
};

int hal_npu_init(const char *model_path);       /* 0 — model loaded, -1 — error */
void hal_npu_deinit(void);

/* Information about the loaded model. 0 — available, -1 — model not loaded. */
int hal_npu_info(struct hal_npu_info *info);

/* Class name ("person", as in COCO; "classN" for an unnamed one), buf is HAL_NPU_LABEL_LEN.
 * The common code builds the filter from npu_classes by these same names. */
const char *hal_npu_label(int cls, char *buf, size_t size);

/* Pipeline input: set up and release. It is also released on the fly — when a pipeline is stopped while the network
 * goes on working with the other. hal_npu_close without open is harmless. 0 — done, -1 — error. */
int hal_npu_open(struct pipe *p);
void hal_npu_close(struct pipe *p);

/* Run a frame from a pipeline through the network. The platform takes the frame from VI itself — that is cheaper
 * than dragging it through the common code. It must be fresh, not one that has been waiting in a queue since the previous
 * call: it is called several times a second, less often than frames arrive. Wait for a frame no longer than ~0.3 s. thr — score threshold 0..1. on — one byte per model class,
 * 0 — the class is not needed; NULL — all are needed. The filter is applied before selecting HAL_NPU_MAX_BOX boxes,
 * otherwise unwanted classes would push out the wanted ones.
 * 1 — there was a run (there may be zero boxes), 0 — there was no frame, -1 — failure.
 * With 0 and -1 there are no boxes in res (n = 0).
 * After 1 the run frame stays with the caller until hal_npu_release — call it as soon as the frame is not needed:
 * the input has few buffers. */
int hal_npu_run(struct pipe *p, float thr, const unsigned char *on, struct hal_npu_result *res);

/* Write the run frame into f: NV12 res->w x res->h (BT.709, 16..235), Y and UV contiguous, without the
 * letterbox margins. The boxes of the run refer to it. Only between run and release. -1 — error. */
int hal_npu_frame(struct pipe *p, FILE *f);
void hal_npu_release(struct pipe *p);

#endif
