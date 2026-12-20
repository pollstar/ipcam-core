/*
 * ring.c — кольцо кадров кодера конвейера (ROADMAP_SD 5.45): одна копия кадра из буфера кодера, потребители
 * (запись в файл с предзаписью; дальше — WebRTC и RTSP) только читают.
 *
 * Два кольца: байтовое под данные и кольцо описателей (смещение, длина, PTS, ключевой), описатель кадра seq —
 * в ячейке seq % nd. Кадр всегда лежит одним куском: не помещается до конца буфера — пишется с начала, остаток
 * до конца пустует до следующего круга. Живые кадры — номера [tail, head). Новый кадр вытесняет с хвоста те,
 * на чьи байты или чью ячейку описателя он ложится; читателей кольцо не ждёт: запись в файл не должна стоять
 * из-за медленного сетевого клиента.
 *
 * Потоки: писатель один. head и tail меняет только он, читатели из других потоков читают их атомарно.
 * Писатель сначала двигает tail, потом затирает байты и описатель, head двигает после записи — поэтому
 * читатель, у которого после работы с кадром всё ещё seq >= tail, читал целый кадр (ring_valid).
 * Кадры и описатели адресуются смещениями и номерами, но сама struct ring хранит указатели на свои два
 * буфера и отдаёт читателям указатель на кадр: для общей памяти (шаг 5) её ещё надо разложить одним блоком
 * (заголовок, описатели, данные) и отдавать смещения.
 */
#include <stdlib.h>
#include <string.h>

#include "ring.h"

struct desc {
    uint64_t pts;
    uint32_t off, len;
    int32_t key;
};

struct ring {
    uint8_t *buf;
    struct desc *d;
    unsigned cap, nd;
    unsigned wpos;                      /* конец последнего записанного кадра; писатель */
    int wait_key;                       /* кадр потерян: до ключевого кадры не принимаются; писатель */
    uint64_t head, tail;
};

static uint64_t load(const uint64_t *p)
{
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

static void store(uint64_t *p, uint64_t v)
{
    __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
}

struct ring *ring_create(unsigned bytes, unsigned frames)
{
    struct ring *r = calloc(1, sizeof(*r));

    if (!r || !bytes || !frames)
        goto fail;
    r->cap = bytes;
    r->nd = frames;
    r->buf = malloc(bytes);
    r->d = calloc(frames, sizeof(r->d[0]));
    if (!r->buf || !r->d)
        goto fail;
    return r;
fail:
    ring_free(r);
    return NULL;
}

void ring_free(struct ring *r)
{
    if (!r)
        return;
    free(r->buf);
    free(r->d);
    free(r);
}

unsigned ring_bytes(const struct ring *r)
{
    return r->cap;
}

unsigned ring_frames(const struct ring *r)
{
    return r->nd;
}

int ring_put(struct ring *r, const void *a, unsigned la, const void *b, unsigned lb, uint64_t pts, int key,
             struct ring_frame *out)
{
    uint64_t head = r->head, tail = r->tail;
    unsigned len = la + lb, off = r->wpos;
    struct desc *d;

    if (len > r->cap || len < la) {
        r->wait_key = 1;
        return -1;
    }
    if (r->wait_key && !key)
        return 1;
    r->wait_key = 0;

    if (len > r->cap - off) {           /* до конца не помещается: с начала, кадры в остатке уходят */
        while (tail < head && r->d[tail % r->nd].off >= off)
            tail++;
        off = 0;
    }
    /* Кадры прошлого круга лежат от wpos вверх по порядку, самый старый — первым. */
    while (tail < head && r->d[tail % r->nd].off >= off && r->d[tail % r->nd].off - off < len)
        tail++;
    if (head - tail >= r->nd)
        tail = head - r->nd + 1;
    if (tail != r->tail)
        store(&r->tail, tail);

    memcpy(r->buf + off, a, la);
    if (lb)
        memcpy(r->buf + off + la, b, lb);
    d = &r->d[head % r->nd];
    d->pts = pts;
    d->off = off;
    d->len = len;
    d->key = key;
    r->wpos = off + len;
    store(&r->head, head + 1);
    if (out) {
        out->seq = head;
        out->pts = pts;
        out->data = r->buf + off;
        out->len = len;
        out->key = key;
    }
    return 0;
}

uint64_t ring_head(const struct ring *r)
{
    return load(&r->head);
}

/* Описатель кадра seq, если кадр жив: читается копия, потом проверяется tail. */
static int desc_get(const struct ring *r, uint64_t seq, struct desc *d)
{
    if (seq >= load(&r->head))
        return 0;
    *d = r->d[seq % r->nd];
    if (seq < load(&r->tail))
        return -1;
    /* Описатель, прочитанный наполовину во время записи, отсеивает проверка tail; границы — на всякий случай:
     * по ним читатель пойдёт в память. */
    return d->len > r->cap || d->off > r->cap - d->len ? -1 : 1;
}

int ring_get(const struct ring *r, uint64_t seq, struct ring_frame *f)
{
    struct desc d;
    int ret = desc_get(r, seq, &d);

    if (ret != 1)
        return ret;
    f->seq = seq;
    f->pts = d.pts;
    f->data = r->buf + d.off;
    f->len = d.len;
    f->key = d.key;
    return 1;
}

int ring_valid(const struct ring *r, const struct ring_frame *f)
{
    return f->seq >= load(&r->tail);
}

uint64_t ring_seek(const struct ring *r, uint64_t pts_from, uint64_t seq_min)
{
    uint64_t seq = load(&r->head), oldest = RING_NONE;
    struct desc d;

    while (seq > seq_min && desc_get(r, seq - 1, &d) == 1) {    /* от новых к старым */
        seq--;
        if (!d.key)
            continue;
        if (d.pts <= pts_from)
            return seq;
        oldest = seq;
    }
    return oldest;
}
