/*
 * record.c — поток кодера конвейера (ROADMAP_SD 5.4): кадры из VENC → RTSP, WebRTC и файлы-сегменты на карте;
 * запись по событию с предзаписью (5.13, 5.15). Кадр копируется из буфера кодера один раз — в кольцо конвейера
 * (ring.c, 5.45) — и сразу возвращается кодеру; RTSP, WebRTC и файл читают его из кольца, предзапись —
 * последние event_pre с в нём.
 */
#define LOG_TAG "vrec"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_motion.h"
#include "hal/hal_video.h"
#include "ring.h"
#include "rtsp.h"
#include "webrtc.h"

/* ---------- файлы ---------- */

/* Часы выставлены (ntpd или HTTP Date, start.sh). RTC нет: до этого time() идёт с 1970. */
static int clock_set(void)
{
    return time(NULL) > 1700000000;
}

/* Имя сегмента по времени t: <outdir>/ГГГГММДД/ГГГГММДД_ччммсс<суффикс>[_N].<ts|h264>, N — если такой файл уже
 * есть. Каталог дня создаётся здесь: в одном каталоге vfat с тысячами файлов каждый поиск имени (stat, open)
 * перебирает весь каталог. -1 — свободного имени нет (заняты все до _99: камера без часов, файлы 1970 от прошлых
 * загрузок) или каталог дня не создался (errno). */
static int segment_name(const struct pipe *p, time_t t, char *name, size_t len)
{
    struct tm tm;
    char ts[20];
    int n;

    localtime_r(&t, &tm);
    snprintf(ts, sizeof(ts), "%04d%02d%02d_%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
    const char *ext = mux_ext(mux_parse(cfg.container));

    snprintf(name, len, "%s/%.8s", cfg.outdir, ts);
    if (mkdir_p(name))
        return -1;
    snprintf(name, len, "%s/%.8s/%s%s%s", cfg.outdir, ts, ts, p->suffix, ext);
    for (n = 2; n < 100 && access(name, F_OK) == 0; n++)
        snprintf(name, len, "%s/%.8s/%s%s_%d%s", cfg.outdir, ts, ts, p->suffix, n, ext);
    if (access(name, F_OK) == 0) {
        errno = EEXIST;
        return -1;
    }
    return 0;
}

/* Новый сегмент <outdir>/<день>/<время><suffix>.<ts|h264> (segment_name), запись через mux m (mux.c).
 * NULL и errno — не открылся или не записался заголовок. */
static FILE *open_segment(const struct pipe *p, char *name, size_t len, struct mux *m)
{
    FILE *f;
    int e;

    if (segment_name(p, time(NULL), name, len))     /* не затирать существующую запись; errno — от segment_name */
        return NULL;
    f = fopen(name, "wb");
    if (!f)
        return NULL;
    setvbuf(f, NULL, _IOFBF, 64 * 1024);
    if (mux_open(m, f, mux_parse(cfg.container), p->hdr, p->hdr_len, audio_rec_on())) {
        e = errno;
        fclose(f);
        unlink(name);
        errno = e;
        return NULL;
    }
    msg("recording %s%s", name, m->audio ? " (with sound)" : "");
    return f;
}

/* Закрыть сегмент. Ошибка fclose — данные не дошли до карты: в лог и в store (ENOSPC — освободить место).
 * Закрытый файл — в учёт раздела записей (store.c), после этого его можно удалять.
 * nosync_t0 — сегмент открыт до установки часов (имя 1970...), это монотонное время его начала (now_sec()),
 * иначе 0. Если часы уже выставлены, файл переименовывается: начало = сейчас − (монотонное сейчас − nosync_t0). */
static void close_segment(struct pipe *p, FILE *f, const char *name, double nosync_t0)
{
    char fixed[300];

    if (fclose(f)) {
        int e = errno;

        msg("%s: close %s: %s", pipe_name(p), name, strerror(e));
        store_kick(e == ENOSPC);
    }
    pthread_mutex_lock(&g_smtx);
    p->file[0] = '\0';
    pthread_mutex_unlock(&g_smtx);
    if (nosync_t0 > 0 && clock_set()) {
        if (segment_name(p, time(NULL) - (time_t)(now_sec() - nosync_t0 + 0.5), fixed, sizeof(fixed))) {
            msg("%s: %s not renamed: no free name like %s", pipe_name(p), name, fixed);
        } else if (rename(name, fixed) == 0) {
            msg("%s: %s renamed to %s (clock set)", pipe_name(p), name, fixed);
            video_thumb_renamed(p, name, fixed);    /* миниатюра: готовая, в работе или ещё в очереди */
            name = fixed;
        } else {
            msg("%s: rename %s: %s", pipe_name(p), name, strerror(errno));
        }
    }
    store_video_closed(name);
}

/* ---------- кольцо кадров ---------- */

#define FRAME_RING_MAX (3u << 20)       /* предел кольца конвейера, байт: памяти всего 64 МБ */
#define FRAME_MIN_MAX (256u << 10)      /* наибольший кадр: не меньше стольких байт */
#define SEG_TAIL_QUIET 1.0              /* с без детекции: событие кончается, по времени не резать */

/* На какой наибольший кадр рассчитывать: секунда битрейта, но не меньше FRAME_MIN_MAX — первый ключевой кадр
 * кодер пишет, ещё не зная сцены. */
static unsigned frame_max(int kbps)
{
    unsigned sec = (unsigned)kbps * 1024 / 8;

    return sec < FRAME_MIN_MAX ? FRAME_MIN_MAX : sec;
}

/* Кольцо конвейера. Байты считаются от битрейта: 1 с запаса, при записи по событию ещё event_pre + GOP
 * (предзапись начинается с ключевого кадра, а он может быть на GOP раньше, чем event_pre с назад), всё это
 * с запасом в четверть — кодер CBR на подвижной сцене несколько секунд держит битрейт выше заданного, — и
 * сверху один наибольший кадр: столько пропадает в конце буфера, когда кадр переносится в начало.
 * Описателей — по числу кадров за то же время. Ночью кадры идут реже (ae_min_fps), GOP в секундах длиннее,
 * но он задан в кадрах, и битрейт CBR падает вместе с частотой (на камере: 10.8 fps из 25 — 680 кбит/с из
 * 1536) — в кадрах и байтах запас тот же.
 * Длинный GOP или большой битрейт в FRAME_RING_MAX не помещаются: тогда предзапись короче, а когда в кольце
 * нет ни одного ключевого кадра, файл события начинается со следующего ключевого (он запрашивается). Об этом
 * в лог — здесь и у каждого такого файла. Наибольший кадр помещается всегда: при битрейте выше 12 Мбит/с он
 * один больше половины предела, и предзаписи нет. */
static struct ring *frame_ring_create(const struct pipe *p, int preroll)
{
    unsigned sec = 1 + (preroll ? cfg.event_pre + cfg.gop_sec : 0);
    unsigned bps = (unsigned)p->kbps * 1024 / 8, fmax = frame_max(p->kbps);
    unsigned long long need = (unsigned long long)sec * bps * 5 / 4 + fmax;
    unsigned bytes = need > FRAME_RING_MAX ? FRAME_RING_MAX : (unsigned)need;
    struct ring *r;
    int one = 0;

    if (bytes < fmax)
        bytes = fmax;
    r = ring_create(bytes, (sec + 1) * p->fps + 16);
    if (!r && bytes > fmax) {                       /* на всё кольцо памяти нет: под один кадр */
        r = ring_create(fmax, 16);
        if (r)
            msg("%s: no memory for a frame ring of %u KiB: one frame only, event files will have no preroll",
                pipe_name(p), bytes / 1024);
        need = bytes = fmax;
        one = 1;
    }
    if (!r)
        return NULL;
    if (one)
        msg("%s: frame ring %u KiB, %u frames (one frame)", pipe_name(p), ring_bytes(r) / 1024, ring_frames(r));
    else
        msg("%s: frame ring %u KiB, %u frames (%u s at %d kbit/s)", pipe_name(p), ring_bytes(r) / 1024,
            ring_frames(r), sec, p->kbps);
    /* Секунды — по заданному битрейту; CBR ночью падает вместе с частотой кадров, на статичной сцене ещё ниже,
     * и кольцо вмещает больше (на камере: 47.8 с предзаписи при «about 23 s»). */
    if (bytes < need)
        msg("%s: frame ring is limited to %u KiB, about %u s at %d kbit/s (more at night or on a static scene): "
            "event_pre %d s + gop %d s may not fit, an event file may start with a shorter preroll or without it",
            pipe_name(p), bytes / 1024, (bytes - fmax) / bps, p->kbps, cfg.event_pre, cfg.gop_sec);
    return r;
}

/* audio.c: на сколько секунд назад может начаться файл события — event_pre и GOP, а GOP задан в кадрах и
 * ночью, когда AE растягивает кадр до ae_min_fps, длится дольше gop секунд. 0 — записи по событию нет. */
int vrec_preroll_sec(void)
{
    int lo = cfg.ae_min_fps > 0 ? cfg.ae_min_fps : 10, fps = cfg.sensor_fps;

    if (cfg.rec_mode < 1 || !cfg.rec)
        return 0;
#if FEAT_GUN
    int g = cfg.gun_ae_min_fps < 0 ? cfg.ae_min_fps : cfg.gun_ae_min_fps;  /* -1 — как у основного */

    if (g <= 0)
        g = 10;                                 /* 0 — как в профиле ISP: так же, как у основного */
    if (cfg.gun && g < lo)
        lo = g;
#endif
    return cfg.event_pre + cfg.gop_sec * (fps > lo ? fps : lo) / lo + 1;
}

/* PTS последнего кадра основного конвейера, мкс: audio.c сравнивает с метками звука (5.20, шаг 2). */
static volatile unsigned long long g_video_pts;

unsigned long long vrec_video_pts(void)
{
    return g_video_pts;
}

/* osd.c: состояние конвейера src для строки 2 OSD. */
void vrec_osd_info(int src, struct osd_info *i)
{
    const struct pipe *p = &pipes[src < npipes ? src : 0];
    const char *b;

    i->w = p->width;
    i->h = p->height;
    i->fps = p->sec_fps;
    i->kbps = p->sec_kbps;
    pthread_mutex_lock(&g_smtx);
    b = strrchr(p->file, '/');
    snprintf(i->file, sizeof(i->file), "%s", b ? b + 1 : p->file);
    pthread_mutex_unlock(&g_smtx);
    i->rec = !p->rec ? 0 : i->file[0] ? 2 : 1;
}

/* Карта движения (hal_motion) — в зоны; у основного конвейера ещё подсветка: ячеек с движением не меньше
 * motion_min два кадра подряд — движение. run — счётчик таких кадров подряд. */
static void motion_poll(struct pipe *p, int *run)
{
#if FEAT_MOTION
    struct hal_motion_map m;
    int i, n = 0, moving = 0;

    if (hal_motion_poll(p, &m) != 1) {
        *run = 0;                                   /* кадр без результата рвёт «два кадра подряд» */
        return;
    }
    zones_motion(p->id, m.cells, m.cols, m.rows);
    if (p->id)
        return;
    for (i = 0; i < m.cols * m.rows; i++)
        n += m.cells[i] != 0;
    if (n < cfg.motion_min)
        *run = 0;
    else if (++*run >= 2)
        moving = 1;
    light_motion(n, moving);
#else
    (void)p; (void)run;
#endif
}

/* Поток кодера конвейера: кадры → RTSP, WebRTC и файлы. Зум — только у основного (id 0). */
void *record_thread(void *arg)
{
    struct pipe *p = arg;
    struct hal_frame hf;
    unsigned hlen;
    int got;
    FILE *f = NULL;
    char name[300];
    double t0 = now_sec(), seg_t0 = 0, stat_t0 = t0, nosync_t0 = 0;   /* nosync_t0: см. close_segment */
    unsigned long frames = 0, stat_frames = 0, stat_bytes = 0, timeouts = 0, errs = 0, sec_frames = 0, sec_bytes = 0;
    double sec_t0 = t0;
    /* Задержка кадра «съёмка (PTS) → выход из кодера» и шаг PTS между кадрами, за интервал статистики, мс.
     * Задержка имеет смысл, только если часы PTS — монотонные (hal_video.h). */
    double lat_sum = 0, lat_max = 0, step_max = 0, get_gap_max = 0, get_prev = 0;
    unsigned long long prev_pts = 0;
    unsigned size_max = 0;
    unsigned long long seg_bytes = 0, seg_limit = (unsigned long long)(cfg.seg_mb ? cfg.seg_mb : SEG_MAX_MB) << 20;
    double err_t = -100;
    int want_new = 1, open_failed = 0, key, first = 1, paused = 0, ev = cfg.rec_mode >= 1 && p->rec, active = 0;
    int tail_held = 0;                              /* нарезка отложена: хвост события (в логе один раз на файл) */
    int ms_on = 0, ms_run = 0, have, pre = 0, st_new = 0;
    struct ring *rg = NULL;
    struct ring_frame fr;
    uint64_t rd = 0, pre_pts = 0, from;              /* rd — следующий кадр кольца для файла: до него всё записано или пропущено */
    double lost_t = 0, ring_t = -100;
    struct mux mx;

    if (ev)
        msg("%s: recording on %s events: %d s before, %d s after", pipe_name(p), cfg.rec_mode == 2 ? "zone" : "person",
            cfg.event_pre, cfg.event_post);

    while (!g_stop && !p->stop) {
        double t = now_sec();

        if (cfg.total_sec && t - t0 >= cfg.total_sec)
            break;
        memset(&hf, 0, sizeof(hf));
        got = hal_venc_get(p, &hf, 1000);
        if (got != 1) {
            if (++timeouts % 5 == 1)
                msg("%s: %s (%lu times)", pipe_name(p),
                    got ? "encoder error" : "no frame from encoder for 1 s", timeouts);
            if (got)                                /* сбой приходит сразу: не крутить цикл вхолостую */
                usleep(200000);
            pthread_mutex_lock(&g_smtx);
            p->no_frame = timeouts;
            pthread_mutex_unlock(&g_smtx);
            continue;
        }
        if (first) {                                /* первый кадр от кодера */
            first = 0;
            pthread_mutex_lock(&g_smtx);
            p->state = "running";
            pthread_mutex_unlock(&g_smtx);
            status_write(p->id == 0 ? "running" : NULL);
            ms_on = FEAT_MOTION && hal_motion_enable(p) == 1;
            if (!p->hdr_len && hal_venc_header(p, &p->hdr, &p->hdr_len))
                p->hdr_len = 0;
        }
        key = hf.key;
        hlen = hf.la + hf.lb;
        if (ms_on && !key)                          /* у кодера с MotionSearch на ключевом кадре карты нет */
            motion_poll(p, &ms_run);
        if (p->id == 0)
            g_video_pts = hf.pts_us;
        /* Памяти нет даже под кольцо в один кадр: кадры некуда класть, видео и записи нет; повтор раз в 30 с. */
        if (!rg && t - ring_t >= 30) {
            ring_t = t;
            rg = frame_ring_create(p, ev);
            if (!rg)
                msg("%s: no memory for the frame ring: no video and no recording, retry in 30 s", pipe_name(p));
            pthread_mutex_lock(&g_smtx);
            if (!rg && strcmp(p->state, "low_memory"))
                p->state = "low_memory", st_new = 1;
            else if (rg && !strcmp(p->state, "low_memory"))
                p->state = "running", st_new = 1;
            pthread_mutex_unlock(&g_smtx);
            if (st_new)                             /* страница видит смену состояния сразу; у основного конвейера */
                status_write(p->id == 0 ? p->state : NULL); /* состояние — верхний "state" файла (status.c) */
            st_new = 0;
            if (rg) {
                rtsp_ring(p->rtsp, rg);
                hal_venc_request_idr(p);
            }
        }
        /* Единственная копия кадра — в кольцо; кодеру он возвращается сразу, до сети и записи на карту.
         * Дальше все читают кадр из кольца: он цел до следующего ring_put, а пишет кольцо только этот поток. */
        have = 0;                                   /* 0 — кадра в кольце нет: потерян или кольцо ждёт ключевого */
        if (rg) {
            int put = ring_put(rg, hf.a, hf.la, hf.b, hf.lb, hf.pts_us, key, &fr);

            if (put < 0) {                          /* у клиентов и в файле разрыв до следующего ключевого кадра */
                if (msg_due(&lost_t, 10))
                    msg("%s: frame of %u B does not fit the frame ring (%u B): dropped, waiting for key frame",
                        pipe_name(p), hlen, ring_bytes(rg));
                hal_venc_request_idr(p);
            }
            have = !put;
        }
        hal_venc_release(p, &hf);
        if (have)
            rtsp_frame(p->rtsp, fr.pts);            /* поток live555 прочитает кадр из кольца сам */
        if (p->id == 0 && g_zoom_cmd)
            zoom_command();
        if (have)
            webrtc_push(p->webrtc, fr.data, fr.len, fr.pts, key);
        if (rtsp_need_idr(p->rtsp) | webrtc_need_idr(p->webrtc) | (p->id == 0 ? zoom_tick() : 0))
            hal_venc_request_idr(p);
        stat_frames++;
        stat_bytes += hlen;
        sec_frames++;
        sec_bytes += hlen;
        p->last_frame = t;
        if (t - sec_t0 >= 1) {                      /* fps и битрейт за секунду — для OSD */
            p->sec_fps = (int)(sec_frames / (t - sec_t0) + 0.5);
            p->sec_kbps = (int)(sec_bytes * 8 / 1024.0 / (t - sec_t0) + 0.5);
            sec_t0 = t;
            sec_frames = sec_bytes = 0;
        }
        {
            double lat = now_sec() * 1000 - hf.pts_us / 1000.0;

            if (get_prev && now_sec() - get_prev > get_gap_max)
                get_gap_max = now_sec() - get_prev;
            get_prev = now_sec();

            lat_sum += lat;
            if (lat > lat_max)
                lat_max = lat;
            if (prev_pts && hf.pts_us > prev_pts && (hf.pts_us - prev_pts) / 1000.0 > step_max)
                step_max = (hf.pts_us - prev_pts) / 1000.0;
            prev_pts = hf.pts_us;
            if (hlen > size_max)
                size_max = hlen;
        }
        if (!rg)
            goto stats;
        /* Хвост события: детекции нет дольше SEG_TAIL_QUIET с — окно, скорее всего, вот-вот закроется («event over»).
         * Резать по времени тогда не надо: новый файл вышел бы короче секунды. Хвост — в этот файл (он длиннее
         * seg_sec не больше чем на event_post); событие продлилось — режется на ближайшем кадре. */
        if (f && !want_new && cfg.seg_sec && t - seg_t0 >= cfg.seg_sec && !(seg_bytes >= seg_limit) && ev && active &&
            event_left(p->id) < cfg.event_post - SEG_TAIL_QUIET) {
            if (!tail_held)
                msg("%s: segment due, but the event is ending: tail goes to this file", pipe_name(p));
            tail_held = 1;
        } else if (f && !want_new && ((cfg.seg_sec && t - seg_t0 >= cfg.seg_sec) || seg_bytes >= seg_limit)) {
            want_new = 1;                           /* резать по следующему ключевому кадру */
            hal_venc_request_idr(p);
        }
        if (f && !want_new && nosync_t0 > 0 && clock_set()) {
            want_new = 1;                           /* часы выставлены: сегмент 1970 закрыть и переименовать */
            hal_venc_request_idr(p);
        }
        if (p->rec && store_video_full()) {         /* full_policy=stop|photo: не писать, RTSP идёт */
            if (f) {
                close_segment(p, f, name, nosync_t0);
                f = NULL;
            }
            if (!paused)
                msg("%s: recording paused: recordings partition full (full_policy stop or photo)", pipe_name(p));
            paused = 1;
            want_new = 1;
        } else if (paused) {
            paused = 0;
            msg("%s: recording resumed", pipe_name(p));
        }
        if (ev) {                                   /* запись по событию */
            int now_on = event_active(p->id);

            if (now_on && !active) {
                active = 1;
                want_new = 1;                       /* предзапись начинается с ключевого кадра: открыть сразу */
                if (have && ring_seek(rg, 0, rd) == RING_NONE)
                    hal_venc_request_idr(p);   /* ключевого в кольце нет: файл — со следующего */
            } else if (!now_on && active) {
                active = 0;
                if (f) {
                    msg("%s: event over", pipe_name(p));
                    close_segment(p, f, name, nosync_t0);
                    f = NULL;
                    /* Ключевой кадр сразу за концом файла: следующее событие не может начаться раньше rd, и при
                     * длинном GOP без этого ключевого после rd не было бы до конца GOP — предзапись терялась бы. */
                    hal_venc_request_idr(p);
                }
            }
            if (!active)
                goto stats;                         /* кадр остаётся в кольце: это и есть предзапись */
        }
        if (!have)
            goto stats;
        /* Файл начинается с ключевого кадра. Обычно это текущий кадр. Файл события, пока он не открыт,
         * начинается с предзаписи: с последнего ключевого кадра не позже чем event_pre с назад (нет такого — с
         * самого старого), но не раньше rd — уже записанное в прошлый файл не повторяется. Поэтому он
         * открывается на любом кадре, если ключевой в кольце есть. После неудачного открытия — снова только на
         * ключевом кадре. */
        if (key)
            open_failed = 0;
        from = RING_NONE;
        if (p->rec && want_new && !paused) {
            uint64_t pre_us = (uint64_t)cfg.event_pre * 1000000;

            pre = ev && !f;
            pre_pts = fr.pts > pre_us ? fr.pts - pre_us : 0;
            if (pre && (key || !open_failed))
                from = ring_seek(rg, pre_pts, rd);
            else if (key)
                from = fr.seq;
        }
        if (from != RING_NONE) {
            if (f) {
                close_segment(p, f, name, nosync_t0);
                f = NULL;
            }
            f = open_segment(p, name, sizeof(name), &mx);
            if (!f) {                               /* пробуем снова на каждом ключевом кадре */
                int e = errno;

                errs++;
                if (t - err_t >= 30) {
                    msg("%s: open %s: %s (%lu errors, retrying at key frames)", pipe_name(p), name, strerror(e),
                        errs);
                    err_t = t;
                }
                store_kick(e == ENOSPC);
                open_failed = 1;
            } else {
                pthread_mutex_lock(&g_smtx);
                snprintf(p->file, sizeof(p->file), "%s", name);
                pthread_mutex_unlock(&g_smtx);
                video_thumb_request(p, name);
                seg_t0 = t;
                nosync_t0 = clock_set() ? 0 : t;
                seg_bytes = mx.bytes;
                want_new = 0;
                tail_held = 0;
                store_kick(0);                      /* store: проверить место перед новым сегментом */
                if (pre) {                          /* файл события открыт не в продолжение прежнего */
                    struct ring_frame f0;
                    double age = 0;
                    /* Кадры перед началом файла, не попавшие ни в один файл: от rd (конец прошлого файла или 0 —
                     * начало кольца) до from. Кадра rd в кольце уже нет — кольцо короче, чем нужно. Считается в
                     * кадрах: IDR, запрошенный при закрытии файла, приходит через кадр-два, и при низкой частоте
                     * кадров это больше полсекунды, хотя ничего не потеряно. */
                    int gone = ring_get(rg, rd, &f0) != 1, lost = gone || from - rd > 2;

                    if (ring_get(rg, from, &f0) == 1)
                        age = (fr.pts - f0.pts) / 1e6;
                    if (from < fr.seq)
                        msg("%s: event: %u frames (%.1f s) from preroll", pipe_name(p), (unsigned)(fr.seq - from), age);
                    /* Короче заказанного, и кадры перед началом потеряны: кольцо не вместило event_pre + GOP или в
                     * нём нет ключевого кадра после rd. Если начало упёрлось в конец прошлого файла (события
                     * подряд; ключевой кадр за концом файла запрошен при его закрытии), кадры не потеряны. */
                    if (age < cfg.event_pre - 0.5 && lost)
                        msg("%s: event: preroll is %.1f s instead of %d s, %s", pipe_name(p), age, cfg.event_pre,
                            gone ? "the frame ring is too short" : rd ? "no key frame since the previous file was closed"
                            : "no key frame since the ring was created");
                }
                rd = from;
            }
        }
        if (f) {
            int wr = 0;

            /* Обычно один кадр — текущий; в начале файла события перед ним предзапись. Кольцо пишет этот же
             * поток, так что кадры от rd до текущего на месте. */
            for (; rd <= fr.seq && !wr; rd++) {
                struct ring_frame g;

                if (ring_get(rg, rd, &g) != 1)
                    continue;
                wr = mux_frame(&mx, g.data, g.len, NULL, 0, g.pts, g.key);
                if (!wr)
                    frames++;
            }
            seg_bytes = mx.bytes;
            if (wr) {                               /* ENOSPC и т.п.: файл закрыть, место — store, дальше новый */
                int e = errno;

                errs++;
                if (t - err_t >= 30) {
                    msg("%s: write %s: %s (%lu errors), file closed, next segment at the next key frame",
                        pipe_name(p), name, strerror(e), errs);
                    err_t = t;
                }
                close_segment(p, f, name, nosync_t0);
                f = NULL;
                store_kick(e == ENOSPC);
                rd = fr.seq + 1;                    /* недописанное не повторять: новый файл — с нового ключевого */
                want_new = 1;
                hal_venc_request_idr(p);
            }
        }
stats:
        if (t - stat_t0 >= 10) {
            pthread_mutex_lock(&g_smtx);
            p->fps_now = stat_frames / (t - stat_t0);
            p->kbps_now = stat_bytes * 8 / 1024.0 / (t - stat_t0);
            p->frames = frames;
            p->clients = rtsp_clients(p->rtsp);
            p->wclients = webrtc_clients(p->webrtc);
            pthread_mutex_unlock(&g_smtx);
            char lat[48] = "";

            if (lat_sum > 0)                        /* меньше нуля — у PTS свои часы, задержку по ним не узнать */
                snprintf(lat, sizeof(lat), "latency avg %.0f max %.0f ms, ", lat_sum / stat_frames, lat_max);
            msg("%s: %lu frames recorded, %.1f fps, %.0f kbit/s, %d rtsp + %d webrtc clients, "
                "%spts step max %.0f ms, frame gap max %.0f ms, frame max %u B",
                pipe_name(p), frames, p->fps_now, p->kbps_now, p->clients, p->wclients,
                lat, step_max, get_gap_max * 1000, size_max);
            stat_t0 = t;
            stat_frames = stat_bytes = 0;
            lat_sum = lat_max = step_max = get_gap_max = 0;
            size_max = 0;
        }
    }
    if (f)
        close_segment(p, f, name, nosync_t0);
    if (ms_on)
        hal_motion_disable(p);
    rtsp_ring(p->rtsp, NULL);                       /* до ring_free: поток live555 читает кольцо */
    ring_free(rg);
    pthread_mutex_lock(&g_smtx);
    p->file[0] = '\0';
    p->fps_now = p->kbps_now = 0;
    p->clients = p->wclients = 0;
    p->frames = frames;
    if (!p->stop)
        p->state = "stopped";
    pthread_mutex_unlock(&g_smtx);
    msg("%s: stopped after %lu frames, %.0f s", pipe_name(p), frames, now_sec() - t0);
    p->done = 1;
    return NULL;
}
