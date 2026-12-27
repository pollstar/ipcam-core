/*
 * hal_npu.h — нейроускоритель: кадр → список найденных объектов.
 *
 * Ускорители и сети у плат разные, и модели не взаимозаменяемы:
 *
 *   V851SE: VeriSilicon (VIPLite, NBG), сети YOLO — выход разбирает yolo.c, его зовёт HAL платы.
 *   ST426:  собственный Fullhan (nna.ko, FH_NNA_*, свой формат .nbg), детектор не YOLO —
 *           свой разбор выхода.
 *
 * Поэтому HAL отдаёт ГОТОВЫЕ РАМКИ. За платформой: модель, подача кадра, разбор тензоров
 * (якоря, квантование), порог, подавление дублей (NMS), пересчёт в доли кадра без полей
 * letterbox. За общим кодом: частота прогонов, удержание рамок между прогонами, события,
 * зоны, фото, надписи.
 */
#ifndef IPCAM_HAL_NPU_H
#define IPCAM_HAL_NPU_H

#include <stddef.h>

struct pipe;

#define HAL_NPU_MAX_BOX   16
#define HAL_NPU_LABEL_LEN 16

/* Рамка в долях кадра конвейера, 0..1, обрезана по кадру: x0 < x1, y0 < y1. */
struct hal_npu_box {
    float x0, y0, x1, y1;
    float score;                        /* уверенность 0..1 */
    int cls;                            /* номер класса модели, 0..classes-1; имя — hal_npu_label */
};

struct hal_npu_result {
    struct hal_npu_box box[HAL_NPU_MAX_BOX];    /* по убыванию score */
    int n;
    float infer_ms, post_ms;            /* прогон сети и разбор выхода */
};

struct hal_npu_info {
    int w, h;                           /* вход модели, точек: только для показа, рамки уже в долях */
    int classes;
};

int hal_npu_init(const char *model_path);       /* 0 — модель загружена, -1 — ошибка */
void hal_npu_deinit(void);

/* Сведения о загруженной модели. 0 — есть, -1 — модель не загружена. */
int hal_npu_info(struct hal_npu_info *info);

/* Имя класса ("person", как в COCO; у безымянного — "classN"), buf — HAL_NPU_LABEL_LEN.
 * По этим же именам общий код собирает фильтр из npu_classes. */
const char *hal_npu_label(int cls, char *buf, size_t size);

/* Прогнать кадр с конвейера через сеть. Кадр берётся из VI самой платформой — так дешевле,
 * чем тащить его через общий код. thr — порог score 0..1. on — по байту на класс модели,
 * 0 — класс не нужен; NULL — нужны все. Фильтр применяется до отбора HAL_NPU_MAX_BOX рамок,
 * иначе лишние классы вытеснили бы нужные.
 * 1 — прогон был (рамок может быть и ноль), 0 — кадра не было, -1 — сбой.
 * При 0 и -1 в res рамок нет (n = 0). */
int hal_npu_run(struct pipe *p, float thr, const unsigned char *on, struct hal_npu_result *res);

#endif
