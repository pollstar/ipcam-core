/*
 * Декодеры выходов YOLO для NPU (ROADMAP_SD 5.13, 5.37). Без зависимостей от VIPLite: описание входов и
 * выходов модели передаёт вызывающий (npu.c, vip_probe.c).
 *
 * Поддержаны два вида моделей NBG, вид определяется по выходам (yolo_model_detect):
 *
 * YOLO_V5LITE — стоковая v5lite_320_192_person_yuv.nb (YOLOv5-Lite, люди) и свои из npu-models (YOLOv5-Lite COCO).
 *   Вход NV12, кадр растянут. Выход: fp32 (сток) или uint8/int8 с квантованием [N][5 + nc] = x, y, w, h, obj, классы — сигмоиды (значения уже в 0..1).
 *   Порядок строк: страйд 8, 16, 32; внутри страйда — 3 якоря; внутри якоря — клетки построчно.
 *   Якоря стандартные YOLOv5. Проверено 2026-11-17 на тестовых картинках YOLOv5 (zidane, bus).
 *
 * YOLO_V3 — darknet yolov3 / yolov3-tiny (например, yolov3-tiny COCO из SDK MPP, sample_odet_demo):
 *   2 или 3 выхода [gw][gh][3 * (5 + nc)], по плоскостям: канал c, клетка y * gw + x; логиты (сигмоида и exp
 *   здесь). Тип — uint8/int8 с квантованием (scale, zero point) или fp32. Вход NV21, кадр вписан в квадрат
 *   с полями (letterbox): с NV12 и растяжением модель почти ничего не находит (проверено 2026-11-18).
 *   Якоря darknet: tiny (2 выхода) — 10,14 23,27 37,58 81,82 135,169 344,319; yolov3 (3 выхода) — стандартные.
 *   Меньшая сетка — большие якоря.
 */
#ifndef NPU_YOLO_H
#define NPU_YOLO_H

#include <stddef.h>

/* Стоковая модель людей: размеры по умолчанию (vip_probe -d). */
#define YOLO_W    320
#define YOLO_H    192
#define YOLO_ROWS 3780

#define YOLO_MAX_OUT 3
#define YOLO_MAX_CLASSES 80

enum { YOLO_V5LITE = 1, YOLO_V3 };
enum { YOLO_FP32, YOLO_U8, YOLO_I8 };      /* тип элементов выхода */

struct yolo_box {
    float score;            /* obj * класс */
    float x0, y0, x1, y1;   /* в пикселях входа модели, обрезаны по входу */
    int cls;                /* номер класса */
};

/* Тензор как его описывает VIPLite: sizes[0] меняется быстрее всех. */
struct yolo_io {
    int dims;
    unsigned sizes[4];
    int fmt;                /* YOLO_FP32, YOLO_U8, YOLO_I8; другое — модель не поддержана */
    float scale;            /* квантование (U8, I8): v = (q - zp) * scale */
    int zp;
};

struct yolo_model {
    int kind;               /* YOLO_V5LITE, YOLO_V3 */
    int w, h;               /* вход */
    int nv21;               /* вход NV21 (V, потом U), иначе NV12 */
    int letterbox;          /* кадр вписан в вход с полями, иначе растянут */
    int classes;
    int nout;
    struct yolo_io out[YOLO_MAX_OUT];
    int rows;               /* V5LITE: строк выхода */
    float anchors[YOLO_MAX_OUT][3][2];  /* V3: якоря выхода i, в пикселях входа */
};

/* По входам (Y и UV, uint8) и выходам модели: вид, формат входа, якоря. 0 — поддержана, иначе -1 и текст в err. */
int yolo_model_detect(struct yolo_model *m, const struct yolo_io *in, int nin, const struct yolo_io *out, int nout,
                      char *err, int elen);

/* Выходы outs[i] (данные модели как есть) → рамки score >= thr, только классов с on[cls] != 0 (on == NULL — все),
 * NMS внутри класса (IoU iou_thr). Пишет не больше max рамок в boxes по убыванию score, возвращает их число. */
int yolo_decode_model(const struct yolo_model *m, const void *const *outs, float thr, float iou_thr,
                      const unsigned char *on, struct yolo_box *boxes, int max);

#define YOLO_LABEL_LEN 16
/* Имя класса: COCO при 80 классах, "person" при одном, иначе "classN" в buf (YOLO_LABEL_LEN хватает). */
const char *yolo_label(const struct yolo_model *m, int cls, char *buf, size_t size);
/* Номер класса COCO по имени (person, car, dog, ...), -1 — нет такого. */
int yolo_coco_index(const char *name);

/* Стоковая модель людей: выход fp32 [YOLO_ROWS][6] (vip_probe -d). */
int yolo_decode(const float *out, float thr, float iou_thr, struct yolo_box *boxes, int max);

#endif
