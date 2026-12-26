/*
 * vrec — приложение камеры: сенсор → ISP → кодер H.264 → файлы на карте, RTSP, WebRTC. Железо — через HAL
 * (include/hal), набор функций — FEAT_* платы.
 *
 *   vrec [-c файл] [-T] [ключи настроек]      ключи и допустимые значения — vrec -h (conf.c)
 *   vrec -Z <файл>                            проверить файл зон (HTTP API перед сохранением)
 *
 * Настройки: умолчания платы (board_defaults) → vrec.conf (VREC_CONF, строки key=value; файла может не быть)
 * → ключи командной строки. -c файл — другой файл, -c "" — без файла. -T — проверить настройки, напечатать
 * итоговые в JSON (stdout) и выйти, железа не трогая: так HTTP API проверяет новый vrec.conf до перезапуска.
 *
 * Файлы — <путь из /tmp/rec.ready>/video/ГГГГММДД/ГГГГММДД_ччммсс.ts; пока /tmp/rec.ready нет (раздел записей
 * ещё проверяется и монтируется), ждём его и железо не трогаем. С -o — в указанный каталог сразу, без ожидания.
 * Новый файл начинается с SPS/PPS и ключевого кадра. record=0 — без записи, только сеть.
 *
 * Состояние — JSON в /tmp/vrec.json (status.c), раз в 10 с и при смене состояния. Вывод — stderr (run.sh →
 * /tmp/app.log), раз в 10 с строка статистики (record.c).
 *
 * Останов: SIGINT, SIGTERM или -t. Коды выхода: 0 — штатно, 1 — не запустился, 2 — ошибка в настройках,
 * 3 — кадры пропали на STALL_S с: надзиратель run.sh перезапустит.
 * Команды на ходу: SIGUSR1 — зум, SIGUSR2 — подсветка, SIGHUP — фото (сами команды — в файлах /tmp/vrec.*).
 */
#define LOG_TAG "vrec"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_video.h"
#include "rtsp.h"
#include "webrtc.h"

#define GUN_MIN_AVAIL_KB (6 * 1024)     /* меньше после запуска gun — gun выключить */
#define GUN_OFF_TRIES 5                 /* попыток взять замок фото без ожидания, раз в секунду */

static char rec_base[256];              /* раздел записей (wait_outdir) */
char photo_dir[256];                    /* каталог фото (wait_outdir) */
char thumb_dir[256];                    /* миниатюры: <раздел>/thumb/video/<день>, <раздел>/thumb/photo/<день> */

/* Кадры шли и пропали на столько секунд — захват сам не оживёт: выйти с кодом 3, надзиратель перезапустит. */
#define STALL_S 15

volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* Команда без своей функции на плате сигнал всё равно принимает: действие по умолчанию у него — убить процесс. */
static void on_cmd(int sig)
{
    (void)sig;
#if FEAT_ZOOM
    if (sig == SIGUSR1)
        g_zoom_cmd = 1;
#endif
#if FEAT_LIGHT
    if (sig == SIGUSR2)
        g_light_cmd = 1;
#endif
#if FEAT_PHOTO
    if (sig == SIGHUP)
        g_photo_cmd = 1;
#endif
}

/*
 * Поворот основного сенсора на ходу: API кладёт 0 или 1 в файл и ждёт config.rotate в статусе; не дождался —
 * перезапускает vrec. Маски, зоны и нейросеть берут поворот при запуске, с ними — только перезапуск.
 */
#define ROTATE_CMD "/tmp/vrec.rotate"

static void rotate_tick(void)
{
    FILE *f = fopen(ROTATE_CMD, "r");
    int c;

    if (!f)
        return;
    c = fgetc(f);
    fclose(f);
    unlink(ROTATE_CMD);
    if (c != '0' && c != '1')
        return;
    c -= '0';
#if FEAT_OSD || FEAT_MOTION || FEAT_NPU
    msg("rotate: needs a restart on this board");
#else
    if (c != cfg.rot180) {
        if (hal_vi_rotate(&pipes[0], c)) {
            msg("rotate: not applied on the fly, needs a restart");
            return;
        }
        cfg.rot180 = pipes[0].rot180 = c;
        msg("rotate: %d", c);
    }
    status_write(NULL);
#endif
}

/* Каталог записей: -o или "<путь из /tmp/rec.ready>/video". Ждёт rec.ready, пока не придёт сигнал.
 * Фото — в <раздел>/photo, с -o — в <каталог>/photo. */
static int wait_outdir(void)
{
    char base[200] = "";
    int waited = 0;
    FILE *f;

    if (cfg.outdir[0]) {
        snprintf(rec_base, sizeof(rec_base), "%s", cfg.outdir);
        snprintf(photo_dir, sizeof(photo_dir), "%s/photo", cfg.outdir);
        snprintf(thumb_dir, sizeof(thumb_dir), "%s/thumb", cfg.outdir);
        return mkdir_p(cfg.outdir);
    }
    while (!g_stop) {
        f = fopen(REC_READY, "r");
        if (f) {
            if (fgets(base, sizeof(base), f))
                base[strcspn(base, "\r\n")] = '\0';
            fclose(f);
            if (base[0])
                break;
        }
        if (waited == 0)
            status_write("waiting");
        if (waited % 30 == 0)
            msg("waiting for %s (recordings partition fsck/mount)", REC_READY);
        if (g_light_cmd)
            light_command();
        sleep(1);
        waited++;
    }
    if (g_stop)
        return -1;
    snprintf(rec_base, sizeof(rec_base), "%s", base);
    snprintf(photo_dir, sizeof(photo_dir), "%s/photo", base);
    snprintf(thumb_dir, sizeof(thumb_dir), "%s/thumb", base);
    snprintf(cfg.outdir, sizeof(cfg.outdir), "%s/video", base);
    return mkdir_p(cfg.outdir);
}

/* Контроль места на разделе записей (store.c). Запас сверх порога — примерно сегмент всех пишущих конвейеров. */
static void start_store(void)
{
    static struct store_cfg sc;
    long long reserve = 0;

    for (int i = 0; i < npipes; i++) {
        const struct pipe *p = &pipes[i];
        long long seg = cfg.seg_sec ? (long long)p->kbps * 128 * cfg.seg_sec : (long long)SEG_MAX_MB << 20;

        if (!p->rec)
            continue;
        if (cfg.seg_mb && ((long long)cfg.seg_mb << 20) < seg)
            seg = (long long)cfg.seg_mb << 20;
        reserve += seg;
    }
    reserve = reserve < (32LL << 20) ? 32LL << 20 : reserve > (1024LL << 20) ? 1024LL << 20 : reserve;
    sc.base = rec_base;
    sc.video = cfg.outdir;
    sc.photo = photo_dir;
    sc.thumb = thumb_dir;
    sc.min_free_mb = cfg.min_free_mb;
    sc.min_free_pct = cfg.min_free_pct;
    sc.max_rec_mb = cfg.max_rec_mb;
    sc.keep_days = cfg.keep_days;
    sc.policy = !strcmp(cfg.full_policy, "all") ? POLICY_ALL : !strcmp(cfg.full_policy, "stop") ? POLICY_STOP :
                !strcmp(cfg.full_policy, "photo") ? POLICY_PHOTO : POLICY_OLDEST;
    sc.reserve = reserve;
    store_start(&sc);
}

/* Наложение: маски и строки — из настроек, до сборки конвейеров. */
static void start_osd(void)
{
#if FEAT_OSD
    struct osd_cfg oc[2];

    memset(oc, 0, sizeof(oc));
    oc[0].on = cfg.osd;
    oc[0].pos = osd_pos_parse(cfg.osd_pos);
    oc[0].items = osd_items_parse(cfg.osd_items);
    snprintf(oc[0].text, sizeof(oc[0].text), "%s", cfg.osd_text);
    snprintf(oc[0].time_fmt, sizeof(oc[0].time_fmt), "%s", cfg.osd_time_fmt);
    osd_masks_set(0, cfg.mask);
#if FEAT_GUN
    oc[1].on = cfg.gun_osd;
    oc[1].pos = osd_pos_parse(cfg.gun_osd_pos);
    oc[1].items = osd_items_parse(cfg.gun_osd_items);
    snprintf(oc[1].text, sizeof(oc[1].text), "%s", cfg.gun_osd_text);
    snprintf(oc[1].time_fmt, sizeof(oc[1].time_fmt), "%s", cfg.gun_osd_time_fmt);
    osd_masks_set(1, cfg.gun_mask);
#endif
#if FEAT_PTZ
    {                                               /* маски main с @pan,tilt — за сценой, как зоны */
        float r = cfg.rot180 ? -1e-5f : 1e-5f;     /* картинка повёрнута — сцена едет в другую сторону */

        /* Скорость оси: на V851SE при ptz_period 159 — 88 шагов/с против ~73 по замеру, с запасом. Период —
         * в единицах платформы, поэтому на другой плате формулу проверить вместе с включением OSD. */
        osd_mask_ptz(cfg.ptz ? cfg.ptz_pan_shift * r : 0, cfg.ptz ? cfg.ptz_tilt_shift * r : 0,
                     14000.0f / cfg.ptz_period);
    }
#endif
    osd_start(oc);
#endif
}

static void start_zones(void)
{
    float kx = 0, ky = 0;

#if FEAT_PTZ
    if (cfg.ptz) {
        float r = cfg.rot180 ? -1e-5f : 1e-5f;

        kx = cfg.ptz_pan_shift * r;
        ky = cfg.ptz_tilt_shift * r;
    }
#endif
    zones_start(ZONES_CONF, PTZ_PRESETS, cfg.rec_mode, kx, ky);
}

static void start_ptz(void)
{
#if FEAT_PTZ
    if (cfg.ptz) {
        struct ptz_cfg zc = { .pan_steps = cfg.ptz_pan_steps, .tilt_steps = cfg.ptz_tilt_steps,
                              .pan_deg = cfg.ptz_pan_deg, .tilt_deg = cfg.ptz_tilt_deg,
                              .period = cfg.ptz_period, .pan_reverse = cfg.ptz_pan_reverse,
                              .home_pan = -1, .home_tilt = -1, .presets = PTZ_PRESETS, .last = PTZ_LAST };

        if (ptz_start(&zc) == 0)
            atexit(ptz_stop);
    }
#endif
}

static void start_speaker(void)
{
#if FEAT_SPEAKER
    struct spk_cfg kc = { cfg.spk, cfg.spk_volume, cfg.spk_max, cfg.spk_talk_volume, cfg.spk_talk_agc };

    if (spk_start(&kc) == 0)
        atexit(spk_stop);
#endif
}

/* Захват звука. Возвращает AUDIO_*, который пошёл; AUDIO_OFF — звука нет. */
static int start_audio(void)
{
#if FEAT_AUDIO
    struct audio_cfg a = { audio_codec_parse(cfg.audio), cfg.audio_rate, cfg.audio_kbps, cfg.mic_gain,
                           cfg.audio_record, cfg.audio_live, cfg.agc, cfg.agc_target, cfg.agc_max_gain,
                           cfg.agc_speed, cfg.agc_noise_floor, "" };

    snprintf(a.dump, sizeof(a.dump), "%s", cfg.audio_dump);
    a.aec = cfg.aec;
    a.aec_delay = cfg.aec_delay;
    a.ans = cfg.ans;
    a.ans_mode = cfg.ans_mode;
    if (a.codec == AUDIO_OFF) {
        audio_start(&a);                            /* выключить вход микрофона */
        return AUDIO_OFF;
    }
    if (audio_start(&a) == 0)
        return a.codec;
    msg("audio: failed, video goes on without sound");
#endif
    return AUDIO_OFF;
}

/* Детекция: основной и gun — каждый сам по себе (npu, npu_gun), свой порог и фото. */
static void start_npu(void)
{
#if FEAT_NPU
    struct npu_cfg nc;

    memset(&nc, 0, sizeof(nc));
    nc.vipp = pipes[0].vipp;
    nc.fps = pipes[0].fps;
    nc.rot180 = pipes[0].rot180;
    nc.rate = cfg.npu_rate;
    nc.main = cfg.npu && pipes[0].thread_on;
    nc.thr_pct = cfg.npu_thr;
    nc.model = cfg.npu_model;
    nc.width = pipes[0].width;
    nc.height = pipes[0].height;
    snprintf(nc.classes, sizeof(nc.classes), "%s", cfg.npu_classes);
#if FEAT_GUN
    nc.gun_thr_pct = cfg.gun_npu_thr;
    if (cfg.npu_gun && npipes > 1 && pipes[1].thread_on) {
        nc.gun_width = pipes[1].width;
        nc.gun_height = pipes[1].height;
        nc.gun = 1;
        nc.gun_vipp = pipes[1].vipp;
        nc.gun_fps = pipes[1].fps;
        nc.gun_rot180 = pipes[1].rot180;
    }
#endif
    if (nc.main || nc.gun)
        npu_start(&nc);
#endif
}

/* RTSP и WebRTC для конвейеров, у которых есть заголовок потока. До записи кадров в кольца. */
static void start_net(int audio)
{
    int i;

    if (cfg.rtsp_port && rtsp_start(cfg.rtsp_port, cfg.rtsp_auth) == 0) {
#if FEAT_AUDIO
        if (audio != AUDIO_OFF && rtsp_audio(audio == AUDIO_AAC ? 1 : 2, cfg.audio_rate))
            msg("audio: not in RTSP");
#endif
        for (i = 0; i < npipes; i++)
            if (pipes[i].recv_on && pipes[i].hdr_len)
                pipes[i].rtsp = rtsp_add(pipes[i].rtsp_path, pipes[i].hdr, pipes[i].hdr_len, pipes[i].kbps);
        if (rtsp_run())
            for (i = 0; i < npipes; i++)
                pipes[i].rtsp = -1;
    }
    /* Потоки "main" и "gun" — как src= в POST /cgi-bin/api/webrtc. */
    if (cfg.webrtc_port && webrtc_start(cfg.webrtc_port) == 0) {
        webrtc_audio(audio != AUDIO_OFF);
        for (i = 0; i < npipes; i++)
            if (pipes[i].recv_on && pipes[i].hdr_len)
                pipes[i].webrtc = webrtc_add(i ? "gun" : "main", pipes[i].hdr, pipes[i].hdr_len);
        if (webrtc_run())
            for (i = 0; i < npipes; i++)
                pipes[i].webrtc = -1;
    }
}

#if FEAT_GUN
/* Хватает ли памяти на оба конвейера. Зовётся через 5 с после старта: буферы кодера выделяются при пуске кадров,
 * раньше MemAvailable не показателен. Возвращает, когда проверить снова, 0 — больше не надо. */
static double gun_mem_check(void)
{
    static long avail = -1;
    static int tries;                               /* отключение gun ждёт замок фото: попытка N */
    struct pipe *g = &pipes[1];

    if (!tries) {                                   /* первая попытка: замерить; повторы — без нового замера */
        ion_pool_drop();
        avail = mem_available_kb();
        if (avail < 0 || avail >= GUN_MIN_AVAIL_KB) {
            msg("gun: running, %ld KiB RAM available", avail);
            return 0;
        }
        tries = 1;
    }
    /* Снимок держит замок: сначала не ждать его в главном цикле, а повторить через секунду; после GUN_OFF_TRIES —
     * ждать (снимок конечен). Кодер завис — gun не трогать: его захват не остановится, а vrec и так
     * перезапускается. */
    if (photo_stuck())
        return 0;
    if (tries < GUN_OFF_TRIES) {
        if (!photo_trylock()) {
            tries++;
            return now_sec() + 1;
        }
    } else {
        photo_lock();
    }
    if (photo_stuck()) {
        photo_unlock();
        return 0;
    }
    msg("gun: only %ld KiB RAM available with both pipelines (need %d), gun off; lower gun_width/gun_height",
        avail, GUN_MIN_AVAIL_KB);
    pthread_mutex_lock(&g_smtx);
    g->state = "low_memory";
    pthread_mutex_unlock(&g_smtx);
    g->stop = 1;
    pthread_join(g->th, NULL);
    g->thread_on = 0;
    npu_drop(1);                                    /* вход NPU — на сенсоре gun: освободить до его захвата */
    pipe_stop(g);                                   /* под замком фото: снимок с gun мог идти прямо сейчас */
    photo_unlock();
    g->rtsp = -1;                                   /* поток RTSP остаётся, клиенты получат пустой */
    g->webrtc = -1;
    status_write(NULL);
    msg("gun: stopped, %ld KiB RAM available now", mem_available_kb());
    return 0;
}
#endif

/* 1 — конвейер перестал отдавать кадры или завис кодер фото: выйти и дать надзирателю перезапустить. */
static int stalled(void)
{
    double t = now_sec();

    for (int i = 0; i < npipes; i++) {
        const struct pipe *p = &pipes[i];

        if (p->thread_on && !p->done && p->last_frame && t - p->last_frame >= STALL_S) {
            msg("%s: no frames for %d s, capture stalled: exiting for restart", pipe_name(p), STALL_S);
            return 1;
        }
    }
    if (photo_stuck()) {
        msg("photo: JPEG encoder stuck with a frame: exiting for restart");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *conf = VREC_CONF;
    int i, rc = 1, test = 0, conf_must = 0, conf_rc = 1, alive, stall = 0;
    double last_status, check_t = 0;
#if FEAT_GUN
    double mem_check;
#endif

    setvbuf(stdout, NULL, _IOLBF, 0);               /* HAL и SDK пишут в stdout: не терять при падении */
    if (argc == 3 && !strcmp(argv[1], "-Z"))
        return zones_check(argv[2]);
    status_init();
    /* -c ищем до getopt: файл — основа, ключи командной строки поверх. */
    for (i = 1; i < argc && strcmp(argv[i], "--"); i++) {
        if (!strcmp(argv[i], "-c") && i + 1 < argc) {
            conf = argv[++i];
            conf_must = 1;
        } else if (!strncmp(argv[i], "-c", 2) && argv[i][2]) {
            conf = argv[i] + 2;
            conf_must = 1;
        }
    }
    if (conf[0])
        conf_rc = load_conf(conf, conf_must);
    if (conf_rc < 0 || parse_args(argc, argv, &test))
        return 2;
    if (test) {
        json_config(stdout);
        fputc('\n', stdout);
        return 0;
    }
    msg("settings (%s %s):", conf_rc ? "no" : "file", conf[0] ? conf : "-c \"\"");
    json_config(stderr);
    fputc('\n', stderr);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, on_cmd);
    signal(SIGUSR2, on_cmd);
    signal(SIGHUP, on_cmd);

    npipes = 1;
#if FEAT_GUN
    if (cfg.gun)
        npipes = 2;
#endif
    for (i = 0; i < npipes; i++)
        pipe_init(&pipes[i], i);

    status_write("starting");
    start_ptz();                                    /* хоминг идёт параллельно с запуском видео */
    start_speaker();
    light_start();                                  /* профиль ISP — при запуске конвейеров (hal_isp_load_cfg) */
    atexit(light_stop);                             /* белый без vrec не гаснет: гасить и при раннем выходе */
    if (cfg.rec) {
        if (wait_outdir()) {
            if (!g_stop)
                msg("cannot create %s: %s", cfg.outdir, strerror(errno));
            status_write(g_stop ? "stopped" : "error");
            return 1;
        }
        msg("output dir %s, photos %s", cfg.outdir, photo_dir);
        if (mkdir_p(photo_dir))                     /* видео писать можно: не выходим */
            msg("cannot create %s: %s, photos will fail", photo_dir, strerror(errno));
        start_store();
        status_write("starting");
    } else {
        msg("recording off (record=0), network only");
    }

    if (hal_video_init()) {
        msg("video: init failed");
        store_stop();
        status_write("error");
        return 1;
    }
    start_osd();
    start_zones();                                  /* до конвейеров: кадры сразу идут в зоны */

    /* Основной конвейер обязателен; gun — по возможности: не запустился — освобождаем его и работаем без него. */
    for (i = 0; i < npipes; i++) {
        struct pipe *p = &pipes[i];

        if (pipe_start(p) == 0 && pipe_run(p) == 0)
            continue;
        if (i == 0) {
            msg("%s: pipeline failed", pipe_name(p));
            goto out;
        }
        msg("%s: pipeline failed, going on with the main one only", pipe_name(p));
        pipe_stop(p);
        p->state = "error";
    }

    start_net(start_audio());                       /* звук раньше: его подсессия добавляется вместе с видео */
    for (i = 0; i < npipes; i++) {
        struct pipe *p = &pipes[i];

        if (!p->recv_on)
            continue;
        if (p->rtsp < 0 && p->webrtc < 0 && !p->rec) {
            msg("%s: RTSP and WebRTC are %s, recording is off, nothing to do", pipe_name(p),
                cfg.rtsp_port || cfg.webrtc_port ? "failed or off" : "off");
            if (i == 0)
                goto out;
            pipe_stop(p);
            p->state = "error";
            continue;
        }
        if (pthread_create(&p->th, NULL, record_thread, p)) {
            msg("%s: pthread_create failed", pipe_name(p));
            if (i == 0)
                goto out;
            pipe_stop(p);
            p->state = "error";
            continue;
        }
        p->thread_on = 1;
    }
    if (photo_start())                              /* и без record=1: снимки по HTTP на карту не пишутся */
        msg("photo: pthread_create failed, no photos");
    start_npu();

    unlink(ROTATE_CMD);                             /* команда прежнему процессу: поворот уже взят из vrec.conf */
    /* Главный поток: статус раз в 10 с, пока работает хоть один конвейер. */
    last_status = now_sec();
#if FEAT_GUN
    mem_check = npipes > 1 && pipes[1].thread_on ? last_status + 5 : 0;
#endif
    for (;;) {
#if FEAT_GUN
        if (mem_check && now_sec() >= mem_check)
            mem_check = gun_mem_check();
#endif
        if (g_light_cmd)
            light_command();
        alive = 0;
        for (i = 0; i < npipes; i++)
            if (pipes[i].thread_on && !pipes[i].done)
                alive++;
        if (!alive)
            break;
        usleep(200000);
        rotate_tick();
        light_tick();
        zones_tick();
        if (now_sec() - check_t >= 1) {
            check_t = now_sec();
            if ((stall = stalled()))
                break;
        }
        if (now_sec() - last_status >= 10) {
            last_status = now_sec();
            status_write(NULL);
        }
    }
    rc = stall ? 3 : 0;
out:
    g_stop = 1;
    light_stop();
    audio_stop();                                   /* до rtsp_stop: поток звука пишет в очереди RTSP */
    npu_stop();                                     /* его вход — на сенсоре основного: до pipe_stop */
    photo_stop();
    for (i = 0; i < npipes; i++) {
        if (pipes[i].thread_on)
            pthread_join(pipes[i].th, NULL);
        pipes[i].thread_on = 0;
    }
    webrtc_stop();
    rtsp_stop();
    zones_stop();
    store_stop();
    osd_stop();
    for (i = npipes - 1; i >= 0; i--)
        pipe_stop(&pipes[i]);
    hal_video_deinit();
    if (!photo_exit_claim())                        /* выходит сторож зависшего фото (photo.c): не мешать ему */
        for (;;)
            pause();
    status_write(rc ? "error" : "stopped");
    return rc;
}
