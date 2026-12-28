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
 * letterbox. За общим кодом (src/core/npu.c): частота прогонов, удержание рамок между прогонами,
 * события, зоны, фото, надписи.
 *
 * Порядок: hal_npu_init → hal_npu_open каждого конвейера → { hal_npu_run → [hal_npu_frame] →
 * hal_npu_release } → hal_npu_close → hal_npu_deinit. Всё — из одного потока, конвейеры в это
 * время работают (после hal_venc_start, до hal_venc_stop).
 */
#ifndef IPCAM_HAL_NPU_H
#define IPCAM_HAL_NPU_H

#include <stddef.h>
#include <stdio.h>

struct pipe;

#define HAL_NPU_MAX_BOX   16
#define HAL_NPU_LABEL_LEN 16
#define HAL_NPU_MAX_CLASS 80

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
    int w, h;                           /* картинка сенсора в кадре прогона (hal_npu_frame), точек, чётные */
};

struct hal_npu_info {
    int w, h;                           /* вход модели, точек: только для показа, рамки уже в долях */
    int classes;                        /* не больше HAL_NPU_MAX_CLASS */
    const char *kind;                   /* вид сети для показа: "yolo", "v5lite", "ssd"; строка живёт всегда */
};

int hal_npu_init(const char *model_path);       /* 0 — модель загружена, -1 — ошибка */
void hal_npu_deinit(void);

/* Сведения о загруженной модели. 0 — есть, -1 — модель не загружена. */
int hal_npu_info(struct hal_npu_info *info);

/* Имя класса ("person", как в COCO; у безымянного — "classN"), buf — HAL_NPU_LABEL_LEN.
 * По этим же именам общий код собирает фильтр из npu_classes. */
const char *hal_npu_label(int cls, char *buf, size_t size);

/* Вход конвейера: завести и освободить. Освобождают и на ходу — когда конвейер останавливают, а сеть
 * продолжает работать с другим. hal_npu_close без open безвредна. 0 — готово, -1 — ошибка. */
int hal_npu_open(struct pipe *p);
void hal_npu_close(struct pipe *p);

/* Прогнать кадр с конвейера через сеть. Кадр берётся из VI самой платформой — так дешевле,
 * чем тащить его через общий код. Он должен быть свежим, а не дожидавшимся в очереди с прошлого
 * вызова: зовут несколько раз в секунду, реже, чем идут кадры. Ждать кадра — не дольше ~0.3 с. thr — порог score 0..1. on — по байту на класс модели,
 * 0 — класс не нужен; NULL — нужны все. Фильтр применяется до отбора HAL_NPU_MAX_BOX рамок,
 * иначе лишние классы вытеснили бы нужные.
 * 1 — прогон был (рамок может быть и ноль), 0 — кадра не было, -1 — сбой.
 * При 0 и -1 в res рамок нет (n = 0).
 * После 1 кадр прогона остаётся за вызывающим до hal_npu_release — звать её сразу, как он не нужен:
 * буферов у входа мало. */
int hal_npu_run(struct pipe *p, float thr, const unsigned char *on, struct hal_npu_result *res);

/* Записать кадр прогона в f: NV12 res->w x res->h (BT.709, 16..235), Y и UV подряд, без полей
 * letterbox. Рамки прогона относятся к нему же. Только между run и release. -1 — ошибка. */
int hal_npu_frame(struct pipe *p, FILE *f);
void hal_npu_release(struct pipe *p);

#endif
