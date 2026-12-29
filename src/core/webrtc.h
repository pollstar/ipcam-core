/*
 * WebRTC for vrec (ROADMAP_SD 5.16): live video in the browser, the same H.264 as in files and RTSP, no transcoding.
 *
 * The browser only receives (camera is sendonly), local network only: ICE-lite with host candidates (interface
 * addresses), no STUN/TURN. One UDP port for all connections. DTLS 1.2 (mbedTLS, vrec is the server) → SRTP keys
 * (libsrtp, AES128_CM_HMAC_SHA1_80). Audio (5.20) — G.711 A-law (PCMA) from microphone PCM if audio is enabled in vrec.
 *
 * Signalling (essentially WHEP): the HTTP API (cgi-bin/api, POST /cgi-bin/api/webrtc?src=main) puts the browser offer
 * into /tmp/webrtc/<id>.offer, vrec replies in /tmp/webrtc/<id>.answer (see webrtc.c). To close: <session>.close.
 *
 * Order: webrtc_start() → webrtc_add() for each stream → webrtc_run(). push/need_idr/clients — from encoder threads.
 */
#ifndef VREC_WEBRTC_H
#define VREC_WEBRTC_H

#include <stdint.h>

#include "core/board.h"

#if !FEAT_WEBRTC
static inline int webrtc_start(int port) { (void)port; return -1; }
static inline int webrtc_add(const char *name, const uint8_t *hdr, unsigned len)
{ (void)name; (void)hdr; (void)len; return -1; }
static inline void webrtc_audio(int on) { (void)on; }
static inline void webrtc_push_audio(const int16_t *pcm, unsigned n, uint64_t pts, unsigned rate)
{ (void)pcm; (void)n; (void)pts; (void)rate; }
static inline int webrtc_run(void) { return -1; }
static inline void webrtc_push(int id, const uint8_t *p, unsigned len, uint64_t pts, int key)
{ (void)id; (void)p; (void)len; (void)pts; (void)key; }
static inline int webrtc_need_idr(int id) { (void)id; return 0; }
static inline int webrtc_clients(int id) { (void)id; return 0; }
static inline void webrtc_stop(void) {}
#else

#define WEBRTC_DIR "/tmp/webrtc"
#define WEBRTC_MAX_STREAMS 2

/* port — media UDP port (ICE/DTLS/SRTP). 0 or -1 (port busy, no certificate). */
int webrtc_start(int port);

/* name — stream name in the request (src=main, src=gun); hdr — encoder SPS+PPS in Annex-B. Returns id or -1. */
int webrtc_add(const char *name, const uint8_t *hdr, unsigned hdr_len);

/* Audio in new sessions (if the browser offers PCMA). Before or after webrtc_run(). */
void webrtc_audio(int on);

/* Microphone PCM (mono, 16 bit, rate 16000 or 8000), pts — timestamp of the first sample in µs (video PTS clock). */
void webrtc_push_audio(const int16_t *pcm, unsigned n, uint64_t pts_us, unsigned rate);

/* Start the WebRTC thread. 0 or -1. */
int webrtc_run(void);

/* Encoder frame (Annex-B, one piece), pts — µs from MPP. id < 0 — skipped. The frame is not copied and is needed only
 * for the duration of the call: the encoder thread passes it straight from the frame ring (ring.c). */
void webrtc_push(int id, const uint8_t *p, unsigned len, uint64_t pts_us, int key);

/* 1 if a stream client needs a keyframe (new client, browser PLI/FIR, packet loss); the flag is reset. */
int webrtc_need_idr(int id);

/* Number of connected clients of the stream (DTLS done, video flowing). */
int webrtc_clients(int id);

void webrtc_stop(void);

#endif /* FEAT_WEBRTC */

#endif
