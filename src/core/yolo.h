/*
 * Decoders of YOLO outputs for the NPU (ROADMAP_SD 5.13, 5.37). No dependency on VIPLite: the description of inputs and
 * model outputs are passed in by the caller (the board's hal_npu.c). Built only with NPU_YOLO := 1 in board.mk.
 *
 * Two kinds of NBG models are supported, the kind is determined from the outputs (yolo_model_detect):
 *
 * YOLO_V5LITE — the stock v5lite_320_192_person_yuv.nb (YOLOv5-Lite, people) and own ones from npu-models (YOLOv5-Lite COCO).
 *   NV12 input, frame stretched. Output: fp32 (stock) or uint8/int8 with quantisation [N][5 + nc] = x, y, w, h, obj, classes — sigmoids (values already in 0..1).
 *   Row order: stride 8, 16, 32; within a stride — 3 anchors; within an anchor — cells row by row.
 *   Standard YOLOv5 anchors. Verified 2026-11-17 on YOLOv5 test pictures (zidane, bus).
 *
 * YOLO_V3 — darknet yolov3 / yolov3-tiny (e.g. yolov3-tiny COCO from the MPP SDK, sample_odet_demo):
 *   2 or 3 outputs [gw][gh][3 * (5 + nc)], planar: channel c, cell y * gw + x; logits (sigmoid and exp
 *   here). Type — uint8/int8 with quantisation (scale, zero point) or fp32. NV21 input, frame fitted into a square
 *   with margins (letterbox): with NV12 and stretching the model finds almost nothing (verified 2026-11-18).
 *   Darknet anchors: tiny (2 outputs) — 10,14 23,27 37,58 81,82 135,169 344,319; yolov3 (3 outputs) — standard.
 *   Smaller grid — larger anchors.
 */
#ifndef NPU_YOLO_H
#define NPU_YOLO_H

#include <stddef.h>

/* Stock people model: default sizes (vip_probe -d). */
#define YOLO_W    320
#define YOLO_H    192
#define YOLO_ROWS 3780

#define YOLO_MAX_OUT 3
#define YOLO_MAX_CLASSES 80

enum { YOLO_V5LITE = 1, YOLO_V3 };
enum { YOLO_FP32, YOLO_U8, YOLO_I8 };      /* type of output elements */

struct yolo_box {
    float score;            /* obj * class */
    float x0, y0, x1, y1;   /* in model input pixels, clipped to the input */
    int cls;                /* class number */
};

/* Tensor as VIPLite describes it: sizes[0] changes fastest. */
struct yolo_io {
    int dims;
    unsigned sizes[4];
    int fmt;                /* YOLO_FP32, YOLO_U8, YOLO_I8; anything else — model not supported */
    float scale;            /* quantisation (U8, I8): v = (q - zp) * scale */
    int zp;
};

struct yolo_model {
    int kind;               /* YOLO_V5LITE, YOLO_V3 */
    int w, h;               /* input */
    int nv21;               /* NV21 input (V, then U), otherwise NV12 */
    int letterbox;          /* frame fitted into the input with margins, otherwise stretched */
    int classes;
    int nout;
    struct yolo_io out[YOLO_MAX_OUT];
    int rows;               /* V5LITE: number of output rows */
    float anchors[YOLO_MAX_OUT][3][2];  /* V3: anchors of output i, in input pixels */
};

/* From model inputs (Y and UV, uint8) and outputs: kind, input format, anchors. 0 — supported, otherwise -1 and text in err. */
int yolo_model_detect(struct yolo_model *m, const struct yolo_io *in, int nin, const struct yolo_io *out, int nout,
                      char *err, int elen);

/* Outputs outs[i] (model data as is) → boxes with score >= thr, only of classes with on[cls] != 0 (on == NULL — all),
 * NMS within a class (IoU iou_thr). Writes at most max boxes into boxes by descending score, returns their number. */
int yolo_decode_model(const struct yolo_model *m, const void *const *outs, float thr, float iou_thr,
                      const unsigned char *on, struct yolo_box *boxes, int max);

#define YOLO_LABEL_LEN 16
/* Class name: COCO with 80 classes, "person" with one, otherwise "classN" in buf (YOLO_LABEL_LEN is enough). */
const char *yolo_label(const struct yolo_model *m, int cls, char *buf, size_t size);

/* Stock people model: fp32 output [YOLO_ROWS][6] (vip_probe -d). */
int yolo_decode(const float *out, float thr, float iou_thr, struct yolo_box *boxes, int max);

#endif
