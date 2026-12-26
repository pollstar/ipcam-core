/*
 * WebRTC для vrec (ROADMAP_SD 5.16): живое видео в браузере, тот же H.264, что в файлы и RTSP, без перекодирования.
 *
 * Только приём браузером (sendonly с камеры), только локальная сеть: ICE-lite с host-кандидатами (адреса
 * интерфейсов), без STUN/TURN. Один UDP-порт на все соединения. DTLS 1.2 (mbedTLS, vrec — сервер) → ключи SRTP
 * (libsrtp, AES128_CM_HMAC_SHA1_80). Звук (5.20) — G.711 A-law (PCMA) из PCM микрофона, если звук в vrec включён.
 *
 * Сигнализация (WHEP по сути): HTTP API (cgi-bin/api, POST /cgi-bin/api/webrtc?src=main) кладёт оффер браузера
 * в /tmp/webrtc/<id>.offer, vrec отвечает /tmp/webrtc/<id>.answer (см. webrtc.c). Закрыть: <сессия>.close.
 *
 * Порядок: webrtc_start() → webrtc_add() на каждый поток → webrtc_run(). push/need_idr/clients — из потоков кодеров.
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

/* port — UDP-порт медиа (ICE/DTLS/SRTP). 0 или -1 (порт занят, нет сертификата). */
int webrtc_start(int port);

/* name — имя потока в запросе (src=main, src=gun); hdr — SPS+PPS кодера в Annex-B. Возвращает id или -1. */
int webrtc_add(const char *name, const uint8_t *hdr, unsigned hdr_len);

/* Звук в новых сессиях (если браузер предлагает PCMA). До или после webrtc_run(). */
void webrtc_audio(int on);

/* PCM микрофона (моно, 16 бит, rate 16000 или 8000), pts — мкс метки первого отсчёта (часы PTS видео). */
void webrtc_push_audio(const int16_t *pcm, unsigned n, uint64_t pts_us, unsigned rate);

/* Запустить поток WebRTC. 0 или -1. */
int webrtc_run(void);

/* Кадр кодера (Annex-B, одним куском), pts — мкс от MPP. id < 0 — пропуск. Кадр не копируется и нужен только
 * на время вызова: поток кодера отдаёт его прямо из кольца кадров (ring.c). */
void webrtc_push(int id, const uint8_t *p, unsigned len, uint64_t pts_us, int key);

/* 1, если клиенту потока нужен ключевой кадр (новый клиент, PLI/FIR браузера, потеря пакетов); флаг сбрасывается. */
int webrtc_need_idr(int id);

/* Число подключённых клиентов потока (DTLS прошёл, идёт видео). */
int webrtc_clients(int id);

void webrtc_stop(void);

#endif /* FEAT_WEBRTC */

#endif
