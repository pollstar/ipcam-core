/*
 * hal_video.h — видеотракт: сенсор → VI/ISP → энкодер → поток. Это единственное место, где общий
 * код касается MPP платформы; реализация — в <проект>/app/src/hal/.
 *
 * Модель, общая для Allwinner MPP (V851SE) и Fullhan MPP (FH8852): конвейер — это канал захвата,
 * связанный с каналом кодера. Общий код конвейером владеет (struct pipe), а создаёт и разбирает
 * его HAL. Из кодера общий код забирает готовые кадры (hal_venc_get/_release) и раздаёт их
 * в файлы, RTSP и WebRTC — эта часть платформы не касается.
 *
 * Все функции возвращают 0 при успехе и -1 при ошибке, кроме отмеченных особо.
 * Поточность: pipe_*, hal_vi_* и hal_venc_create зовёт главный поток; hal_venc_get/_release —
 * только поток кодера этого конвейера.
 */
#ifndef IPCAM_HAL_VIDEO_H
#define IPCAM_HAL_VIDEO_H

#include <stdint.h>

#include "core/board.h"

struct pipe;

/* ---------- жизненный цикл подсистемы ---------- */

int hal_video_init(void);               /* до любого конвейера: MPP SYS, видеопамять */
void hal_video_deinit(void);

/* ---------- захват: сенсор + ISP ---------- */

int hal_vi_start(struct pipe *p);
void hal_vi_stop(struct pipe *p);

/* Профиль ISP: день/ночь/белый свет. Зовётся при старте и на ходу после смены режима подсветки.
 * Платформа без сменных профилей реализует это пустой функцией. */
void hal_isp_load_cfg(const struct pipe *p, int ir_mode);

/* ---------- кодер ---------- */

int hal_venc_create(struct pipe *p);
void hal_venc_destroy(struct pipe *p);

/* SPS/PPS готового кодера: в заголовок файла и в RTSP. Буфер принадлежит HAL. */
int hal_venc_header(const struct pipe *p, const void **data, unsigned *len);

/* Один кадр из кодера. Блокирующий, с таймаутом; кадр состоит максимум из двух кусков
 * (кольцевой буфер мог завернуться), b == NULL — кусок один.
 *   1  — кадр получен
 *   0  — таймаут, кадра нет (не ошибка)
 *  -1  — сбой кодера
 * Полученный кадр обязательно вернуть hal_venc_release. */
struct hal_frame {
    const void *a; unsigned la;
    const void *b; unsigned lb;
    uint64_t pts_us;
    int key;                            /* ключевой кадр (IDR) */
    void *priv;                         /* HAL кладёт сюда своё; общий код не трогает */
};
int hal_venc_get(struct pipe *p, struct hal_frame *f, int timeout_ms);
void hal_venc_release(struct pipe *p, struct hal_frame *f);

int hal_venc_request_idr(struct pipe *p);           /* следующий кадр — ключевой */
int hal_venc_set_bitrate(struct pipe *p, int kbps); /* на ходу; -1 — платформа не умеет */

/* ---------- снимок JPEG ---------- */

/* Кадр с конвейера в JPEG. buf/len — буфер вызывающего; возвращает размер снимка или -1.
 * quality 1..100. full — полный кадр, минуя кроп зума (для миниатюр). */
int hal_snap_jpeg(struct pipe *p, void *buf, unsigned len, int quality, int full);

#endif
