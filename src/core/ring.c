/*
 * ring.c — ring of encoder frames of a pipeline (ROADMAP_SD 5.45): one copy of a frame from the encoder buffer, consumers
 * (file writing with pre-recording; further on — WebRTC and RTSP) only read.
 *
 * Two rings: a byte ring for data and a ring of descriptors (offset, length, PTS, keyframe), the descriptor of frame seq is
 * in cell seq % nd. A frame always lies in one piece: if it does not fit before the end of the buffer, it is written from the start, the rest
 * up to the end stays empty until the next lap. Live frames are numbers [tail, head). A new frame pushes out from the tail those
 * onto whose bytes or descriptor cell it lands; the ring does not wait for readers: file writing must not stall
 * because of a slow network client.
 *
 * Threads: there is one writer. Only it changes head and tail, readers from other threads read them atomically.
 * The writer first moves tail, then overwrites bytes and descriptor, and moves head after writing — so
 * a reader that after working with a frame still has seq >= tail read a whole frame (ring_valid).
 * Frames and descriptors are addressed by offsets and numbers, but struct ring itself keeps pointers to its two
 * buffers and gives readers a pointer to the frame: for shared memory (step 5) it still has to be laid out as one block
 * (header, descriptors, data) and hand out offsets.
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
    unsigned wpos;                      /* end of the last written frame; writer */
    int wait_key;                       /* a frame was lost: frames are not accepted until a keyframe; writer */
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

    if (len > r->cap - off) {           /* does not fit before the end: from the start, the frames in the remainder go */
        while (tail < head && r->d[tail % r->nd].off >= off)
            tail++;
        off = 0;
    }
    /* Frames of the previous lap lie from wpos upwards in order, the oldest first. */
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

/* Descriptor of frame seq, if the frame is alive: a copy is read, then tail is checked. */
static int desc_get(const struct ring *r, uint64_t seq, struct desc *d)
{
    if (seq >= load(&r->head))
        return 0;
    *d = r->d[seq % r->nd];
    if (seq < load(&r->tail))
        return -1;
    /* A descriptor half read during a write is filtered out by the tail check; the bounds are just in case:
     * the reader will go into memory by them. */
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

    while (seq > seq_min && desc_get(r, seq - 1, &d) == 1) {    /* from new to old */
        seq--;
        if (!d.key)
            continue;
        if (d.pts <= pts_from)
            return seq;
        oldest = seq;
    }
    return oldest;
}
