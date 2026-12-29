/*
 * hal_audio.h — microphone and speaker.
 *
 * V851SE: ALSA on top of MPP (AI/AO), codecs and AEC/AGC/ANS from the SDK libraries.
 * ST426:  the codec is driven by the second core (ARC), requests to it go through /dev/rtxbus; no ALSA.
 *
 * Common code works with PCM frames: AAC and G.711 encoders, ring buffer, mixing into the file, mute
 * windows and AGC are in src/core/audio.c, the speaker prompt queue is in speaker.c.
 */
#ifndef IPCAM_HAL_AUDIO_H
#define IPCAM_HAL_AUDIO_H

#include <stdint.h>

enum { HAL_ACODEC_PCM, HAL_ACODEC_AAC, HAL_ACODEC_G711A };

struct hal_audio_cfg {
    int rate, channels;
    int codec;                          /* HAL_ACODEC_PCM: common code asks for nothing else, it has its own encoders */
    int kbps;                           /* for AAC */
    int mic_gain;                       /* 0..31, higher is louder; on V851SE these are dB, on ST426 ARC steps */
    int aec, agc, ans;                  /* 1 — enable if the platform can. audio.c does not request agc: it has its own AGC */
    int aec_delay, ans_mode;            /* AEC reference delay, ms; noise reduction strength 0..3 */
};

/* ---------- capture ---------- */

int hal_ai_start(const struct hal_audio_cfg *c);
void hal_ai_stop(void);                 /* may be called without start: "turn the input off if it was left on" */
int hal_ai_gain(int mic_gain);          /* gain on the fly, 0..31 */

/* Frame from the microphone, S16. 1 — there is a frame, 0 — none yet, -1 — failure. Data lives until the next call.
 * pts_us is the timestamp of the FIRST sample of the frame from the same clock as hal_frame.pts_us of video: sound
 * and picture are aligned by them. */
int hal_ai_get(const void **data, unsigned *len, uint64_t *pts_us, int timeout_ms);
void hal_ai_release(void);

/* ---------- playback ---------- */

/* The output is open only while there is sound: start turns the amplifier on, stop turns it off. Common code asks for
 * S16 mono 16 kHz. stop may be called without start — then it simply means "turn the amplifier off". */
int hal_ao_start(const struct hal_audio_cfg *c);
void hal_ao_stop(void);
int hal_ao_send(const void *data, unsigned len);    /* PCM to the speaker; blocks on a full buffer */
int hal_ao_volume(int percent);
int hal_ao_drain(void);                             /* wait for playback to finish */

#endif
