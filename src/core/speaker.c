/*
 * speaker.c — camera speaker: prompts, siren, sounds from files, voice from the browser.
 *
 * Output — only through hal/hal_audio.h (hal_ao_*): S16 mono 16 kHz, in 20 ms periods. What plays it is
 * the board's business: ALSA, a vendor layer, the second core. The amplifier is behind the HAL too: hal_ao_start turns it on, hal_ao_stop
 * off; the output is open only while something is playing, so that the speaker does not hiss when idle. Here — what to play,
 * digital volume, queue and interruption.
 *
 * What to play:
 *   siren            siren (wail 700–1600 Hz, period 1.6 s), duration sec (default 5 s, up to 120)
 *   chime            "ding-dong" (E6 + C6 with decay), ~2 s
 *   tone:<Hz>:<ms>   tone 100–8000 Hz, 50–10000 ms
 *   <name>           file: <SPK_SOUNDS>/<name>.wav, then .g711a there, then the board's stock prompts
 *                    (SPK_VOICE_DIRS in board.mk, <directory>/<name>.g711a), if it has them.
 *                    Name — [A-Za-z0-9_-], up to 40 characters. WAV: PCM 8/16 bit, A-law, mu-law, any rate and number of
 *                    channels (channels are mixed to mono, rate — by linear interpolation to 16 kHz: better 16 kHz from the start).
 *                    .g711a — raw A-law 8 kHz mono.
 * repeat — how many times to play (1–10, pause 0.4 s), vol — volume of this playback instead of spk_volume.
 *
 * Volume: spk_volume 0..100 — digital, 100 = 0 dB, step 0.4 dB (50 = −20 dB), 0 — silence; on top it is
 * limited by spk_max. The board keeps the hardware volume constant (hal_ao_volume is not called from here).
 * Siren and chime are generated with a peak of −3 dBFS.
 *
 * Commands — the file /tmp/vrec.spk (written by cgi-bin/api via a temporary file and mv), key=value lines:
 *   play=<what> [sec=N] [vol=N] [repeat=N]  a new playback interrupts the current one (with a 20 ms smooth fade)
 *   stop=1                                  stop
 *   volume=N, max=N, on=0|1                 spk_volume, spk_max, spk on the fly
 * The thread checks the file every 50 ms (during playback — every 20 ms period) and deletes it.
 * State — /tmp/vrec.spk.json: settings, what is playing, counter, last error.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/ipcam.h"
#include "hal/hal_audio.h"

#define SPK_CMD "/tmp/vrec.spk"
#define SPK_STATE "/tmp/vrec.spk.json"
#ifndef SPK_SOUNDS                      /* own sounds; the board sets SPK_SOUNDS in board.mk */
#define SPK_SOUNDS "/media/custom/sounds"
#endif
#ifndef SPK_VOICE_TRIES                 /* stock board prompts: from SPK_VOICE_DIRS (mk/common.mk) */
#define SPK_VOICE_TRIES
#endif
#define RATE 16000
#define PERIOD 320                      /* samples: 20 ms */
#define FADE 320                        /* 20 ms: fade on interruption */
#define LEAD 2                          /* silent periods before the sound: the switch-on click does not coincide with the start */
#define TAIL 3                          /* silent periods at the end, before the output is turned off */
#define GAP_US 400000                   /* pause between repeats */
#define PEAK 0.708                      /* −3 dBFS for generators */

enum { SRC_NONE, SRC_SIREN, SRC_CHIME, SRC_TONE, SRC_FILE };
enum { F_PCM16 = 1, F_PCM8, F_ALAW, F_ULAW };

struct src {
    int kind;
    char name[48];
    double t, dur;                      /* generators: time from the start and duration, s */
    double ph, ph2, hz;
    /* file */
    char path[128];
    FILE *f;
    long data_off, data_len, left;      /* start and length of data, how many bytes are not read yet */
    int fmt, ch, rate, bps;             /* bps — bytes per sample of one channel */
    unsigned char buf[2048];
    unsigned bpos, blen;
    double frac;                        /* resampler: position between x0 and x1 */
    int x0, x1, eof;
};

static struct spk_cfg sc;
static double talk_gain_db;             /* current talk AGC gain (for the state) */
static pthread_t th;
static int th_on;
static volatile int th_stop;
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;

static struct {                         /* under mtx */
    int pending;                        /* 1 — play, 2 — stop */
    char what[48];
    int sec, vol, repeat;
} req;

static struct {                         /* under mtx */
    char playing[48];
    double since;
    unsigned long count, errors;
    char last[48], error[128];
} st;

/* ---------------------------------------------------------------- state */

static int st_dirty;                    /* the state file was not written; speaker thread only */

static void state_write(void)
{
    static double wr_log;
    FILE *f = fopen(SPK_STATE ".tmp", "w");
    struct json j;

    if (f) {
        pthread_mutex_lock(&mtx);
        json_open(&j, f);
        json_obj(&j, NULL);
        json_int(&j, "on", sc.on);
        json_int(&j, "volume", sc.volume);
        json_int(&j, "max", sc.max);
        json_int(&j, "talk_volume", sc.talk_volume);
        json_int(&j, "talk_agc", sc.talk_agc);
        json_num(&j, "talk_gain", talk_gain_db, 1);
        if (st.playing[0])
            json_str_kv(&j, "playing", st.playing);
        else
            json_null(&j, "playing");
        json_num(&j, "since", st.since, 2);
        json_uint(&j, "count", st.count);
        json_uint(&j, "errors", st.errors);
        json_str_kv(&j, "last", st.last);
        json_str_kv(&j, "error", st.error);
        json_num(&j, "updated", now_sec(), 2);
        json_end(&j);
        pthread_mutex_unlock(&mtx);
        fputc('\n', f);
        if (file_commit(f, SPK_STATE ".tmp", SPK_STATE) == 0) {
            st_dirty = 0;
            return;
        }
    }
    st_dirty = 1;                       /* the previous state is on disk: the thread will write again */
    if (msg_due(&wr_log, 10))
        msg("speaker: cannot write %s (through .tmp): %s", SPK_STATE, strerror(errno));
}

static void set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_error(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&mtx);
    va_start(ap, fmt);
    vsnprintf(st.error, sizeof(st.error), fmt, ap);
    va_end(ap);
    st.errors++;
    pthread_mutex_unlock(&mtx);
    msg("speaker: %s", st.error);
}

/* ---------------------------------------------------------------- commands */

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

int spk_play(const char *what, int sec, int vol, int repeat)
{
    pthread_mutex_lock(&mtx);
    req.pending = 1;
    snprintf(req.what, sizeof(req.what), "%s", what);
    req.sec = sec;
    req.vol = vol;
    req.repeat = repeat;
    pthread_mutex_unlock(&mtx);
    return th_on ? 0 : -1;
}

/* 1 — a command arrived that interrupts the current playback. */
static int spk_command(void)
{
    char b[512], *line, *save;
    FILE *f = fopen(SPK_CMD, "r");
    size_t n;
    int play = 0, stop = 0, sec = 0, vol = -1, repeat = 1, cfg_changed = 0;
    char what[48] = "";

    if (!f)
        return 0;
    n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    unlink(SPK_CMD);
    b[n] = 0;
    for (line = strtok_r(b, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *v = strchr(line, '=');

        if (!v)
            continue;
        *v++ = 0;
        if (!strcmp(line, "play")) {
            snprintf(what, sizeof(what), "%s", v);
            play = 1;
        } else if (!strcmp(line, "stop")) {
            stop = 1;
        } else if (!strcmp(line, "sec")) {
            sec = atoi(v);
        } else if (!strcmp(line, "vol")) {
            vol = clampi(atoi(v), 0, 100);
        } else if (!strcmp(line, "repeat")) {
            repeat = atoi(v);
        } else if (!strcmp(line, "volume")) {
            sc.volume = clampi(atoi(v), 0, 100);
            cfg_changed = 1;
        } else if (!strcmp(line, "talk_volume")) {
            sc.talk_volume = clampi(atoi(v), 0, 100);
            cfg_changed = 1;
        } else if (!strcmp(line, "talk_agc")) {
            sc.talk_agc = atoi(v) ? 1 : 0;
            cfg_changed = 1;
        } else if (!strcmp(line, "on")) {
            sc.on = atoi(v) ? 1 : 0;
            cfg_changed = 1;
        } else if (!strcmp(line, "max")) {
            sc.max = clampi(atoi(v), 0, 100);
            cfg_changed = 1;
        }
    }
    if (cfg_changed)
        msg("speaker: %s, volume %d, max %d, talk volume %d, talk AGC %s", sc.on ? "on" : "off", sc.volume, sc.max,
            sc.talk_volume, sc.talk_agc ? "on" : "off");
    if (cfg_changed && !sc.on && !stop) {      /* turned off — interrupt the current playback */
        stop = 1;
        play = 0;
    }
    if (play)
        spk_play(what, sec, vol, repeat);
    else if (stop) {
        pthread_mutex_lock(&mtx);
        req.pending = 2;
        pthread_mutex_unlock(&mtx);
    }
    if (cfg_changed && !play && !stop)
        state_write();
    return play || stop;
}

/* ---------------------------------------------------------------- sources */

static int alaw2lin(unsigned char a)
{
    int t, seg;

    a ^= 0x55;
    t = (a & 0x0f) << 4;
    seg = (a & 0x70) >> 4;
    if (seg == 0)
        t += 8;
    else if (seg == 1)
        t += 0x108;
    else
        t = (t + 0x108) << (seg - 1);
    return (a & 0x80) ? t : -t;
}

static int ulaw2lin(unsigned char u)
{
    int t;

    u = ~u;
    t = ((u & 0x0f) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (u & 0x80) ? (0x84 - t) : (t - 0x84);
}

static int rd_le(const unsigned char *p, int n)
{
    return n == 2 ? (int)(p[0] | p[1] << 8) : (int)(p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24);
}

/* WAV parsing: fmt and data. 0 — can be played. */
static int wav_open(struct src *s)
{
    unsigned char h[12], ch[8], fmt[16];
    long pos;
    int have_fmt = 0, tag = 0, bits = 0;

    if (fread(h, 1, 12, s->f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))
        return set_error("%s: not a WAV file", s->name), -1;
    for (;;) {
        unsigned len;

        if (fread(ch, 1, 8, s->f) != 8)
            return set_error("%s: no data chunk", s->name), -1;
        len = rd_le(ch + 4, 4);
        pos = ftell(s->f);
        if (!memcmp(ch, "fmt ", 4)) {
            if (len < 16 || fread(fmt, 1, 16, s->f) != 16)
                return set_error("%s: bad fmt chunk", s->name), -1;
            tag = rd_le(fmt, 2);
            s->ch = rd_le(fmt + 2, 2);
            s->rate = rd_le(fmt + 4, 4);
            bits = rd_le(fmt + 14, 2);
            if (tag == 0xfffe && len >= 40) {          /* WAVE_FORMAT_EXTENSIBLE: subtype — first 2 bytes of the GUID */
                unsigned char ext[24];

                if (fread(ext, 1, 24, s->f) == 24)
                    tag = rd_le(ext + 8, 2);
            }
            have_fmt = 1;
        } else if (!memcmp(ch, "data", 4)) {
            if (!have_fmt)
                return set_error("%s: data before fmt", s->name), -1;
            s->data_off = pos;
            s->data_len = len;
            break;
        }
        if (fseek(s->f, pos + len + (len & 1), SEEK_SET))
            return set_error("%s: truncated", s->name), -1;
    }
    if (tag == 1 && bits == 16)
        s->fmt = F_PCM16, s->bps = 2;
    else if (tag == 1 && bits == 8)
        s->fmt = F_PCM8, s->bps = 1;
    else if (tag == 6 && bits == 8)
        s->fmt = F_ALAW, s->bps = 1;
    else if (tag == 7 && bits == 8)
        s->fmt = F_ULAW, s->bps = 1;
    else
        return set_error("%s: WAV format %d, %d bit is not supported (need PCM 8/16 bit, A-law, mu-law)",
                         s->name, tag, bits), -1;
    if (s->ch < 1 || s->ch > 8 || s->rate < 4000 || s->rate > 96000)
        return set_error("%s: %d channels, %d Hz is not supported", s->name, s->ch, s->rate), -1;
    return 0;
}

/* Next sample of the file (channels mixed to mono); 0 — end. */
static int file_sample(struct src *s, int *out)
{
    int c, acc = 0;

    for (c = 0; c < s->ch; c++) {
        const unsigned char *p;
        int v;

        if (s->bpos + s->bps > s->blen) {         /* left — how many data bytes are not yet read from the file */
            size_t want = sizeof(s->buf);

            if ((long)want > s->left)
                want = s->left;
            s->blen = want ? fread(s->buf, 1, want, s->f) : 0;
            s->left -= s->blen;
            s->bpos = 0;
            if (s->blen < (unsigned)s->bps)
                return 0;
        }
        p = s->buf + s->bpos;
        s->bpos += s->bps;
        switch (s->fmt) {
        case F_PCM16: v = (int16_t)(p[0] | p[1] << 8); break;
        case F_PCM8:  v = ((int)p[0] - 128) << 8; break;
        case F_ALAW:  v = alaw2lin(p[0]); break;
        default:      v = ulaw2lin(p[0]); break;
        }
        acc += v;
    }
    *out = acc / s->ch;
    return 1;
}

static int file_rewind(struct src *s)
{
    if (fseek(s->f, s->data_off, SEEK_SET))
        return -1;
    s->left = s->data_len;
    s->bpos = s->blen = 0;
    s->frac = 0;
    s->eof = 0;
    if (!file_sample(s, &s->x0) || !file_sample(s, &s->x1))
        s->eof = 1;
    return 0;
}

static int name_ok(const char *n)
{
    size_t i, l = strlen(n);

    if (!l || l > 40)
        return 0;
    for (i = 0; i < l; i++)
        if (!isalnum((unsigned char)n[i]) && n[i] != '_' && n[i] != '-')
            return 0;
    return 1;
}

static int src_open(struct src *s, const char *what, int sec)
{
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", what);
    if (!strcmp(what, "siren")) {
        s->kind = SRC_SIREN;
        s->dur = sec > 0 ? (sec > 120 ? 120 : sec) : 5;
        return 0;
    }
    if (!strcmp(what, "chime")) {
        s->kind = SRC_CHIME;
        s->dur = 2.2;
        return 0;
    }
    if (!strncmp(what, "tone:", 5)) {
        int hz = 0, ms = 0;

        if (sscanf(what + 5, "%d:%d", &hz, &ms) != 2 || hz < 100 || hz > 8000 || ms < 50 || ms > 10000)
            return set_error("tone must be tone:<100..8000 Hz>:<50..10000 ms>"), -1;
        s->kind = SRC_TONE;
        s->hz = hz;
        s->dur = ms / 1000.0;
        return 0;
    }
    if (!name_ok(what))
        return set_error("bad sound name \"%.40s\" (need [A-Za-z0-9_-], up to 40)", what), -1;
    {
        static const char *const tries[][2] = {
            { SPK_SOUNDS, ".wav" }, { SPK_SOUNDS, ".g711a" }, SPK_VOICE_TRIES
        };
        unsigned i;

        for (i = 0; i < sizeof(tries) / sizeof(tries[0]); i++) {
            snprintf(s->path, sizeof(s->path), "%s/%s%s", tries[i][0], what, tries[i][1]);
            s->f = fopen(s->path, "rb");
            if (s->f)
                break;
        }
        if (!s->f)
            return set_error("no sound \"%s\" in %s or stock voices", what, SPK_SOUNDS), -1;
        s->kind = SRC_FILE;
        if (strstr(s->path, ".wav")) {
            if (wav_open(s)) {
                fclose(s->f);
                s->f = NULL;
                return -1;
            }
        } else {
            s->fmt = F_ALAW, s->bps = 1, s->ch = 1, s->rate = 8000, s->data_off = 0;   /* raw .g711a */
            fseek(s->f, 0, SEEK_END);
            s->data_len = ftell(s->f);
        }
        if (file_rewind(s)) {
            fclose(s->f);
            s->f = NULL;
            return set_error("%s: cannot read", s->path), -1;
        }
    }
    return 0;
}

static void src_close(struct src *s)
{
    if (s->f)
        fclose(s->f);
    s->f = NULL;
}

/* Smooth edge of the generator: 10 ms at the start and at the end. */
static double edge(double t, double dur)
{
    double e = 0.01;

    if (t < e)
        return t / e;
    if (dur - t < e)
        return (dur - t) / e > 0 ? (dur - t) / e : 0;
    return 1;
}

/* Fill n samples (float −1..1); return how many were filled, fewer than n — end of the source. */
static int src_fill(struct src *s, float *o, int n)
{
    int i;
    const double dt = 1.0 / RATE;

    for (i = 0; i < n; i++) {
        double t = s->t, v;

        switch (s->kind) {
        case SRC_SIREN: {
            /* wail: frequency by a sine 700..1600 Hz, period 1.6 s, starting from the bottom */
            double f = 1150 - 450 * cos(2 * M_PI * t / 1.6);

            if (t >= s->dur)
                return i;
            s->ph += 2 * M_PI * f * dt;
            v = PEAK * sin(s->ph) * edge(t, s->dur);
            break;
        }
        case SRC_CHIME: {
            /* "ding" E6 1319 Hz from 0 s, "dong" C6 1047 Hz from 0.55 s; second harmonic 25 %, exponential decay */
            double a = 0, b = 0;

            if (t >= s->dur)
                return i;
            a = exp(-t / 0.35) * (t < 0.005 ? t / 0.005 : 1);
            s->ph += 2 * M_PI * 1319 * dt;
            v = a * (sin(s->ph) + 0.25 * sin(2 * s->ph));
            if (t >= 0.55) {
                double t2 = t - 0.55;

                b = exp(-t2 / 0.6) * (t2 < 0.005 ? t2 / 0.005 : 1);
                s->ph2 += 2 * M_PI * 1047 * dt;
                v += b * (sin(s->ph2) + 0.25 * sin(2 * s->ph2));
            }
            v *= PEAK / 1.25 * edge(t, s->dur);
            break;
        }
        case SRC_TONE:
            if (t >= s->dur)
                return i;
            s->ph += 2 * M_PI * s->hz * dt;
            v = PEAK * sin(s->ph) * edge(t, s->dur);
            break;
        case SRC_FILE:
            if (s->eof)
                return i;
            v = (s->x0 + (s->x1 - s->x0) * s->frac) / 32768.0;
            s->frac += (double)s->rate / RATE;
            while (s->frac >= 1) {
                s->frac -= 1;
                s->x0 = s->x1;
                if (!file_sample(s, &s->x1)) {
                    s->eof = 1;
                    break;
                }
            }
            break;
        default:
            return i;
        }
        o[i] = v;
        s->t = t + dt;
    }
    return n;
}

/* ---------------------------------------------------------------- output */

static int out_on;

static int pcm_write(const int16_t *b, int n)
{
    if (hal_ao_send(b, (unsigned)n * sizeof(*b))) {
        set_error("audio output: write failed");
        return -1;
    }
    return 0;
}

static int pcm_silence(int periods)
{
    int16_t z[PERIOD] = { 0 };

    while (periods-- > 0)
        if (pcm_write(z, PERIOD))
            return -1;
    return 0;
}

static void out_close(void)
{
    if (!out_on)
        return;
    pcm_silence(TAIL);
    hal_ao_drain();
    hal_ao_stop();
    out_on = 0;
}

static int out_open(void)
{
    struct hal_audio_cfg c = { .rate = RATE, .channels = 1, .codec = HAL_ACODEC_PCM };

    if (hal_ao_start(&c)) {
        set_error("audio output: cannot start (S16 mono %d Hz)", RATE);
        return -1;
    }
    out_on = 1;
    if (pcm_silence(LEAD)) {
        hal_ao_stop();
        out_on = 0;
        return -1;
    }
    return 0;
}

static double vol_gain(int v)
{
    if (v > sc.max)
        v = sc.max;
    return v <= 0 ? 0 : pow(10, (v - 100) * 0.4 / 20);
}

/* ---------------------------------------------------------------- talk (intercom): voice from WebRTC */

/*
 * webrtc.c passes the RTP PCMA payload from the browser here (spk_talk). Here: A-law → 16 bit, 8 → 16 kHz
 * (linear), into a ring buffer. One speaks: while packets come from one session (TALK_HOLD), others are not heard.
 * Talk is more important than everything else: a prompt or siren is interrupted, play commands wait for the talk to end.
 * Voice counts as started when the packet peak is above TALK_GATE (a browser with the track off sends silence,
 * we do not turn on the amplifier for it), and as ended after TALK_END without voice.
 * Buffer against network jitter: playback starts when TALK_PREBUF is accumulated; emptied — silence and
 * accumulation again; more than TALK_MAX — quiet periods (pauses) are dropped, more than TALK_HARD — any: the delay does not
 * grow from opening the output, jitter and clock difference, and the start of a phrase is not eaten.
 * Talk volume — spk_talk_volume (not the spk_volume of prompts), before it AGC with a limiter (spk_talk_agc):
 * voice from the browser can be −30 or −5 dBFS at peaks, the speaker is small — an even loud level is needed.
 * Echo: if capture runs with AEC (audio_aec_on) — full duplex, the microphone is not muted.
 * Without AEC — half duplex: for the duration of the talk and TALK_TAIL after it the camera microphone audio is muted (audio_mute) —
 * in live audio and in the recording, otherwise the owner hears their own echo from the speaker.
 */
#define TALK_RING 16384                 /* 16 kHz samples: ~1 s */
#define TALK_GATE 300                   /* packet peak: ~−40 dBFS */
#define TALK_HOLD 1.0                   /* s: another session does not cut in */
#define TALK_END 1.5                    /* s without voice — end of the talk */
#define TALK_PREBUF (3 * PERIOD)        /* 60 ms */
#define TALK_MAX (8 * PERIOD)           /* 160 ms: more — drop pauses */
#define TALK_HARD (25 * PERIOD)         /* 500 ms: more — drop voice too */
#define TALK_TAIL_US 300000ULL
/* Talk AGC: voice from the browser is pulled to TALK_AGC_TARGET (RMS of a 20 ms period), no more than TALK_AGC_MAX;
 * below TALK_AGC_FLOOR (pause, noise) the gain does not grow; it is decreased fast (attack), increased slowly.
 * Limiter: peak after gain no higher than TALK_LIMIT — instantly, with a smooth return. */
#define TALK_AGC_TARGET -14.0           /* dBFS RMS: speech peaks around −3 */
#define TALK_AGC_MAX 18.0               /* dB */
#define TALK_AGC_MIN -6.0
#define TALK_AGC_FLOOR -50.0            /* dBFS RMS */
#define TALK_AGC_UP 6.0                 /* dB/s */
#define TALK_LIMIT 0.89                 /* −1 dBFS */          /* microphone muting after the talk: tail of the output buffer and of the room */

static struct {                         /* under mtx */
    int16_t ring[TALK_RING];
    unsigned head, fill;                /* head — where to read from */
    int who, prev;                      /* the talking session; last 8 kHz sample (for interpolation) */
    double last_pkt, last_voice;
    unsigned long pkts, dropped, dropped_quiet;
    int peak_max;                       /* largest packet peak since the last report (diagnostics) */
    unsigned long pkts_rep;             /* pkts at the moment of the last report */
    double t_rep;
    int talking;                        /* the thread is in talk(): what is dropped is counted, otherwise the buffer is just short */
} tk = { .who = -1 };

int spk_talk_ok(void)
{
    return th_on && sc.on;
}

void spk_talk(int who, const uint8_t *alaw, int n)
{
    double t = now_sec();
    int i, peak = 0;

    if (!th_on || !sc.on || n <= 0 || n > 1000)
        return;
    pthread_mutex_lock(&mtx);
    if (tk.who != who && tk.who >= 0 && t - tk.last_pkt < TALK_HOLD && t - tk.last_voice < TALK_END) {
        pthread_mutex_unlock(&mtx);
        return;
    }
    if (tk.who != who)
        tk.prev = 0;
    tk.who = who;
    tk.last_pkt = t;
    tk.pkts++;
    for (i = 0; i < n; i++) {
        int x = alaw2lin(alaw[i]), a = x < 0 ? -x : x;
        unsigned w;

        if (a > peak)
            peak = a;
        if (tk.fill + 2 > (tk.talking ? TALK_RING : TALK_MAX)) {    /* outside a talk (silence) — do not accumulate */
            tk.head = (tk.head + 2) % TALK_RING;
            tk.fill -= 2;
            if (tk.talking)
                tk.dropped += 2;
        }
        w = (tk.head + tk.fill) % TALK_RING;
        tk.ring[w] = (int16_t)((tk.prev + x) / 2);
        tk.ring[(w + 1) % TALK_RING] = (int16_t)x;
        tk.fill += 2;
        tk.prev = x;
    }
    if (peak > tk.peak_max)
        tk.peak_max = peak;
    if (peak > TALK_GATE)
        tk.last_voice = t;
    pthread_mutex_unlock(&mtx);
}

/* Every 2 s while voice packets arrive: how many and what peak — shows whether the voice gets through and is not below the threshold. */
static void talk_report(void)
{
    double t = now_sec();
    unsigned long n;
    int pk;

    pthread_mutex_lock(&mtx);
    if (t - tk.t_rep < 2) {
        pthread_mutex_unlock(&mtx);
        return;
    }
    n = tk.pkts - tk.pkts_rep;
    pk = tk.peak_max;
    tk.pkts_rep = tk.pkts;
    tk.peak_max = 0;
    tk.t_rep = t;
    pthread_mutex_unlock(&mtx);
    if (n)
        msg("speaker: voice in: %lu packets in 2 s, peak %.1f dBFS (talk starts above %.1f)", n,
            pk ? 20 * log10(pk / 32768.0) : -99.0, 20 * log10(TALK_GATE / 32768.0));
}

static int talk_pending(void)          /* voice has started, the buffer is still filling: check more often */
{
    return tk.who >= 0 && now_sec() - tk.last_voice < 0.3;
}

static int talk_wanted(void)
{
    int r;

    pthread_mutex_lock(&mtx);
    r = tk.who >= 0 && now_sec() - tk.last_voice < 0.3 && tk.fill >= TALK_PREBUF;
    pthread_mutex_unlock(&mtx);
    return r && sc.on;
}

static void talk(void)
{
    double agc_db = 0;
    int16_t ob[PERIOD];
    int i, run = 0, who;
    double g, t0 = now_sec();
    unsigned long long mute_from = (unsigned long long)(t0 * 1e6);
    int half = !audio_aec_on();         /* without AEC — half duplex: the microphone is muted, otherwise the owner hears an echo */
    unsigned long p0, d0, q0;

    pthread_mutex_lock(&mtx);
    who = tk.who;
    p0 = tk.pkts;
    d0 = tk.dropped;
    q0 = tk.dropped_quiet;
    snprintf(st.playing, sizeof(st.playing), "talk");
    tk.talking = 1;
    st.since = t0;
    st.error[0] = 0;
    pthread_mutex_unlock(&mtx);
    state_write();
    if (half)
        audio_mute(mute_from, ~0ULL);
    msg("speaker: talk from WebRTC session %d (%s)", who, half ? "half duplex: no AEC, camera mic muted" : "full duplex, AEC");
    if (out_open())
        goto done;
    while (!th_stop && sc.on) {
        int have;

        spk_command();                  /* volume and stop — at once; play will wait for the talk to end */
        talk_report();
        pthread_mutex_lock(&mtx);
        if (req.pending == 2) {
            req.pending = 0;
            tk.last_voice = 0;
        }
        if (now_sec() - tk.last_voice > TALK_END) {
            pthread_mutex_unlock(&mtx);
            break;
        }
        /* The delay has grown (opening the output, network jitter, clock difference): drop quiet periods — pauses between
         * words; voice — only if the delay is more than TALK_HARD. */
        while (tk.fill > TALK_MAX) {
            int q = 1;

            for (i = 0; i < PERIOD && q; i++)
                q = abs(tk.ring[(tk.head + i) % TALK_RING]) < TALK_GATE;
            if (!q && tk.fill <= TALK_HARD)
                break;
            tk.head = (tk.head + PERIOD) % TALK_RING;
            tk.fill -= PERIOD;
            tk.dropped += PERIOD;
            if (q)
                tk.dropped_quiet += PERIOD;
        }
        have = run ? tk.fill >= PERIOD : tk.fill >= TALK_PREBUF;
        if (have) {
            for (i = 0; i < PERIOD; i++) {
                ob[i] = tk.ring[tk.head];
                tk.head = (tk.head + 1) % TALK_RING;
            }
            tk.fill -= PERIOD;
        }
        pthread_mutex_unlock(&mtx);
        run = have;
        if (have) {
            double e = 0, pk = 0, rms_db, want, g0 = agc_db;

            for (i = 0; i < PERIOD; i++) {
                double x = ob[i] / 32768.0;

                e += x * x;
                if (fabs(x) > pk)
                    pk = fabs(x);
            }
            rms_db = 10 * log10(e / PERIOD + 1e-12);
            if (sc.talk_agc) {
                want = rms_db > TALK_AGC_FLOOR ? TALK_AGC_TARGET - rms_db : agc_db;   /* in a pause — hold */
                if (want > TALK_AGC_MAX)
                    want = TALK_AGC_MAX;
                if (want < TALK_AGC_MIN)
                    want = TALK_AGC_MIN;
                if (want < agc_db)
                    agc_db = want;                                   /* attack — at once */
                else if (want > agc_db)
                    agc_db = fmin(want, agc_db + TALK_AGC_UP * PERIOD / RATE);
                /* limiter: period peak after gain — no higher than TALK_LIMIT */
                if (pk > 0 && pk * pow(10, agc_db / 20) > TALK_LIMIT)
                    agc_db = 20 * log10(TALK_LIMIT / pk);
            } else {
                agc_db = 0;
            }
            talk_gain_db = agc_db;
            g = vol_gain(sc.talk_volume);
            for (i = 0; i < PERIOD; i++) {      /* gain smoothly across the period */
                double k = pow(10, (g0 + (agc_db - g0) * (i + 1) / PERIOD) / 20) * g, v = ob[i] * k;

                ob[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrint(v);
            }
        } else {
            memset(ob, 0, sizeof(ob));
        }
        if (pcm_write(ob, PERIOD))
            break;
    }
    out_close();
done:
    if (half)
        audio_mute(mute_from, (unsigned long long)(now_sec() * 1e6) + TALK_TAIL_US);
    pthread_mutex_lock(&mtx);
    st.playing[0] = 0;
    st.count++;
    snprintf(st.last, sizeof(st.last), "talk");
    tk.fill = 0;
    tk.head = 0;
    tk.talking = 0;
    p0 = tk.pkts - p0;
    d0 = tk.dropped - d0;
    q0 = tk.dropped_quiet - q0;
    pthread_mutex_unlock(&mtx);
    state_write();
    msg("speaker: talk ended after %.1f s, %lu packets, dropped %lu ms (%lu ms of pauses) to keep latency", now_sec() - t0,
        p0, d0 / 16, q0 / 16);
}

/* Play one job. 1 — interrupted by a new command (it is in req), 0 — played to the end, −1 — error. */
static int play(const char *what, int sec, int vol, int repeat)
{
    struct src s;
    float fb[PERIOD];
    int16_t ob[PERIOD];
    int r, n, i, rc = 0, fade = 0;
    double g, g_cur;

    if (src_open(&s, what, sec))
        return -1;
    if (repeat < 1)
        repeat = 1;
    if (repeat > 10)
        repeat = 10;
    pthread_mutex_lock(&mtx);
    snprintf(st.playing, sizeof(st.playing), "%s", what);
    st.since = now_sec();
    st.count++;
    snprintf(st.last, sizeof(st.last), "%s", what);
    st.error[0] = 0;
    pthread_mutex_unlock(&mtx);
    state_write();
    msg("speaker: play %s%s%s, volume %d", what, s.kind == SRC_FILE ? " from " : "",
        s.kind == SRC_FILE ? s.path : "", vol >= 0 ? vol : sc.volume);
    if (out_open()) {
        src_close(&s);
        rc = -1;
        goto done;
    }
    g_cur = vol_gain(vol >= 0 ? vol : sc.volume);
    for (r = 0; r < repeat && !fade; r++) {
        if (r) {
            if (s.kind == SRC_FILE)
                file_rewind(&s);
            else
                s.t = s.ph = s.ph2 = 0;
            pcm_silence(GAP_US / 20000);
        }
        for (;;) {
            n = src_fill(&s, fb, PERIOD);
            if (th_stop || spk_command() || (req.pending && !fade) || talk_wanted()) {
                if (!fade)
                    fade = FADE;
            }
            g = vol_gain(vol >= 0 ? vol : sc.volume);   /* volume on the fly — smoothly over a period */
            for (i = 0; i < n; i++) {
                double k = g_cur + (g - g_cur) * (i + 1) / n, v;

                if (fade) {
                    k *= (double)fade / FADE;
                    fade = fade > 1 ? fade - 1 : 1;
                }
                v = fb[i] * k * 32767;
                ob[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrint(v);
            }
            g_cur = g;
            if (fade)
                for (; i < PERIOD; i++)
                    ob[i] = 0;
            if (n && pcm_write(ob, fade ? PERIOD : n)) {
                rc = -1;
                break;
            }
            if (fade) {
                rc = 1;
                break;
            }
            if (n < PERIOD)
                break;
        }
        if (rc < 0)
            break;
    }
    src_close(&s);
    out_close();
done:
    pthread_mutex_lock(&mtx);
    st.playing[0] = 0;
    pthread_mutex_unlock(&mtx);
    state_write();
    msg("speaker: %s %s", what, rc > 0 ? "interrupted" : rc < 0 ? "failed" : "done");
    return rc;
}

static void *spk_thread(void *arg)
{
    state_write();
    while (!th_stop) {
        int pending, sec = 0, vol = -1, repeat = 1;
        char what[48];

        spk_command();
        talk_report();
        if (talk_wanted()) {
            talk();
            continue;
        }
        pthread_mutex_lock(&mtx);
        pending = req.pending;
        req.pending = 0;
        snprintf(what, sizeof(what), "%s", req.what);
        sec = req.sec, vol = req.vol, repeat = req.repeat;
        pthread_mutex_unlock(&mtx);
        if (pending == 1 && sc.on)
            play(what, sec, vol, repeat);
        else if (pending == 1)
            set_error("speaker is off (spk=0)");
        if (pending)
            state_write();
        if (st_dirty)
            state_write();
        usleep(talk_pending() ? 10000 : 50000);
    }
    return NULL;
}

int spk_start(const struct spk_cfg *c)
{
    sc = *c;
    unlink(SPK_CMD);
    hal_ao_stop();                      /* before the first start — "turn the amplifier off": it may have stayed on */
    th_stop = 0;
    if (pthread_create(&th, NULL, spk_thread, NULL)) {
        msg("speaker: cannot start thread");
        return -1;
    }
    th_on = 1;
    msg("speaker: %s, volume %d, max %d", sc.on ? "on" : "off", sc.volume, sc.max);
    return 0;
}

void spk_stop(void)
{
    if (!th_on)
        return;
    th_stop = 1;
    pthread_join(th, NULL);
    th_on = 0;
    unlink(SPK_STATE);
}
