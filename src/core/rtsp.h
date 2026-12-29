/*
 * RTSP server for vrec on live555 (ROADMAP_SD 5.4, 5.9): one server, an H.264 stream for each
 * pipeline, rtsp://<ip>:<port>/<path>. live555 runs in its own thread and reads frames from the pipeline
 * frame ring (rtsp_ring), encoder threads report a new frame via rtsp_frame(). RTSP has no copy of frames of its own,
 * except one frame in work.
 *
 * Audio (ROADMAP_SD 5.20): rtsp_audio() before rtsp_add() — each stream gets a second subsession with the same
 * audio (there is one microphone), packets are provided by the audio thread via rtsp_push_audio().
 *
 * Order: rtsp_start() → [rtsp_audio()] → rtsp_add() for each stream → rtsp_run(). After rtsp_run() no streams are added
 * (live555 is single-threaded). rtsp_ring/rtsp_frame/need_idr/clients may be called from different threads, each with its own id.
 */
#ifndef VREC_RTSP_H
#define VREC_RTSP_H

#include <stdint.h>

#include "core/board.h"

#if !FEAT_RTSP                          /* live555 is not in the build: there will be no thread, the calls do nothing */
struct ring;
static inline int rtsp_start(int port, const char *auth) { (void)port; (void)auth; return -1; }
static inline int rtsp_add(const char *path, const uint8_t *hdr, unsigned len, unsigned kbps)
{ (void)path; (void)hdr; (void)len; (void)kbps; return -1; }
static inline int rtsp_audio(int codec, unsigned rate) { (void)codec; (void)rate; return -1; }
static inline void rtsp_push_audio(const uint8_t *p, unsigned len, uint64_t pts) { (void)p; (void)len; (void)pts; }
static inline int rtsp_audio_clients(void) { return 0; }
static inline int rtsp_run(void) { return -1; }
static inline void rtsp_ring(int id, struct ring *r) { (void)id; (void)r; }
static inline void rtsp_frame(int id, uint64_t pts) { (void)id; (void)pts; }
static inline int rtsp_need_idr(int id) { (void)id; return 0; }
static inline int rtsp_clients(int id) { (void)id; return 0; }
static inline void rtsp_stop(void) {}
#else

#ifdef __cplusplus
extern "C" {
#endif

#define RTSP_MAX_STREAMS 2

/* auth — "user:password" or NULL/"" (no authorization). Returns 0 or -1 (port busy etc.). */
int rtsp_start(int port, const char *auth);

/* hdr — encoder SPS+PPS in Annex-B (hal_venc_header), needed for SDP.
 * Returns the stream id (0, 1, ...) or -1 (no SPS/PPS, path taken). */
int rtsp_add(const char *path, const uint8_t *hdr, unsigned hdr_len, unsigned kbps);

/* Audio in all streams added after this call. codec: 1 — AAC-LC (packets with ADTS, as AENC gives them),
 * 2 — G.711 A-law; rate — Hz. 0 or -1. */
int rtsp_audio(int codec, unsigned rate);

/* Audio encoder packet (AAC — with ADTS header), pts — us from MPP (same clock as video). To all streams. */
void rtsp_push_audio(const uint8_t *p, unsigned len, uint64_t pts_us);

/* Number of clients listening to audio (over all streams). */
int rtsp_audio_clients(void);

/* Start the live555 thread. 0 or -1. */
int rtsp_run(void);

/* Pipeline frame ring (ring.c) the stream reads video from; NULL — remove (before ring_free: after
 * return the live555 thread no longer touches the old ring). Called by the encoder thread. id < 0 — skip. */
struct ring;
void rtsp_ring(int id, struct ring *r);

/* A frame with this PTS (us from MPP) was put into the ring: anchor the time and wake the live555 thread. id < 0 — skip. */
void rtsp_frame(int id, uint64_t pts_us);

/* 1 if a new client of the stream needs a keyframe (the flag is cleared). */
int rtsp_need_idr(int id);

/* Number of clients currently receiving the stream. */
int rtsp_clients(int id);

void rtsp_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* FEAT_RTSP */

#endif
