/* ring.c — ring of encoder frames of a pipeline (ROADMAP_SD 5.45). Shared by C and C++ (rtsp.cpp). */
#ifndef VREC_RING_H
#define VREC_RING_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ring;

struct ring_frame {
    uint64_t seq;                       /* frame number: from 0, without gaps */
    uint64_t pts;                       /* encoder PTS, us */
    const uint8_t *data;                /* frame in one piece (Annex-B) */
    unsigned len;
    int key;
};

#define RING_NONE UINT64_MAX            /* ring_seek: there is no suitable keyframe */

/* bytes — for data, frames — descriptors (the ring keeps at most this many frames). NULL — no memory. */
struct ring *ring_create(unsigned bytes, unsigned frames);
void ring_free(struct ring *r);
unsigned ring_bytes(const struct ring *r);
unsigned ring_frames(const struct ring *r);

/* Writer (one thread — the encoder thread). A frame of two pieces (b, lb is the second, may be NULL, 0) is copied
 * into the ring as one piece; the oldest frames whose place it took disappear.
 *  0 — written, *out (if not NULL) is the same one in the ring;
 *  1 — skipped: after a lost frame the ring waits for a keyframe (frames without references are of no use to anyone);
 * -1 — the frame is larger than the ring: lost, the ring waits for a keyframe. */
int ring_put(struct ring *r, const void *a, unsigned la, const void *b, unsigned lb, uint64_t pts, int key,
             struct ring_frame *out);

/* Readers. Each has its own next frame number; the ring knows nothing about readers and does not wait for them.
 * ring_get: 1 — frame seq is in *f; 0 — it is not there yet; -1 — already overwritten (the reader was overtaken: continue from a keyframe,
 * ring_seek). A reader from another thread checks ring_valid() after working with f->data: 0 — in the meantime the writer
 * overwrote the frame, discard what was read. In the writer thread the frame is intact until the next ring_put. */
uint64_t ring_head(const struct ring *r);       /* number of the frame that will be written next */
int ring_get(const struct ring *r, uint64_t seq, struct ring_frame *f);
int ring_valid(const struct ring *r, const struct ring_frame *f);

/* Where to start from: the number of the last keyframe with PTS no later than pts_from; if there is none, of the oldest
 * keyframe. Frames with a number less than seq_min are not considered. RING_NONE — no keyframe. */
uint64_t ring_seek(const struct ring *r, uint64_t pts_from, uint64_t seq_min);

#ifdef __cplusplus
}
#endif

#endif
