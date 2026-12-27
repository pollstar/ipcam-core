/*
 * hal_npu.h — нейроускоритель: кадр → список найденных объектов.
 *
 * Ускорители разные: V851SE — VeriSilicon (VIPLite, NBG), ST426 — собственный Fullhan
 * (nna.ko, FH_NNA_*, свой формат .nbg). Модели не взаимозаменяемы, и yolo.c подходит только
 * сетям YOLO: у ST426 детектор другой, со своим разбором выхода.
 * В HAL — загрузка модели, подача кадра и забор тензоров.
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
