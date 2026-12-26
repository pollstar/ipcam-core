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
struct json;

/* ---------- жизненный цикл подсистемы ---------- */

int hal_video_init(void);               /* до любого конвейера: MPP SYS, видеопамять */
void hal_video_deinit(void);

/* ---------- захват: сенсор + ISP ---------- */

int hal_vi_start(struct pipe *p);
void hal_vi_stop(struct pipe *p);

/* Поворот на 180° без остановки захвата. -1 — плата так не умеет или не вышло: картинка прежняя, поворот
 * применится перезапуском. */
int hal_vi_rotate(struct pipe *p, int rot180);

/* Профиль ISP: день/ночь/белый свет. Зовётся при старте и на ходу после смены режима подсветки.
 * Платформа без сменных профилей реализует это пустой функцией. */
void hal_isp_load_cfg(const struct pipe *p, int ir_mode);

/* ---------- кодер ---------- */

/*
 * Порядок: hal_vi_start → hal_venc_create → hal_venc_start → кадры → hal_venc_stop → hal_venc_destroy →
 * hal_vi_stop. Пуск отделён от создания, потому что кадры после него копятся, а забирает их поток, который
 * к этому моменту должен вот-вот начаться; остановка — потому что наложение снимают с кодера, который уже
 * не принимает кадры, но ещё жив. Каждая функция остановки безопасна и без своей пары: после неудачного
 * старта общий код зовёт их все.
 */
int hal_venc_create(struct pipe *p);    /* канал кодера и связь захвата с ним */
int hal_venc_start(struct pipe *p);     /* кадры пошли */
void hal_venc_stop(struct pipe *p);
void hal_venc_destroy(struct pipe *p);

/* SPS/PPS готового кодера (Annex-B): в заголовок файла, в RTSP и WebRTC. Зовётся после hal_venc_start; платформа,
 * которая узнаёт их только из первого ключевого кадра, ждёт его там же. Буфер принадлежит HAL и живёт до
 * hal_venc_destroy. -1 — заголовка (ещё) нет. */
int hal_venc_header(const struct pipe *p, const void **data, unsigned *len);

/* Один кадр из кодера. Блокирующий, с таймаутом; кадр состоит максимум из двух кусков
 * (кольцевой буфер мог завернуться), b == NULL — кусок один. SPS и PPS в кадр не входят, даже если кодер
 * шлёт их в потоке: перед ключевым кадром их ставит получатель, взяв у hal_venc_header.
 *   1  — кадр получен
 *   0  — таймаут, кадра нет (не ошибка)
 *  -1  — сбой кодера
 * Полученный кадр обязательно вернуть hal_venc_release. */
struct hal_frame {
    const void *a; unsigned la;
    const void *b; unsigned lb;
    uint64_t pts_us;                    /* часы платформы: у Allwinner — монотонные, у Fullhan — свои, с уходом */
    int key;                            /* ключевой кадр (IDR) */
    void *priv;                         /* HAL кладёт сюда своё; общий код не трогает */
};
int hal_venc_get(struct pipe *p, struct hal_frame *f, int timeout_ms);
void hal_venc_release(struct pipe *p, struct hal_frame *f);

int hal_venc_request_idr(struct pipe *p);           /* следующий кадр — ключевой */
int hal_venc_set_bitrate(struct pipe *p, int kbps); /* на ходу; -1 — платформа не умеет */

/* ---------- состояние ---------- */

/* Дописать в открытый объект /tmp/vrec.json свои ключи (json_obj, json_int, ...). Зовётся из любого потока. */
void hal_video_json(struct json *j);

/* ---------- снимок JPEG ---------- */

/* Свежий кадр конвейера в JPEG, как в видео: с поворотом, зумом и наложением. Зовёт только поток фото, пока
 * конвейер работает; потоку кодера не мешает.
 *   width — нужная ширина, 0 — полный кадр. HAL берёт ближайший размер, который умеет, не уже width; что
 *           получилось — в s->w, s->h.
 *   quality 1..100.
 * 0 — снимок готов, данные живут до hal_snap_release (вернуть обязательно, следующий снимок — после него);
 * -1 — не вышло, возвращать нечего. */
struct hal_snap {
    const void *data;
    unsigned len;
    int w, h;
};
int hal_snap_get(struct pipe *p, int width, int quality, struct hal_snap *s);
void hal_snap_release(struct pipe *p, struct hal_snap *s);

#endif
