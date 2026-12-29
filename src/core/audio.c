/*
 * audio.c — sound from the microphone (ROADMAP_SD 5.20): PCM from hal_ai_* → muting, AGC, level → encoder → RTSP, WebRTC,
 * recording files.
 *
 * Hardware — only through hal/hal_audio.h: the board gives S16 mono frames with timestamps. Echo and noise cancellation and
 * the low-pass filter are its business (aec, ans in struct hal_audio_cfg), the rest is the same on all boards and lives here.
 * The encoder is here too: AAC-LC is vo-aacenc (fixed-point, tools/build_aacenc.sh), G.711 A-law is own.
 * aac — packets of 1024 samples with an ADTS header: go into MPEG-TS (stream_type 0x0F) and an .aac file without repacking.
 * g711a — PCMA, 8 kHz only. Sound goes to WebRTC from PCM and does not depend on the codec.
 *
 * Clocks. Frame timestamps are from the same clock as video (hal_audio.h) and go into the stream and files without conversion. On Fullhan
 * that is not CLOCK_MONOTONIC, while mute windows are set in it, so the clock offset is measured from frame arrival (clock_track).
 *
 * Recording to files (audio_record=1, aac and .ts only): the last RING_SEC_MIN s, and no less than an event
 * file may need (vrec_preroll_sec), packets are kept in a ring buffer. After each video frame a file (mux.c) takes
 * from the buffer everything no later than the PTS of that frame (audio_rec_drain), each file has its own cursor. Turning on and off on
 * the fly takes effect from a new file: the set of streams in a file's PMT does not change.
 *
 * The level is in /tmp/vrec.level (JSON, 4 times a second, via a temporary file): RMS and peak over the last 250 ms
 * in dBFS, clipped samples for all time. On-the-fly settings are "key=value" lines in /tmp/vrec.audio
 * (mic_gain, audio_record, audio_live, agc and agc_*): the thread checks the file 4 times a second, applies and deletes it.
 *
 * Muting (audio_mute): the click of the IR-cut solenoid is louder than a voice, and without AEC the talk through the speaker is muted too. Window
 * samples are zeroed with a linear fall and rise over MUTE_RAMP_US before the level, the encoder and WebRTC.
 *
 * AGC (agc=1): own, digital, after muting. Per frame: input level (RMS) → required gain = agc_target −
 * max(level, agc_noise_floor), within −12…agc_max_gain dB; decreased at once, increased no faster than
 * agc_speed dB/s; the limiter keeps the frame peak after gain no higher than −1 dBFS. Gain changes smoothly across the frame.
 * Clipped samples are counted at the input (before AGC): that is ADC overload, cured by mic_gain.
 *
 * audio_dump=<file> — a check: all packets one after another into a file.
 */
#define LOG_TAG "audio"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vo-aacenc/cmnMemory.h>
#include <vo-aacenc/voAAC.h>

#include "core/ipcam.h"
#include "hal/hal_audio.h"
#include "rtsp.h"
#include "webrtc.h"

#define MIC_GAIN_MAX 31
/* Turning the input on gives a click up to 0 dBFS: on V851SE in the first ~0.1 s, on ST426 in the first frame. Frames of the first
 * START_SKIP_US from the first timestamp go nowhere. */
#define START_SKIP_US 250000ULL
#define LEVEL_FILE "/tmp/vrec.level"
#define AUDIO_CMD "/tmp/vrec.audio"
#define LEVEL_PERIOD 0.25               /* s: level window and level file period */
#define MUTE_RAMP_US 10000ULL           /* smooth volume fall and rise around the mute window */
#define RING_SEC_MIN 16                 /* recording buffer, s: no less than this; more for pre-recording */
#define RING_SEC_MAX 60
#define RING_MAX 776                    /* bytes per packet: mono AAC frame up to 768 + ADTS 7 */
#define AAC_FRAME 1024                  /* samples in an AAC packet */
/* Encoder delay: decoded sound lags the input by this many samples (measured by tests/audio_test.c). The packet
 * timestamp is shifted back by it, otherwise sound would lag the picture. */
#define AAC_DELAY 1600
#define PCM_MAX 2048                    /* samples at a time; a longer HAL frame is cut into parts */

/* Ring buffer of audio for recording. A packet's seq is its number starting from 1; slot — seq % slots. */
static struct {
    pthread_mutex_t mtx;
    uint8_t (*data)[RING_MAX];
    unsigned *len;
    unsigned long long *pts;
    unsigned slots;
    unsigned long long seq;             /* last one put in */
} ring = { .mtx = PTHREAD_MUTEX_INITIALIZER };

static struct audio_cfg ac;
static int ai_on, th_on;
static volatile int th_stop;
static pthread_t th;
static FILE *dump;

/* AAC encoder. Everything except creation and deletion is for the audio thread only. */
static struct {
    VO_AUDIO_CODECAPI api;
    VO_HANDLE h;
    int16_t in[AAC_FRAME];
    unsigned fill;
    unsigned long long pts;             /* timestamp of the first sample in in */
} aac;

/* AGC: current gain, dB (audio thread only; for status — under mtx in st.agc_db). */
static double agc_db;

/* Frame clock minus CLOCK_MONOTONIC, us (audio thread only). */
static long long clk_off;
static int clk_ok;

/* Mute window, us CLOCK_MONOTONIC; 0, 0 — none. Under mtx. */
static unsigned long long mute_from, mute_to;
static unsigned long muted_frames;

/* For /tmp/vrec.json, the log and /tmp/vrec.level, under mtx. */
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    const char *state;                  /* off, starting, running, error */
    int mic_gain;                       /* now */
    unsigned long packets, frames, skipped, send_err;   /* send_err — capture and encoder failures */
    unsigned long long bytes, clipped;
    unsigned long long pts0, pts;       /* timestamp of the first and last packet, us */
    double t0;                          /* now_sec() of the first packet */
    double rms_db, peak_db;             /* last LEVEL_PERIOD window, after AGC */
    double agc_db;                      /* AGC gain now */
} st = { .state = "off", .rms_db = -120, .peak_db = -120 };

int audio_codec_parse(const char *s)
{
    return !strcmp(s, "off") ? AUDIO_OFF : !strcmp(s, "aac") ? AUDIO_AAC : !strcmp(s, "g711a") ? AUDIO_G711A : -1;
}

static void set_state(const char *s)
{
    pthread_mutex_lock(&mtx);
    st.state = s;
    pthread_mutex_unlock(&mtx);
}

static void count_err(void)
{
    pthread_mutex_lock(&mtx);
    st.send_err++;
    pthread_mutex_unlock(&mtx);
}

/* Audio packet timestamp next to the video timestamp: this shows whether they are from the same clock. */
static void log_pts(const char *what, unsigned long long pts)
{
    unsigned long long v = vrec_video_pts();

    msg("audio: %s pts %llu us, last video pts %llu us (audio - video %+lld ms)", what, pts, v,
        v ? (long long)(pts - v) / 1000 : 0LL);
}

static int mic_gain(int v)
{
    if (hal_ai_gain(v))
        return -1;
    pthread_mutex_lock(&mtx);
    st.mic_gain = v;
    pthread_mutex_unlock(&mtx);
    return 0;
}

/* /tmp/vrec.audio: "mic_gain=N" — apply and delete. */
static void audio_command(void)
{
    char line[64];
    FILE *f = fopen(AUDIO_CMD, "r");

    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        int v;

        if (sscanf(line, "audio_record=%d", &v) == 1 && (v == 0 || v == 1)) {
            if (v && ac.codec != AUDIO_AAC)
                msg("audio: audio_record needs audio=aac (MPEG-TS), ignored");
            else if (v != ac.record)
                msg("audio: audio_record -> %d (from the next file)", v);
            ac.record = v && ac.codec == AUDIO_AAC;
        } else if (sscanf(line, "agc=%d", &v) == 1 && (v == 0 || v == 1)) {
            if (v != ac.agc)
                msg("audio: agc -> %d", v);
            ac.agc = v;
        } else if (sscanf(line, "agc_target=%d", &v) == 1 && v >= -40 && v <= -3) {
            ac.agc_target = v;
        } else if (sscanf(line, "agc_max_gain=%d", &v) == 1 && v >= 0 && v <= 30) {
            ac.agc_max_gain = v;
        } else if (sscanf(line, "agc_speed=%d", &v) == 1 && v >= 1 && v <= 30) {
            ac.agc_speed = v;
        } else if (sscanf(line, "agc_noise_floor=%d", &v) == 1 && v >= -80 && v <= -20) {
            ac.agc_noise_floor = v;
        } else if (sscanf(line, "audio_live=%d", &v) == 1 && (v == 0 || v == 1)) {
            if (v != ac.live)
                msg("audio: audio_live -> %d", v);
            ac.live = v;
        } else if (sscanf(line, "mic_gain=%d", &v) == 1) {
            if (v < 0 || v > MIC_GAIN_MAX)
                msg("audio: mic_gain %d out of 0..%d", v, MIC_GAIN_MAX);
            else if (mic_gain(v))
                msg("audio: mic_gain %d failed", v);
            else
                msg("audio: mic_gain -> %d", v);
        }
    }
    fclose(f);
    unlink(AUDIO_CMD);
}

static void level_write(void)
{
    FILE *f = fopen(LEVEL_FILE ".tmp", "w");
    struct json j;

    if (!f)
        return;
    pthread_mutex_lock(&mtx);
    json_open(&j, f);
    json_obj(&j, NULL);
    json_num(&j, "t", now_sec(), 2);
    json_num(&j, "rms", st.rms_db, 1);
    json_num(&j, "peak", st.peak_db, 1);
    json_uint(&j, "clipped", st.clipped);
    json_int(&j, "mic_gain", st.mic_gain);
    json_int(&j, "agc", ac.agc);
    json_num(&j, "agc_gain", st.agc_db, 1);
    json_end(&j);
    pthread_mutex_unlock(&mtx);
    fputc('\n', f);
    file_commit(f, LEVEL_FILE ".tmp", LEVEL_FILE);
}

static double to_db(double v)
{
    return v > 0 ? 20 * log10(v / 32768.0) : -120;
}

/* ---------- PCM processing ---------- */

/*
 * Offset of the frame clock from CLOCK_MONOTONIC. A frame cannot arrive before its last sample is recorded, but it can
 * be late by any amount, so the largest offset is the right one. It slowly decreases (1 ms/s): this way clock drift shows too.
 */
static void clock_track(unsigned long long pts, unsigned ns, unsigned rate)
{
    long long dur = (long long)ns * 1000000 / rate, off = (long long)pts + dur - (long long)(now_sec() * 1e6);

    clk_off -= dur / 1000;
    if (!clk_ok || off > clk_off)
        clk_off = off;
    clk_ok = 1;
}

void audio_mute(unsigned long long from_us, unsigned long long to_us)
{
    pthread_mutex_lock(&mtx);
    mute_from = from_us;
    mute_to = to_us;
    pthread_mutex_unlock(&mtx);
}

/* Zero the frame samples that fall into the mute window (with ramps). 1 — the frame is affected. */
static int mute_apply(int16_t *s, unsigned ns, unsigned long long t0, unsigned rate)
{
    unsigned long long from, to, t;
    unsigned i;
    int hit = 0;

    pthread_mutex_lock(&mtx);
    from = mute_from;
    to = mute_to;
    pthread_mutex_unlock(&mtx);
    if (!to || !s || t0 + (unsigned long long)ns * 1000000 / rate + MUTE_RAMP_US < from ||
        (to < ~0ULL - MUTE_RAMP_US && t0 > to + MUTE_RAMP_US))     /* to = ~0: the window is open, without overflow */
        return 0;
    for (i = 0; i < ns; i++) {
        unsigned long long g;           /* gain ×MUTE_RAMP_US: 0 inside the window, ramp at the edges */

        t = t0 + (unsigned long long)i * 1000000 / rate;
        if (t >= from && t <= to)
            g = 0;
        else if (t < from)
            g = from - t >= MUTE_RAMP_US ? MUTE_RAMP_US : from - t;
        else
            g = t - to >= MUTE_RAMP_US ? MUTE_RAMP_US : t - to;
        if (g < MUTE_RAMP_US) {
            s[i] = (int16_t)((long long)s[i] * (long long)g / (long long)MUTE_RAMP_US);
            hit = 1;
        }
    }
    return hit;
}

/* AGC per frame: s — after muting; rms_in, peak_in — input level of the frame (dBFS). */
static void agc_frame(int16_t *s, unsigned ns, double rms_in, double peak_in, double dt)
{
    double want, from = agc_db, g0, g1;
    unsigned i;

    if (!ac.agc) {
        agc_db = 0;
        return;
    }
    want = ac.agc_target - (rms_in > ac.agc_noise_floor ? rms_in : ac.agc_noise_floor);
    if (want > ac.agc_max_gain)
        want = ac.agc_max_gain;
    if (want < -12)
        want = -12;
    if (want > agc_db) {                /* increase slowly */
        double up = ac.agc_speed * dt;

        agc_db = want - agc_db > up ? agc_db + up : want;
    } else {
        agc_db = want;                  /* decrease at once */
    }
    if (peak_in > -120 && peak_in + agc_db > -1)    /* limiter */
        agc_db = -1 - peak_in;
    if (from + peak_in > -1 && peak_in > -120)      /* and the start of the frame no higher than −1 dBFS */
        from = agc_db;
    g0 = pow(10, from / 20);
    g1 = pow(10, agc_db / 20);
    for (i = 0; i < ns; i++) {
        double g = g0 + (g1 - g0) * i / ns, v = s[i] * g;

        s[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
    }
}

/* ---------- encoder ---------- */

static uint8_t alaw(int v)
{
    int seg = 0, mask = 0xD5, m;

    v >>= 4;                            /* A-law has 12 bits with sign */
    if (v < 0) {
        mask = 0x55;
        v = -v - 1;
    }
    for (m = v >> 4; m; m >>= 1)
        seg++;
    return (uint8_t)((seg << 4 | ((seg > 1 ? v >> (seg - 1) : v) & 0x0F)) ^ mask);
}

static int aac_open(void)
{
    static VO_MEM_OPERATOR mem;
    VO_CODEC_INIT_USERDATA ud = { .memflag = VO_IMF_USERMEMOPERATOR, .memData = &mem };
    AACENC_PARAM p = { 0 };
    int bps = ac.kbps * 1000;

    mem.Alloc = cmnMemAlloc;
    mem.Copy = cmnMemCopy;
    mem.Free = cmnMemFree;
    mem.Set = cmnMemSet;
    mem.Check = cmnMemCheck;
    if (bps > ac.rate * 6) {            /* AAC-LC mono limit: 6 bits per sample; anything above the encoder silently replaces with its own */
        bps = ac.rate * 6;
        msg("audio: AAC at %d Hz is limited to %d kbit/s", ac.rate, bps / 1000);
    }
    voGetAACEncAPI(&aac.api);
    if (aac.api.Init(&aac.h, VO_AUDIO_CodingAAC, &ud) != VO_ERR_NONE) {
        aac.h = NULL;
        return -1;
    }
    p.sampleRate = ac.rate;
    p.bitRate = bps;
    p.nChannels = 1;
    p.adtsUsed = 1;
    aac.fill = 0;
    return aac.api.SetParam(aac.h, VO_PID_AAC_ENCPARAM, &p) == VO_ERR_NONE ? 0 : -1;
}

static void aac_close(void)
{
    if (aac.h)
        aac.api.Uninit(aac.h);
    aac.h = NULL;
}

/* A ready packet — to all consumers. */
static void packet(const uint8_t *p, unsigned len, unsigned long long pts)
{
    static double last_log;
    unsigned long n;

    if (ac.live)
        rtsp_push_audio(p, len, pts);
    if (ring.data && len <= RING_MAX) {     /* recording: always into the buffer, the file decides for itself (audio_rec_on) */
        unsigned k;

        pthread_mutex_lock(&ring.mtx);
        k = ++ring.seq % ring.slots;
        memcpy(ring.data[k], p, len);
        ring.len[k] = len;
        ring.pts[k] = pts;
        pthread_mutex_unlock(&ring.mtx);
    }
    if (dump && fwrite(p, 1, len, dump) != len) {
        msg("audio: dump write: %s, dump off", strerror(errno));
        fclose(dump);
        dump = NULL;
    }
    pthread_mutex_lock(&mtx);
    if (!st.packets) {
        st.pts0 = pts;
        st.t0 = last_log = now_sec();
    }
    n = ++st.packets;
    st.bytes += len;
    st.pts = pts;
    pthread_mutex_unlock(&mtx);
    if (n == 1)
        log_pts("first packet", pts);
    if (now_sec() - last_log >= 60) {
        double secs;

        last_log = now_sec();
        pthread_mutex_lock(&mtx);
        secs = last_log - st.t0;
        msg("audio: %lu packets, %.1f kbit/s, pts span %.3f s over %.3f s wall, level %.0f dBFS, peak %.0f, "
            "clipped %llu, errors %lu", n, st.bytes * 8 / secs / 1000, (st.pts - st.pts0) / 1e6, secs, st.rms_db,
            st.peak_db, st.clipped, st.send_err);
        pthread_mutex_unlock(&mtx);
        log_pts("now", pts);
    }
}

static void encode(const int16_t *s, unsigned ns, unsigned long long pts)
{
    uint8_t out[PCM_MAX];
    unsigned i;

    if (ac.codec == AUDIO_G711A) {
        for (i = 0; i < ns; i++)
            out[i] = alaw(s[i]);
        packet(out, ns, pts);
        return;
    }
    while (ns) {
        unsigned n = AAC_FRAME - aac.fill;

        if (n > ns)
            n = ns;
        if (!aac.fill)
            aac.pts = pts;
        memcpy(aac.in + aac.fill, s, n * sizeof(*s));
        aac.fill += n;
        s += n;
        ns -= n;
        pts += (unsigned long long)n * 1000000 / ac.rate;
        if (aac.fill == AAC_FRAME) {
            VO_CODECBUFFER in = { 0 }, o = { 0 };
            VO_AUDIO_OUTPUTINFO info;
            unsigned long long d = AAC_DELAY * 1000000ULL / ac.rate;

            aac.fill = 0;
            in.Buffer = (VO_PBYTE)aac.in;
            in.Length = sizeof(aac.in);
            o.Buffer = out;
            o.Length = sizeof(out);
            aac.api.SetInputData(aac.h, &in);
            if (aac.api.GetOutputData(aac.h, &o, &info) != VO_ERR_NONE || !o.Length)
                count_err();
            else
                packet(out, o.Length, aac.pts > d ? aac.pts - d : 0);
        }
    }
}

/* ---------- audio thread ---------- */

struct level { double sum; unsigned long n; int peak; };

static void level_add(struct level *l, const int16_t *s, unsigned ns, unsigned long *clip)
{
    int64_t sum = 0;                    /* integers: on a soft-float board a double per sample is expensive */
    unsigned i;

    for (i = 0; i < ns; i++) {
        int v = s[i] < 0 ? -s[i] : s[i];

        sum += v * v;
        if (v > l->peak)
            l->peak = v;
        if (clip && v >= 32767)
            (*clip)++;
    }
    l->sum += (double)sum;
    l->n += ns;
}

/* One frame after skipping the start. */
static void frame(int16_t *s, unsigned ns, unsigned long long pts, struct level *win)
{
    struct level in = { 0 };
    unsigned long clip = 0;
    int muted = mute_apply(s, ns, pts - (unsigned long long)clk_off, ac.rate);

    level_add(&in, s, ns, &clip);
    agc_frame(s, ns, to_db(sqrt(in.sum / ns)), to_db(in.peak), (double)ns / ac.rate);
    level_add(win, s, ns, NULL);
    if (ac.live)
        webrtc_push_audio(s, ns, pts, ac.rate);     /* PCMA for the browser (5.20) */
    encode(s, ns, pts);
    pthread_mutex_lock(&mtx);
    st.frames++;
    st.clipped += clip;
    muted_frames += muted;
    pthread_mutex_unlock(&mtx);
}

static void *audio_thread(void *arg)
{
    unsigned long long first = 0;
    struct level win = { 0 };
    double win_t0 = now_sec(), ok_t = win_t0;
    int16_t pcm[PCM_MAX];
    int lost = 0;

    (void)arg;
    while (!th_stop) {
        const void *data;
        unsigned len;
        uint64_t pts;
        int r = hal_ai_get(&data, &len, &pts, 200);

        if (r > 0) {
            const int16_t *s = data;
            unsigned ns = len / 2, n;

            ok_t = now_sec();
            clock_track(pts, ns, ac.rate);
            if (!first) {
                first = pts ? pts : 1;
                lost = 0;
                set_state("running");
            }
            for (; ns; ns -= n, s += n, pts += (uint64_t)n * 1000000 / ac.rate) {
                n = ns < PCM_MAX ? ns : PCM_MAX;
                if (pts < first + START_SKIP_US) {
                    pthread_mutex_lock(&mtx);
                    st.skipped++;
                    pthread_mutex_unlock(&mtx);
                    continue;
                }
                memcpy(pcm, s, n * sizeof(*pcm));
                frame(pcm, n, pts, &win);
            }
            hal_ai_release();
        } else {
            if (r < 0) {
                count_err();
                usleep(50000);          /* the failure may come back at once: do not spin the CPU */
            }
            if (!lost && now_sec() - ok_t > 5) {
                msg("audio: no sound from the microphone for 5 s");
                set_state("error");
                first = 0;              /* when it returns, skip the click again */
                aac.fill = 0;
                lost = 1;
            }
        }
        if (now_sec() - win_t0 >= LEVEL_PERIOD) {
            pthread_mutex_lock(&mtx);
            st.rms_db = win.n ? to_db(sqrt(win.sum / win.n)) : -120;
            st.peak_db = to_db(win.peak);
            st.agc_db = agc_db;
            pthread_mutex_unlock(&mtx);
            memset(&win, 0, sizeof(win));
            win_t0 = now_sec();
            level_write();
            audio_command();
        }
    }
    unlink(LEVEL_FILE);
    return NULL;
}

static void ring_open(void)
{
    int sec = vrec_preroll_sec() + 2;

    if (sec > RING_SEC_MAX)
        msg("audio: recording buffer is limited to %d s, an event file may start up to %d s back: "
            "the beginning of a long preroll will have no sound", RING_SEC_MAX, sec - 2);
    sec = sec < RING_SEC_MIN ? RING_SEC_MIN : sec > RING_SEC_MAX ? RING_SEC_MAX : sec;
    ring.slots = (unsigned)(sec * ac.rate / AAC_FRAME + 1);
    ring.data = calloc(ring.slots, RING_MAX);
    ring.len = calloc(ring.slots, sizeof(ring.len[0]));
    ring.pts = calloc(ring.slots, sizeof(ring.pts[0]));
    if (!ring.data || !ring.len || !ring.pts) {
        free(ring.data);
        free(ring.len);
        free(ring.pts);
        ring.data = NULL;
        msg("audio: no memory for the recording buffer, no sound in files");
    }
}

int audio_start(const struct audio_cfg *c)
{
    struct hal_audio_cfg h = { .channels = 1, .codec = HAL_ACODEC_PCM };

    ac = *c;
    unlink(AUDIO_CMD);
    if (ac.codec == AUDIO_OFF) {
        hal_ai_stop();                  /* the input may have stayed on since the previous run */
        return 0;
    }
    ac.record = ac.record && ac.codec == AUDIO_AAC;
    if (ac.codec == AUDIO_AAC) {
        if (aac_open()) {
            msg("audio: AAC encoder does not take %d Hz, %d kbit/s", ac.rate, ac.kbps);
            goto fail;
        }
        if (!ring.data)                 /* from ~200 KB; needed with audio_record=0 too: it can be turned on on the fly */
            ring_open();
    }
    if (ac.dump[0] && !(dump = fopen(ac.dump, "wb")))
        msg("audio: %s: %s, no dump", ac.dump, strerror(errno));

    h.rate = ac.rate;
    h.mic_gain = ac.mic_gain;
    h.aec = ac.aec;
    h.aec_delay = ac.aec_delay;
    h.ans = ac.ans;
    h.ans_mode = ac.ans_mode;
    if (hal_ai_start(&h)) {
        msg("audio: microphone does not start");
        goto fail;
    }
    ai_on = 1;
    pthread_mutex_lock(&mtx);
    st.mic_gain = ac.mic_gain;
    st.state = "starting";
    pthread_mutex_unlock(&mtx);
    clk_ok = 0;
    th_stop = 0;
    if (pthread_create(&th, NULL, audio_thread, NULL)) {
        msg("audio: pthread_create failed");
        goto fail;
    }
    th_on = 1;
    msg("audio: AGC %s (target %d dBFS, max %d dB, %d dB/s, noise floor %d dBFS)", ac.agc ? "on" : "off",
        ac.agc_target, ac.agc_max_gain, ac.agc_speed, ac.agc_noise_floor);
    msg("audio: %s, %d Hz mono, mic_gain %d, AEC %s, noise suppression %s, to files %s, live (RTSP, WebRTC) %s%s%s",
        ac.codec == AUDIO_AAC ? "AAC-LC ADTS" : "G.711 A-law", ac.rate, ac.mic_gain, ac.aec ? "on" : "off",
        ac.ans ? "on" : "off", ac.record ? "on" : "off", ac.live ? "on" : "off", dump ? ", dump to " : "",
        dump ? ac.dump : "");
    return 0;

fail:
    audio_stop();
    set_state("error");
    return -1;
}

void audio_stop(void)
{
    th_stop = 1;
    if (th_on) {
        pthread_join(th, NULL);
        th_on = 0;
    }
    if (ai_on) {
        hal_ai_stop();
        ai_on = 0;
    }
    aac_close();
    if (dump) {
        fclose(dump);
        dump = NULL;
    }
    unlink(LEVEL_FILE);
    set_state("off");
}

void audio_json(FILE *f)
{
    struct json j;

    pthread_mutex_lock(&mtx);
    json_open(&j, f);
    json_obj(&j, NULL);
    json_str_kv(&j, "state", st.state);
    json_str_kv(&j, "codec", ac.codec == AUDIO_AAC ? "aac" : ac.codec == AUDIO_G711A ? "g711a" : "off");
    json_int(&j, "rate", ac.rate);
    json_int(&j, "mic_gain", ac.codec == AUDIO_OFF ? ac.mic_gain : st.mic_gain);
    json_uint(&j, "packets", st.packets);
    json_uint(&j, "frames", st.frames);
    json_uint(&j, "skipped", st.skipped);
    json_uint(&j, "send_errors", st.send_err);
    json_uint(&j, "bytes", st.bytes);
    json_uint(&j, "clipped", st.clipped);
    json_num(&j, "rms", st.rms_db, 1);
    json_num(&j, "peak", st.peak_db, 1);
    json_int(&j, "record", ac.record);
    json_int(&j, "live", ac.live);
    json_uint(&j, "muted_frames", muted_frames);
    json_int(&j, "agc", ac.agc);
    json_num(&j, "agc_gain", st.agc_db, 1);
    json_int(&j, "agc_target", ac.agc_target);
    json_int(&j, "agc_max_gain", ac.agc_max_gain);
    json_int(&j, "agc_speed", ac.agc_speed);
    json_int(&j, "agc_noise_floor", ac.agc_noise_floor);
    json_end(&j);
    pthread_mutex_unlock(&mtx);
}

/* The board subtracts the speaker echo (5.21): talk can be full duplex, without muting the microphone. */
int audio_aec_on(void)
{
    return ai_on && ac.aec;
}

int audio_rec_on(void)
{
    return ring.data && ac.record && th_on;
}

/* Audio for file m: packets after m->aseq with a timestamp no later than upto_pts. They are copied under the lock in batches
 * and written without it: a write to the SD card may stall, and the packet stream must not wait. */
int audio_rec_drain(struct mux *m, uint64_t upto_pts)
{
    uint8_t buf[8][RING_MAX];
    unsigned len[8];
    unsigned long long pts[8];

    if (!ring.data)
        return 0;
    for (;;) {
        int n = 0, i;

        pthread_mutex_lock(&ring.mtx);
        if (m->aseq > ring.seq)         /* the buffer was started anew (audio restart) */
            m->aseq = 0;
        if (ring.seq > ring.slots && m->aseq < ring.seq - ring.slots)
            m->aseq = ring.seq - ring.slots;  /* lagged by more than the buffer: the oldest ones are overwritten */
        while (n < 8 && m->aseq < ring.seq && ring.pts[(m->aseq + 1) % ring.slots] <= upto_pts) {
            unsigned k = (m->aseq + 1) % ring.slots;

            memcpy(buf[n], ring.data[k], ring.len[k]);
            len[n] = ring.len[k];
            pts[n] = ring.pts[k];
            n++;
            m->aseq++;
        }
        pthread_mutex_unlock(&ring.mtx);
        for (i = 0; i < n; i++)
            if (mux_audio(m, buf[i], len[i], pts[i]))
                return -1;
        if (n < 8)
            return 0;
    }
}
