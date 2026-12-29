/*
 * audio_test.c — audio.c at work on a PC: instead of the microphone a fake hal_ai_* at real pace, with a clock that
 * runs 3.2 s ahead of CLOCK_MONOTONIC (as on Fullhan). Run — make check-audio, ~5 s per codec.
 *
 *   audio_test aac|g711a <packet file>
 *
 * Input: silence and a short 1 kHz tone at the start of every second; one mute window covers the third tone. Prints
 * JSON: with it and the decoded file tests/audio_check.py verifies timestamps, muting and recording.
 */
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/ipcam.h"
#include "hal/hal_audio.h"

#define CLK 3200000LL                   /* µs */
#define SEC 5

static int rate, on, gain = -1;
static unsigned long long base, n_frame, pts0, ptsn;
static unsigned pcm_frames, live, drained, drained_max;
static unsigned long long drained_last;

static unsigned long long mono(void) { return (unsigned long long)(now_sec() * 1e6); }

int hal_ai_start(const struct hal_audio_cfg *c)
{
    rate = c->rate;
    base = mono();
    on = 1;
    return 0;
}
void hal_ai_stop(void) { on = 0; }
int hal_ai_gain(int g) { gain = g; return 0; }
int hal_ai_get(const void **data, unsigned *len, uint64_t *pts, int timeout_ms)
{
    static int16_t b[320];
    unsigned long long at = n_frame * 320, end = base + (at + 320) * 1000000 / rate, t = mono();
    int i;

    if (t < end)
        usleep(end - t + rand() % 4000);        /* a frame arrives after its last sample and jitters a little */
    for (i = 0; i < 320; i++) {
        unsigned long long k = (at + i) % rate;

        b[i] = k < (unsigned)rate / 20 && at + i >= (unsigned)rate ? (int16_t)(8000 * sin(2 * M_PI * 1000 * k / rate)) : 0;
    }
    *data = b;
    *len = sizeof(b);
    *pts = base + CLK + at * 1000000 / rate;
    n_frame++;
    return 1;
}
void hal_ai_release(void) {}

void rtsp_push_audio(const uint8_t *p, unsigned len, uint64_t pts)
{
    if (!live++)
        pts0 = pts;
    ptsn = pts;
}
void webrtc_push_audio(const int16_t *s, unsigned n, uint64_t pts, unsigned r) { pcm_frames++; }
int vrec_preroll_sec(void) { return 0; }
unsigned long long vrec_video_pts(void) { return mono() + CLK; }
int mux_audio(struct mux *m, const uint8_t *p, unsigned len, uint64_t pts)
{
    if (pts <= drained_last)
        fprintf(stderr, "drain: pts goes back\n");
    drained_last = pts;
    drained++;
    if (len > drained_max)
        drained_max = len;
    return 0;
}

int main(int argc, char **argv)
{
    struct audio_cfg a = { .codec = audio_codec_parse(argv[1]), .kbps = 32, .mic_gain = 18, .record = 1, .live = 1 };
    struct mux m = { 0 };
    int i;

    a.rate = a.codec == AUDIO_AAC ? 16000 : 8000;
    snprintf(a.dump, sizeof(a.dump), "%s", argv[2]);
    if (audio_start(&a))
        return 1;
    audio_mute(base + 2900000, base + 3200000);     /* by CLOCK_MONOTONIC, like light.c */
    for (i = 0; i < SEC * 10; i++) {
        FILE *f;

        usleep(100000);
        if (i == 10 && (f = fopen("/tmp/vrec.audio", "w"))) {
            fputs("mic_gain=7\n", f);
            fclose(f);
        }
        if (audio_rec_drain(&m, mono() + CLK))
            return 1;
    }
    printf("{\"rate\":%d,\"pts0\":%lld,\"span\":%llu,\"packets\":%u,\"pcm\":%u,\"drained\":%u,\"drained_max\":%u,"
           "\"rec_on\":%d,\"gain\":%d,\"status\":", rate, (long long)(pts0 - base - CLK), ptsn - pts0, live, pcm_frames,
           drained, drained_max, audio_rec_on(), gain);
    audio_json(stdout);
    puts("}");
    audio_stop();
    return on;
}
