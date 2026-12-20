/* ring.c — кольцо кадров кодера конвейера (ROADMAP_SD 5.45). Общий для C и C++ (rtsp.cpp). */
#ifndef VREC_RING_H
#define VREC_RING_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ring;

struct ring_frame {
    uint64_t seq;                       /* номер кадра: с 0, без пропусков */
    uint64_t pts;                       /* PTS кодера, мкс */
    const uint8_t *data;                /* кадр одним куском (Annex-B) */
    unsigned len;
    int key;
};

#define RING_NONE UINT64_MAX            /* ring_seek: подходящего ключевого кадра нет */

/* bytes — под данные, frames — описателей (столько кадров кольцо хранит самое большее). NULL — нет памяти. */
struct ring *ring_create(unsigned bytes, unsigned frames);
void ring_free(struct ring *r);
unsigned ring_bytes(const struct ring *r);
unsigned ring_frames(const struct ring *r);

/* Писатель (один поток — поток кодера). Кадр из двух кусков (b, lb — второй, может быть NULL, 0) копируется
 * в кольцо одним куском; самые старые кадры, на место которых он лёг, пропадают.
 *  0 — записан, *out (если не NULL) — он же в кольце;
 *  1 — пропущен: после потерянного кадра кольцо ждёт ключевого (кадры без опорных никому не нужны);
 * -1 — кадр больше кольца: потерян, кольцо ждёт ключевого. */
int ring_put(struct ring *r, const void *a, unsigned la, const void *b, unsigned lb, uint64_t pts, int key,
             struct ring_frame *out);

/* Читатели. У каждого свой номер следующего кадра; кольцо о читателях не знает и их не ждёт.
 * ring_get: 1 — кадр seq в *f; 0 — его ещё нет; -1 — уже затёрт (читателя обогнали: продолжать с ключевого,
 * ring_seek). Читатель из другого потока после работы с f->data проверяет ring_valid(): 0 — писатель за это
 * время затёр кадр, прочитанное выбросить. В потоке писателя кадр цел до следующего ring_put. */
uint64_t ring_head(const struct ring *r);       /* номер кадра, который будет записан следующим */
int ring_get(const struct ring *r, uint64_t seq, struct ring_frame *f);
int ring_valid(const struct ring *r, const struct ring_frame *f);

/* Откуда начинать: номер последнего ключевого кадра с PTS не позже pts_from; если такого нет — самого старого
 * ключевого. Кадры с номером меньше seq_min не рассматриваются. RING_NONE — ключевого кадра нет. */
uint64_t ring_seek(const struct ring *r, uint64_t pts_from, uint64_t seq_min);

#ifdef __cplusplus
}
#endif

#endif
