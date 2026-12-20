/* Декодеры выходов YOLO (YOLOv5-Lite стока и darknet yolov3), см. yolo.h. */
#include "yolo.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Кандидатов до NMS бывает несколько десятков; больше этого числа берём лучшие. */
#define MAX_CAND 256

static const char *const coco[YOLO_MAX_CLASSES] = {
    "person", "bicycle", "car", "motorbike", "aeroplane", "bus", "train", "truck", "boat", "traffic light",
    "fire hydrant", "stop sign", "parking meter", "bench", "bird", "cat", "dog", "horse", "sheep", "cow",
    "elephant", "bear", "zebra", "giraffe", "backpack", "umbrella", "handbag", "tie", "suitcase", "frisbee",
    "skis", "snowboard", "sports ball", "kite", "baseball bat", "baseball glove", "skateboard", "surfboard",
    "tennis racket", "bottle", "wine glass", "cup", "fork", "knife", "spoon", "bowl", "banana", "apple",
    "sandwich", "orange", "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair", "sofa",
    "pottedplant", "bed", "diningtable", "toilet", "tvmonitor", "laptop", "mouse", "remote", "keyboard",
    "cell phone", "microwave", "oven", "toaster", "sink", "refrigerator", "book", "clock", "vase", "scissors",
    "teddy bear", "hair drier", "toothbrush",
};

/* YOLOv5: якоря по страйдам 8, 16, 32. */
static const struct { int stride; float anchor[3][2]; } v5[3] = {
    {  8, {{ 10,  13}, { 16,  30}, { 33,  23}} },
    { 16, {{ 30,  61}, { 62,  45}, { 59, 119}} },
    { 32, {{116,  90}, {156, 198}, {373, 326}} },
};

/* darknet: якоря от малых к большим; большей сетке — первые. */
static const float v3_tiny[6][2] = { {10, 14}, {23, 27}, {37, 58}, {81, 82}, {135, 169}, {344, 319} };
static const float v3_full[9][2] = { {10, 13}, {16, 30}, {33, 23}, {30, 61}, {62, 45}, {59, 119},
                                     {116, 90}, {156, 198}, {373, 326} };

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float sigm(float v) { return 1.0f / (1.0f + expf(-v)); }

const char *yolo_label(const struct yolo_model *m, int cls, char *buf, size_t size)
{
    if (m && m->classes == YOLO_MAX_CLASSES && cls >= 0 && cls < YOLO_MAX_CLASSES)
        return coco[cls];
    if ((!m || m->classes == 1) && cls == 0)
        return "person";
    snprintf(buf, size, "class%d", cls);    /* в буфер вызывающего: зовут из двух потоков */
    return buf;
}

int yolo_coco_index(const char *name)
{
    for (int i = 0; i < YOLO_MAX_CLASSES; i++)
        if (!strcmp(name, coco[i]))
            return i;
    return -1;
}

int yolo_model_detect(struct yolo_model *m, const struct yolo_io *in, int nin, const struct yolo_io *out, int nout,
                      char *err, int elen)
{
    memset(m, 0, sizeof(*m));
    if (nin != 2 || in[0].fmt != YOLO_U8 || in[1].fmt != YOLO_U8 || in[0].dims < 2 || in[1].dims < 2 ||
        in[1].sizes[0] != in[0].sizes[0] || in[1].sizes[1] * 2 != in[0].sizes[1]) {
        snprintf(err, elen, "need 2 uint8 inputs Y [W,H] and UV [W,H/2] (NV12/NV21)");
        return -1;
    }
    m->w = in[0].sizes[0];
    m->h = in[0].sizes[1];
    if (m->w % 32 || m->h % 32 || m->w > 1024 || m->h > 1024) {
        snprintf(err, elen, "input %dx%d: need multiples of 32 up to 1024", m->w, m->h);
        return -1;
    }
    for (int i = 0; i < nout; i++)
        if (out[i].fmt != YOLO_FP32 && out[i].fmt != YOLO_U8 && out[i].fmt != YOLO_I8) {
            snprintf(err, elen, "output %d: unsupported element type", i);
            return -1;
        }

    /* YOLOv5-Lite: один выход [5 + nc][строки] — fp32 (сток) или uint8/int8 с квантованием (Acuity по умолчанию
     * квантует и выход: npu-models/acuity/convert.sh). */
    if (nout == 1 && out[0].dims >= 2 && out[0].sizes[0] > 5) {
        int rows = 0;

        for (int s = 0; s < 3; s++)
            rows += 3 * (m->w / v5[s].stride) * (m->h / v5[s].stride);
        if ((int)out[0].sizes[1] != rows) {
            snprintf(err, elen, "1 output [%u,%u]: expected %d rows for YOLOv5 %dx%d", out[0].sizes[0], out[0].sizes[1],
                     rows, m->w, m->h);
            return -1;
        }
        m->kind = YOLO_V5LITE;
        m->classes = out[0].sizes[0] - 5;
        m->rows = rows;
        m->nout = 1;
        m->out[0] = out[0];
        return m->classes <= YOLO_MAX_CLASSES ? 0 : (snprintf(err, elen, "%d classes, max %d", m->classes,
                                                              YOLO_MAX_CLASSES), -1);
    }

    /* darknet yolov3: 2 (tiny) или 3 выхода [gw][gh][3 * (5 + nc)]. */
    if (nout == 2 || nout == 3) {
        int order[YOLO_MAX_OUT], nc = -1;

        for (int i = 0; i < nout; i++) {
            const struct yolo_io *o = &out[i];

            if (o->dims < 3 || o->sizes[2] % 3 || o->sizes[2] / 3 <= 5 || o->sizes[0] * 32 > (unsigned)m->w * 2 ||
                (nc >= 0 && (int)o->sizes[2] / 3 - 5 != nc)) {
                snprintf(err, elen, "output %d [%u,%u,%u]: not a darknet YOLO layer", i, o->sizes[0], o->sizes[1],
                         o->sizes[2]);
                return -1;
            }
            nc = o->sizes[2] / 3 - 5;
            order[i] = i;
        }
        for (int i = 0; i < nout; i++)          /* по размеру сетки, от большей к меньшей */
            for (int j = i + 1; j < nout; j++)
                if (out[order[j]].sizes[0] > out[order[i]].sizes[0]) {
                    int t = order[i];

                    order[i] = order[j];
                    order[j] = t;
                }
        m->kind = YOLO_V3;
        m->nv21 = 1;
        m->letterbox = 1;
        m->classes = nc;
        m->nout = nout;
        for (int i = 0; i < nout; i++) {        /* выход i — его якоря: большая сетка — малые якоря */
            int rank = 0;

            for (int r = 0; r < nout; r++)
                if (order[r] == i)
                    rank = r;
            m->out[i] = out[i];
            for (int a = 0; a < 3; a++) {
                const float *an = nout == 2 ? v3_tiny[rank * 3 + a] : v3_full[rank * 3 + a];

                m->anchors[i][a][0] = an[0];
                m->anchors[i][a][1] = an[1];
            }
        }
        return nc <= YOLO_MAX_CLASSES ? 0 : (snprintf(err, elen, "%d classes, max %d", nc, YOLO_MAX_CLASSES), -1);
    }
    snprintf(err, elen, "%d outputs: need 1 (YOLOv5-Lite fp32) or 2-3 (darknet YOLO)", nout);
    return -1;
}

static float iou(const struct yolo_box *a, const struct yolo_box *b)
{
    float ix = (a->x1 < b->x1 ? a->x1 : b->x1) - (a->x0 > b->x0 ? a->x0 : b->x0);
    float iy = (a->y1 < b->y1 ? a->y1 : b->y1) - (a->y0 > b->y0 ? a->y0 : b->y0);
    if (ix <= 0 || iy <= 0) return 0;
    float inter = ix * iy;
    float u = (a->x1 - a->x0) * (a->y1 - a->y0) + (b->x1 - b->x0) * (b->y1 - b->y0) - inter;
    return u > 0 ? inter / u : 0;
}

static int by_score(const void *a, const void *b)
{
    float d = ((const struct yolo_box *)b)->score - ((const struct yolo_box *)a)->score;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

/* Кандидат в список; переполнение — заменить худшего. */
static void cand_add(struct yolo_box *cand, int *n, const struct yolo_box *b)
{
    int worst = 0;

    if (*n < MAX_CAND) {
        cand[(*n)++] = *b;
        return;
    }
    for (int i = 1; i < *n; i++)
        if (cand[i].score < cand[worst].score)
            worst = i;
    if (b->score > cand[worst].score)
        cand[worst] = *b;
}

/* Значение элемента выхода, с учётом квантования. */
static float val(const struct yolo_io *o, const void *d, int i)
{
    switch (o->fmt) {
    case YOLO_U8: return (((const unsigned char *)d)[i] - o->zp) * o->scale;
    case YOLO_I8: return (((const signed char *)d)[i] - o->zp) * o->scale;
    default: return ((const float *)d)[i];
    }
}

static void v5lite(const struct yolo_model *m, const void *d, float thr, const unsigned char *on,
                   struct yolo_box *cand, int *n)
{
    const struct yolo_io *o = &m->out[0];
    int nc = m->classes, len = 5 + nc, row = 0;

    for (int s = 0; s < 3; s++) {
        int st = v5[s].stride, gw = m->w / st, gh = m->h / st;

        for (int a = 0; a < 3; a++)
            for (int gy = 0; gy < gh; gy++)
                for (int gx = 0; gx < gw; gx++, row += len) {
                    float r[5], best;
                    int cls = 0;

                    r[4] = val(o, d, row + 4);
                    if (r[4] < thr)
                        continue;
                    best = val(o, d, row + 5);
                    for (int k = 1; k < nc; k++) {
                        float v = val(o, d, row + 5 + k);

                        if (v > best) {
                            best = v;
                            cls = k;
                        }
                    }
                    for (int k = 0; k < 4; k++)
                        r[k] = val(o, d, row + k);
                    float score = r[4] * best;
                    if (score < thr || (on && !on[cls]))
                        continue;
                    float cx = (2 * r[0] - 0.5f + gx) * st, cy = (2 * r[1] - 0.5f + gy) * st;
                    float w = 4 * r[2] * r[2] * v5[s].anchor[a][0];
                    float h = 4 * r[3] * r[3] * v5[s].anchor[a][1];
                    struct yolo_box b = {
                        score,
                        clampf(cx - w / 2, 0, m->w), clampf(cy - h / 2, 0, m->h),
                        clampf(cx + w / 2, 0, m->w), clampf(cy + h / 2, 0, m->h), cls,
                    };
                    cand_add(cand, n, &b);
                }
    }
}

static void v3(const struct yolo_model *m, const void *const *outs, float thr, const unsigned char *on,
               struct yolo_box *cand, int *n)
{
    int nc = m->classes;
    float lthr = thr > 0 && thr < 1 ? logf(thr / (1 - thr)) : -1e9f;   /* sigm(v) >= thr <=> v >= lthr */

    for (int i = 0; i < m->nout; i++) {
        const struct yolo_io *o = &m->out[i];
        const void *d = outs[i];
        int gw = o->sizes[0], gh = o->sizes[1], P = gw * gh;

        for (int a = 0; a < 3; a++) {
            int base = a * (5 + nc) * P;

            for (int c = 0; c < P; c++) {
                float lobj = val(o, d, base + 4 * P + c), obj, best;
                int cls = 0;

                if (lobj < lthr)
                    continue;
                best = val(o, d, base + 5 * P + c);
                for (int k = 1; k < nc; k++) {
                    float v = val(o, d, base + (5 + k) * P + c);

                    if (v > best) {
                        best = v;
                        cls = k;
                    }
                }
                obj = sigm(lobj);
                float score = obj * sigm(best);
                if (score < thr || (on && !on[cls]))
                    continue;
                int gx = c % gw, gy = c / gw;
                float cx = (sigm(val(o, d, base + c)) + gx) / gw * m->w;
                float cy = (sigm(val(o, d, base + P + c)) + gy) / gh * m->h;
                float w = expf(val(o, d, base + 2 * P + c)) * m->anchors[i][a][0];
                float h = expf(val(o, d, base + 3 * P + c)) * m->anchors[i][a][1];
                struct yolo_box b = {
                    score,
                    clampf(cx - w / 2, 0, m->w), clampf(cy - h / 2, 0, m->h),
                    clampf(cx + w / 2, 0, m->w), clampf(cy + h / 2, 0, m->h), cls,
                };
                cand_add(cand, n, &b);
            }
        }
    }
}

int yolo_decode_model(const struct yolo_model *m, const void *const *outs, float thr, float iou_thr,
                      const unsigned char *on, struct yolo_box *boxes, int max)
{
    struct yolo_box cand[MAX_CAND];
    int n = 0, k = 0;

    if (m->kind == YOLO_V5LITE)
        v5lite(m, outs[0], thr, on, cand, &n);
    else if (m->kind == YOLO_V3)
        v3(m, outs, thr, on, cand, &n);
    qsort(cand, n, sizeof(cand[0]), by_score);
    for (int i = 0; i < n && k < max; i++) {
        int keep = 1;

        for (int j = 0; j < k && keep; j++)     /* NMS внутри класса: человек и рюкзак на нём — обе рамки */
            if (boxes[j].cls == cand[i].cls && iou(&cand[i], &boxes[j]) >= iou_thr)
                keep = 0;
        if (keep)
            boxes[k++] = cand[i];
    }
    return k;
}

int yolo_decode(const float *out, float thr, float iou_thr, struct yolo_box *boxes, int max)
{
    struct yolo_model m;
    const void *outs[1] = { out };

    memset(&m, 0, sizeof(m));
    m.kind = YOLO_V5LITE;
    m.w = YOLO_W;
    m.h = YOLO_H;
    m.classes = 1;
    m.rows = YOLO_ROWS;
    m.nout = 1;
    m.out[0].fmt = YOLO_FP32;
    return yolo_decode_model(&m, outs, thr, iou_thr, NULL, boxes, max);
}
