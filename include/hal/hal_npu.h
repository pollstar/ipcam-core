/*
 * hal_npu.h — нейроускоритель: кадр → список найденных объектов.
 *
 * На обеих платах ускоритель от VeriSilicon и модель в формате NBG (V851SE — VIPLite,
 * ST426 — nna.ko плюс FH_NNA_*), так что разбор выхода сети (yolo.c: сетка, якоря, NMS,
 * классы COCO) остаётся общим. В HAL — загрузка модели, подача кадра и забор тензоров.
 */
#ifndef IPCAM_HAL_NPU_H
#define IPCAM_HAL_NPU_H

struct pipe;

#define HAL_NPU_MAX_OUT 8

struct hal_npu_out {                    /* выходные тензоры сети, как их отдал ускоритель */
    const void *data[HAL_NPU_MAX_OUT];
    unsigned len[HAL_NPU_MAX_OUT];
    int n;
    int quant_zero[HAL_NPU_MAX_OUT];    /* параметры квантования, если выход int8/uint8 */
    float quant_scale[HAL_NPU_MAX_OUT];
};

int hal_npu_init(const char *model_path);
void hal_npu_deinit(void);

/* Геометрия входа модели: общий код по ней масштабирует кадр и пересчитывает рамки. */
int hal_npu_input_size(int *w, int *h);

/* Прогнать кадр с конвейера через сеть. Кадр берётся из VI самой платформой — так дешевле,
 * чем тащить его через общий код. 1 — есть результат, 0 — кадра не было, -1 — сбой.
 * Выход живёт до следующего hal_npu_run. */
int hal_npu_run(struct pipe *p, struct hal_npu_out *out);

#endif
