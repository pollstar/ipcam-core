/*
 * hal_audio.h — микрофон и динамик.
 *
 * V851SE: ALSA поверх MPP (AI/AO), кодеки и AEC/AGC/ANS — библиотеками SDK.
 * ST426:  кодек ведёт второе ядро (ARC), запросы к нему — через /dev/rtxbus; ALSA нет.
 *
 * Общий код работает с кадрами PCM и готовыми пакетами AAC/G.711; кольцевой буфер, подмешивание
 * в файл, окна глушения, очередь подсказок динамика — в src/core/.
 */
#ifndef IPCAM_HAL_AUDIO_H
#define IPCAM_HAL_AUDIO_H

#include <stdint.h>

enum { HAL_ACODEC_PCM, HAL_ACODEC_AAC, HAL_ACODEC_G711A };

struct hal_audio_cfg {
    int rate, channels;
    int codec;                          /* HAL_ACODEC_* — в каком виде отдавать кадры захвата */
    int kbps;                           /* для AAC */
    int mic_gain;
    int aec, agc, ans;                  /* 1 — включить, если платформа умеет */
};

/* ---------- захват ---------- */

int hal_ai_start(const struct hal_audio_cfg *c);
void hal_ai_stop(void);

/* Кадр с микрофона. 1 — кадр есть, 0 — пока нет, -1 — сбой. Данные живут до следующего вызова. */
int hal_ai_get(const void **data, unsigned *len, uint64_t *pts_us, int timeout_ms);
void hal_ai_release(void);

/* ---------- воспроизведение ---------- */

/* Вывод открыт только на время звука: start включает усилитель, stop выключает. Общий код просит
 * S16 моно 16 кГц. stop можно звать и без start — тогда это просто «усилитель выключить». */
int hal_ao_start(const struct hal_audio_cfg *c);
void hal_ao_stop(void);
int hal_ao_send(const void *data, unsigned len);    /* PCM на динамик; блокирует по заполнению */
int hal_ao_volume(int percent);
int hal_ao_drain(void);                             /* дождаться конца воспроизведения */

#endif
