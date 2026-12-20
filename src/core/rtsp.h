/*
 * RTSP-сервер для vrec на live555 (ROADMAP_SD 5.4, 5.9): один сервер, по потоку H.264 на каждый
 * конвейер, rtsp://<ip>:<port>/<path>. live555 крутится в своём потоке и читает кадры из кольца кадров
 * конвейера (rtsp_ring), потоки кодеров сообщают о новом кадре через rtsp_frame(). Своей копии кадров у RTSP нет,
 * кроме одного кадра в работе.
 *
 * Звук (ROADMAP_SD 5.20): rtsp_audio() до rtsp_add() — у каждого потока появляется вторая подсессия с тем же
 * звуком (микрофон один), пакеты отдаёт поток звука через rtsp_push_audio().
 *
 * Порядок: rtsp_start() → [rtsp_audio()] → rtsp_add() на каждый поток → rtsp_run(). После rtsp_run() потоки не добавляются
 * (live555 однопоточный). rtsp_ring/rtsp_frame/need_idr/clients можно звать из разных потоков, каждый — со своим id.
 */
#ifndef VREC_RTSP_H
#define VREC_RTSP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RTSP_MAX_STREAMS 2

/* auth — "user:password" или NULL/"" (без авторизации). Возвращает 0 или -1 (порт занят и т.п.). */
int rtsp_start(int port, const char *auth);

/* hdr — SPS+PPS кодера в Annex-B (AW_MPI_VENC_GetH264SpsPpsInfo), нужен для SDP.
 * Возвращает id потока (0, 1, ...) или -1 (нет SPS/PPS, путь занят). */
int rtsp_add(const char *path, const uint8_t *hdr, unsigned hdr_len, unsigned kbps);

/* Звук во всех потоках, добавленных после этого вызова. codec: 1 — AAC-LC (пакеты с ADTS, как отдаёт AENC),
 * 2 — G.711 A-law; rate — Гц. 0 или -1. */
int rtsp_audio(int codec, unsigned rate);

/* Пакет кодера звука (AAC — с заголовком ADTS), pts — мкс от MPP (те же часы, что у видео). Во все потоки. */
void rtsp_push_audio(const uint8_t *p, unsigned len, uint64_t pts_us);

/* Число клиентов, слушающих звук (по всем потокам). */
int rtsp_audio_clients(void);

/* Запустить поток live555. 0 или -1. */
int rtsp_run(void);

/* Кольцо кадров конвейера (ring.c), из которого поток читает видео; NULL — убрать (перед ring_free: после
 * возврата поток live555 старое кольцо уже не трогает). Зовёт поток кодера. id < 0 — пропуск. */
struct ring;
void rtsp_ring(int id, struct ring *r);

/* В кольцо положен кадр с этим PTS (мкс от MPP): привязать время и разбудить поток live555. id < 0 — пропуск. */
void rtsp_frame(int id, uint64_t pts_us);

/* 1, если новому клиенту потока нужен ключевой кадр (флаг сбрасывается). */
int rtsp_need_idr(int id);

/* Число клиентов, которым сейчас идёт поток. */
int rtsp_clients(int id);

void rtsp_stop(void);

#ifdef __cplusplus
}
#endif

#endif
