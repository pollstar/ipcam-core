/*
 * audio.c — звук с микрофона (ROADMAP_SD 5.20): PCM от hal_ai_* → глушение, АРУ, уровень → кодер → RTSP, WebRTC,
 * файлы записи.
 *
 * Железо — только через hal/hal_audio.h: плата отдаёт кадры S16 моно с метками времени. Подавление эха, шума и
 * фильтр низких частот — её дело (aec, ans в struct hal_audio_cfg), остальное одинаково у всех плат и лежит здесь.
 * Кодер тоже здесь: AAC-LC — vo-aacenc (целочисленный, tools/build_aacenc.sh), G.711 A-law — свой.
 * aac — пакеты по 1024 отсчёта с заголовком ADTS: без переупаковки идут в MPEG-TS (stream_type 0x0F) и файл .aac.
 * g711a — PCMA, только 8 кГц. В WebRTC звук уходит из PCM, от кодека не зависит.
 *
 * Часы. Метки кадров — от тех же часов, что у видео (hal_audio.h), и в поток и файлы идут без пересчёта. У Fullhan
 * это не CLOCK_MONOTONIC, а окна глушения заданы в нём, поэтому сдвиг часов меряется по приходу кадров (clock_track).
 *
 * Запись в файлы (audio_record=1, только aac и .ts): последние RING_SEC_MIN с и не меньше, чем может понадобиться
 * файлу события (vrec_preroll_sec), пакеты лежат в кольцевом буфере. Файл (mux.c) после каждого кадра видео забирает
 * из буфера всё не позже PTS этого кадра (audio_rec_drain), у каждого файла свой курсор. Включение и выключение на
 * ходу действует с нового файла: состав потоков в PMT файла не меняется.
 *
 * Уровень — в /tmp/vrec.level (JSON, 4 раза в секунду, через временный файл): RMS и пик за последние 250 мс
 * в dBFS, обрезанные отсчёты за всё время. Настройки на ходу — строки "ключ=значение" в /tmp/vrec.audio
 * (mic_gain, audio_record, audio_live, agc и agc_*): поток проверяет файл 4 раза в секунду, применяет и удаляет.
 *
 * Глушение (audio_mute): щелчок соленоида IR-cut громче голоса, а без AEC глушится и разговор через динамик. Отсчёты
 * окна обнуляются с линейным спадом и подъёмом по MUTE_RAMP_US до уровня, кодера и WebRTC.
 *
 * АРУ (agc=1): своя, цифровая, после глушения. На кадр: уровень входа (RMS) → нужное усиление = agc_target −
 * max(уровень, agc_noise_floor), в пределах −12…agc_max_gain дБ; убавляется сразу, прибавляется не быстрее
 * agc_speed дБ/с; ограничитель — пик кадра после усиления не выше −1 dBFS. Усиление меняется плавно по кадру.
 * Обрезанные отсчёты считаются на входе (до АРУ): это перегрузка АЦП, её лечит mic_gain.
 *
 * audio_dump=<файл> — проверка: все пакеты подряд в файл.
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
/* Включение входа даёт щелчок до 0 dBFS: у V851SE в первые ~0.1 с, у ST426 в первом кадре. Кадры первых
 * START_SKIP_US от первой метки никуда не идут. */
#define START_SKIP_US 250000ULL
#define LEVEL_FILE "/tmp/vrec.level"
#define AUDIO_CMD "/tmp/vrec.audio"
#define LEVEL_PERIOD 0.25               /* с: окно уровня и период файла уровня */
#define MUTE_RAMP_US 10000ULL           /* плавный спад и подъём громкости вокруг окна глушения */
#define RING_SEC_MIN 16                 /* буфер записи, с: не меньше; больше — под предзапись */
#define RING_SEC_MAX 60
#define RING_MAX 776                    /* байт на пакет: кадр AAC моно до 768 + ADTS 7 */
#define AAC_FRAME 1024                  /* отсчётов в пакете AAC */
/* Задержка кодера: на столько отсчётов декодированный звук отстаёт от входного (мерит tests/audio_test.c). Метка
 * пакета сдвигается на неё назад, иначе звук отставал бы от картинки. */
#define AAC_DELAY 1600
#define PCM_MAX 2048                    /* отсчётов за раз; кадр HAL длиннее режется на части */

/* Кольцевой буфер звука для записи. seq пакета — номер с 1; слот — seq % slots. */
static struct {
    pthread_mutex_t mtx;
    uint8_t (*data)[RING_MAX];
    unsigned *len;
    unsigned long long *pts;
    unsigned slots;
    unsigned long long seq;             /* последний положенный */
} ring = { .mtx = PTHREAD_MUTEX_INITIALIZER };

static struct audio_cfg ac;
static int ai_on, th_on;
static volatile int th_stop;
static pthread_t th;
static FILE *dump;

/* Кодер AAC. Всё, кроме создания и удаления, — только поток звука. */
static struct {
    VO_AUDIO_CODECAPI api;
    VO_HANDLE h;
    int16_t in[AAC_FRAME];
    unsigned fill;
    unsigned long long pts;             /* метка первого отсчёта в in */
} aac;

/* АРУ: текущее усиление, дБ (только поток звука; для статуса — под mtx в st.agc_db). */
static double agc_db;

/* Часы кадров минус CLOCK_MONOTONIC, мкс (только поток звука). */
static long long clk_off;
static int clk_ok;

/* Окно глушения, мкс CLOCK_MONOTONIC; 0, 0 — нет. Под mtx. */
static unsigned long long mute_from, mute_to;
static unsigned long muted_frames;

/* Для /tmp/vrec.json, лога и /tmp/vrec.level, под mtx. */
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    const char *state;                  /* off, starting, running, error */
    int mic_gain;                       /* сейчас */
    unsigned long packets, frames, skipped, send_err;   /* send_err — сбои захвата и кодера */
    unsigned long long bytes, clipped;
    unsigned long long pts0, pts;       /* метка первого и последнего пакета, мкс */
    double t0;                          /* now_sec() первого пакета */
    double rms_db, peak_db;             /* последнее окно LEVEL_PERIOD, после АРУ */
    double agc_db;                      /* усиление АРУ сейчас */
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

/* Метка пакета звука рядом с меткой видео: так видно, от одних ли они часов. */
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

/* /tmp/vrec.audio: "mic_gain=N" — применить и удалить. */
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

/* ---------- обработка PCM ---------- */

/*
 * Сдвиг часов кадров от CLOCK_MONOTONIC. Кадр не может прийти раньше, чем записан его последний отсчёт, а опоздать
 * может на сколько угодно, поэтому верен самый большой сдвиг. Он медленно убывает (1 мс/с): так виден и уход часов.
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

/* Обнулить отсчёты кадра, попавшие в окно глушения (с рампами). 1 — кадр задет. */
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
        (to < ~0ULL - MUTE_RAMP_US && t0 > to + MUTE_RAMP_US))     /* to = ~0: окно открыто, без переполнения */
        return 0;
    for (i = 0; i < ns; i++) {
        unsigned long long g;           /* усиление ×MUTE_RAMP_US: 0 в окне, рампа по краям */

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

/* АРУ на кадр: s — после глушения; rms_in, peak_in — уровень входа кадра (dBFS). */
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
    if (want > agc_db) {                /* прибавлять медленно */
        double up = ac.agc_speed * dt;

        agc_db = want - agc_db > up ? agc_db + up : want;
    } else {
        agc_db = want;                  /* убавлять сразу */
    }
    if (peak_in > -120 && peak_in + agc_db > -1)    /* ограничитель */
        agc_db = -1 - peak_in;
    if (from + peak_in > -1 && peak_in > -120)      /* и начало кадра не выше −1 dBFS */
        from = agc_db;
    g0 = pow(10, from / 20);
    g1 = pow(10, agc_db / 20);
    for (i = 0; i < ns; i++) {
        double g = g0 + (g1 - g0) * i / ns, v = s[i] * g;

        s[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
    }
}

/* ---------- кодер ---------- */

static uint8_t alaw(int v)
{
    int seg = 0, mask = 0xD5, m;

    v >>= 4;                            /* у A-law 12 бит со знаком */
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
    if (bps > ac.rate * 6) {            /* предел AAC-LC моно: 6 бит на отсчёт; больше кодер молча меняет на своё */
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

/* Готовый пакет — всем получателям. */
static void packet(const uint8_t *p, unsigned len, unsigned long long pts)
{
    static double last_log;
    unsigned long n;

    if (ac.live)
        rtsp_push_audio(p, len, pts);
    if (ring.data && len <= RING_MAX) {     /* запись: в буфер всегда, файл решает сам (audio_rec_on) */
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

/* ---------- поток звука ---------- */

struct level { double sum; unsigned long n; int peak; };

static void level_add(struct level *l, const int16_t *s, unsigned ns, unsigned long *clip)
{
    int64_t sum = 0;                    /* целые: на плате с soft-float double на каждый отсчёт дорог */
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

/* Один кадр после пропуска начала. */
static void frame(int16_t *s, unsigned ns, unsigned long long pts, struct level *win)
{
    struct level in = { 0 };
    unsigned long clip = 0;
    int muted = mute_apply(s, ns, pts - (unsigned long long)clk_off, ac.rate);

    level_add(&in, s, ns, &clip);
    agc_frame(s, ns, to_db(sqrt(in.sum / ns)), to_db(in.peak), (double)ns / ac.rate);
    level_add(win, s, ns, NULL);
    if (ac.live)
        webrtc_push_audio(s, ns, pts, ac.rate);     /* PCMA для браузера (5.20) */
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
                usleep(50000);          /* сбой может вернуться сразу: не крутить процессор */
            }
            if (!lost && now_sec() - ok_t > 5) {
                msg("audio: no sound from the microphone for 5 s");
                set_state("error");
                first = 0;              /* вернётся — снова с пропуском щелчка */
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
        hal_ai_stop();                  /* вход мог остаться включённым с прошлого запуска */
        return 0;
    }
    ac.record = ac.record && ac.codec == AUDIO_AAC;
    if (ac.codec == AUDIO_AAC) {
        if (aac_open()) {
            msg("audio: AAC encoder does not take %d Hz, %d kbit/s", ac.rate, ac.kbps);
            goto fail;
        }
        if (!ring.data)                 /* от ~200 КБ; нужен и при audio_record=0: его включают на ходу */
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

/* Плата вычитает эхо динамика (5.21): разговор можно вести в полном дуплексе, без глушения микрофона. */
int audio_aec_on(void)
{
    return ai_on && ac.aec;
}

int audio_rec_on(void)
{
    return ring.data && ac.record && th_on;
}

/* Звук для файла m: пакеты после m->aseq с меткой не позже upto_pts. Копируются под замком пачками,
 * пишутся без него: запись на карту может стоять, а поток пакетов ждать не должен. */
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
        if (m->aseq > ring.seq)         /* буфер начат заново (перезапуск звука) */
            m->aseq = 0;
        if (ring.seq > ring.slots && m->aseq < ring.seq - ring.slots)
            m->aseq = ring.seq - ring.slots;  /* отстал больше буфера: самые старые затёрты */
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
