/*
 * npu.c — детекция объектов: поток, который гоняет кадры конвейеров через нейроускоритель и решает, что с
 * найденным делать. Модель, подача кадра и разбор выхода — за платой (hal/hal_npu.h), сюда приходят рамки в
 * долях кадра.
 *
 * Ускоритель один, модель одна на оба конвейера: поток обслуживает их по очереди, каждый не чаще rate раз в секунду.
 * У каждого своё состояние: npu_json(f, src) в /tmp/vrec.json ("npu" — main, "npu_gun" — gun), события
 * vrec_person_event/seen(src), рамки osd_boxes(src) и zones_boxes(src). Лог: «detect: N, класс score@…» /
 * «detect (gun): …» при появлении объектов и «detect: gone» через HOLD_SEC без них.
 *
 * Порог с гистерезисом: сеть зовётся с порогом thr − HYST; пока людей нет, рамки ниже thr отбрасываются (появление —
 * по thr), когда есть — держатся и рамками ниже (около порога 0.50 уверенность человека прыгает 0.45–0.55, и без
 * гистерезиса «person / gone» шли несколько раз в минуту). Фото при появлении (npu_photo) — только если людей не было
 * PHOTO_REARM с: человек, пропавший на несколько секунд, нового фото не даёт.
 *
 * Кадр появления — last_frame[src]. По запросу (файл snaps[].req, так делает GET /cgi-bin/api/npu/frame) после
 * ближайшего прогона пишутся рамки и кадр, запрос удаляется. Кадры — NV12, только картинка сенсора, размер — в "w", "h".
 *
 * gun можно выключить на ходу (нехватка памяти): npu_drop(1) освобождает его вход до остановки конвейера.
 */
#define LOG_TAG "vrec"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_npu.h"

#define NSRC 2
#define FRAME_STILL 0.5         /* с после остановки головы до кадра для редактора масок (как MASK_MOVE_GRACE) */
#define HOLD_SEC 3.0            /* «gone» — столько секунд подряд без людей */
#define HYST 0.15f              /* гистерезис: появиться — score >= порога, держаться — >= порога − HYST */
#define HYST_MIN 0.20f          /* нижний порог удержания не ниже этого */
#define HYST_IOU 0.3f           /* рамка ниже порога держится, если так перекрыта с рамкой прошлого прогона */
#define PHOTO_REARM 30.0        /* фото при появлении — только если людей не было столько секунд */
#define NO_FRAMES_LOG 10.0      /* нет кадров — раз в столько секунд в лог */
#define MAX_FAILS 5             /* сбоев прогона подряд: дальше ускоритель считаем неработающим */

static const char *const src_name[NSRC] = { "main", "gun" };
static const char *const log_tag[NSRC] = { "", " (gun)" };
/* Кадр последнего появления объектов — для проверки. */
static const char *const last_frame[NSRC] = { "/tmp/npu_last.nv12", "/tmp/npu_last_gun.nv12" };
/* Запрос кадра (HTTP API, файл req): после прогона источника k — boxes и frame. still — кадр для редактора масок
 * (npu/frame?still=1): только снятый, когда голова уже простояла FRAME_STILL с — иначе на нём сцена хода (видео отстаёт
 * от счётчика шагов, как у масок в osd.c), а маску привяжут к положению после хода; не такой — запрос ждёт следующего
 * прогона (API ждёт кадр до 3 с). Свои файлы: обычный запрос (живой просмотр, зоны) в то же время не отдаст ему кадр хода. */
static const struct snap { int k, still; const char *req, *frame, *boxes; } snaps[] = {
    { 0, 0, "/tmp/vrec.npu_snap", "/tmp/npu_frame.nv12", "/tmp/npu_frame.json" },
    { 1, 0, "/tmp/vrec.npu_snap_gun", "/tmp/npu_frame_gun.nv12", "/tmp/npu_frame_gun.json" },
    { 0, 1, "/tmp/vrec.npu_snap_still", "/tmp/npu_frame_still.nv12", "/tmp/npu_frame_still.json" },
};

static struct {
    int rate;
    char model[sizeof(cfg.npu_model)], classes[sizeof(cfg.npu_classes)];
} c;
static unsigned char cls_on[HAL_NPU_MAX_CLASS]; /* npu_classes; у модели с одним классом не нужен */
static int cls_filter;
static pthread_t th;
static int th_on;
static volatile int stop;
static volatile int th_running;         /* поток ещё в цикле: npu_drop ждёт его ответа */

struct src {
    struct pipe *p;                     /* NULL — на этом конвейере не ищем */
    float thr;
    /* только поток NPU */
    int open, present;
    int seen_once;                      /* люди уже были (для PHOTO_REARM) */
    int held_n;                         /* последние непустые рамки — для гистерезиса */
    struct hal_npu_box held[HAL_NPU_MAX_BOX];
    double next, no_frames;
    int fails;
    volatile int drop_req, dropped;     /* npu_drop: освободить вход */
    /* под mtx — для npu_json */
    const char *state;                  /* off, starting, running, error */
    char error[192];
    unsigned long runs, events;         /* events — сколько раз люди появлялись */
    double infer_ms, post_ms;           /* среднее по последним прогонам (экспоненциальное) */
    double last_run, last_seen;         /* время последнего прогона и последнего человека, now_sec() */
    int w, h;                           /* кадр прогона */
    int n;
    struct hal_npu_box boxes[HAL_NPU_MAX_BOX];
};

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static struct src S[NSRC] = { { .state = "off" }, { .state = "off" } };
static struct hal_npu_info M;           /* под mtx; classes = 0 — модель не загружена */
static char (*labels)[HAL_NPU_LABEL_LEN];   /* имена классов: HAL из чужого потока не зовём */

/* Ошибка источника k; k < 0 — общая (модель, ускоритель): у всех заданных. */
static void set_error(int k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_error(int k, const char *fmt, ...)
{
    char e[sizeof(S[0].error)];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(e, sizeof(e), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < NSRC; i++)
        if (i == k || (k < 0 && S[i].p)) {
            S[i].state = "error";
            S[i].n = 0;
            snprintf(S[i].error, sizeof(S[i].error), "%s", e);
        }
    pthread_mutex_unlock(&mtx);
    msg("npu%s: %s", k >= 0 ? log_tag[k] : "", e);
}

static void set_state(int k, const char *state)
{
    pthread_mutex_lock(&mtx);
    S[k].state = state;
    S[k].n = 0;
    pthread_mutex_unlock(&mtx);
}

/* Рамки для JSON: [x0, y0, x1, y1, score, "класс"] в долях кадра. */
static void boxes_json(struct json *j, const struct hal_npu_box *b, int n)
{
    json_arr(j, "boxes");
    for (int i = 0; i < n; i++) {
        json_arr(j, NULL);
        json_num(j, NULL, b[i].x0, 3);
        json_num(j, NULL, b[i].y0, 3);
        json_num(j, NULL, b[i].x1, 3);
        json_num(j, NULL, b[i].y1, 3);
        json_num(j, NULL, b[i].score, 2);
        json_str_kv(j, NULL, labels[b[i].cls]);
        json_arr_end(j);
    }
    json_arr_end(j);
}

/* Кадр прогона в файл. Через .tmp и rename: читатель не увидит половину. */
static void save_frame(int k, const char *path)
{
    char tmp[64];
    FILE *f;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (!(f = fopen(tmp, "wb")))
        return;
    if (hal_npu_frame(S[k].p, f)) {
        fclose(f);
        unlink(tmp);
        return;
    }
    file_commit(f, tmp, path);
}

/* Ответ на запрос кадра sp: сначала рамки, потом кадр (API ждёт появления кадра). */
static void snapshot(const struct snap *sp, const struct hal_npu_result *r)
{
    struct json j;
    char tmp[64];
    FILE *f;

    unlink(sp->req);
    snprintf(tmp, sizeof(tmp), "%s.tmp", sp->boxes);
    if (!(f = fopen(tmp, "w")))
        return;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_str_kv(&j, "src", src_name[sp->k]);
    json_num(&j, "time", now_sec(), 2);
    json_num(&j, "thr", S[sp->k].thr, 2);
    json_int(&j, "w", r->w);
    json_int(&j, "h", r->h);
    boxes_json(&j, r->box, r->n);
    json_end(&j);
    fputc('\n', f);
    if (file_commit(f, tmp, sp->boxes) == 0)
        save_frame(sp->k, sp->frame);
}

/* t0 — до прогона: кадр снят не раньше. */
static void snapshots(int k, const struct hal_npu_result *r, double t0)
{
    for (unsigned q = 0; q < sizeof(snaps) / sizeof(snaps[0]); q++) {
        double still;

        if (snaps[q].k != k || access(snaps[q].req, F_OK))
            continue;
        still = snaps[q].still ? ptz_still_since() : 0;
        if (still >= 0 && t0 >= still + FRAME_STILL)
            snapshot(&snaps[q], r);
    }
}

/* Рамка b перекрыта с одной из последних непустых рамок (пропуск прогона цепочку не рвёт). */
static int near_prev(const struct src *s, const struct hal_npu_box *b)
{
    for (int i = 0; i < s->held_n; i++) {
        const struct hal_npu_box *p = &s->held[i];
        float ix = (b->x1 < p->x1 ? b->x1 : p->x1) - (b->x0 > p->x0 ? b->x0 : p->x0);
        float iy = (b->y1 < p->y1 ? b->y1 : p->y1) - (b->y0 > p->y0 ? b->y0 : p->y0);
        float in = ix > 0 && iy > 0 ? ix * iy : 0;
        float un = (b->x1 - b->x0) * (b->y1 - b->y0) + (p->x1 - p->x0) * (p->y1 - p->y0) - in;

        if (un > 0 && in / un >= HYST_IOU)
            return 1;
    }
    return 0;
}

/* Появление — только по порогу. Рамка ниже порога держится, если люди есть и она там же, где рамка последнего
 * прогона с людьми: ложная рамка 0.3–0.5 в другом месте кадра человека не держит. */
static void hysteresis(struct src *s, struct hal_npu_result *r)
{
    int m = 0;

    for (int i = 0; i < r->n; i++)
        if (r->box[i].score >= s->thr || (s->present && near_prev(s, &r->box[i])))
            r->box[m++] = r->box[i];
    r->n = m;
    if (m) {
        memcpy(s->held, r->box, m * sizeof(r->box[0]));
        s->held_n = m;
    }
}

/* Результат прогона источника k: состояние, рамки на видео, события, лог. */
static void result(int k, const struct hal_npu_result *r)
{
    struct src *s = &S[k];
    float fr[HAL_NPU_MAX_BOX][4];
    double t = now_sec(), quiet = s->seen_once ? t - s->last_seen : 1e9;    /* сколько людей не было */
    int n = r->n;

    pthread_mutex_lock(&mtx);
    s->runs++;
    s->infer_ms = s->runs == 1 ? r->infer_ms : s->infer_ms * 0.9 + r->infer_ms * 0.1;
    s->post_ms = s->runs == 1 ? r->post_ms : s->post_ms * 0.9 + r->post_ms * 0.1;
    s->last_run = t;
    s->w = r->w;
    s->h = r->h;
    s->n = n;
    memcpy(s->boxes, r->box, n * sizeof(r->box[0]));
    if (n)
        s->last_seen = t;
    if (n && !s->present)
        s->events++;
    pthread_mutex_unlock(&mtx);

    for (int i = 0; i < n; i++) {
        fr[i][0] = r->box[i].x0;
        fr[i][1] = r->box[i].y0;
        fr[i][2] = r->box[i].x1;
        fr[i][3] = r->box[i].y1;
    }
    osd_boxes(k, (const float (*)[4])fr, n);
    zones_boxes(k, (const float (*)[4])fr, n);
    if (n)
        vrec_person_seen(k);
    if (n && !s->present) {
        char line[240];
        int len = 0;

        s->present = 1;
        save_frame(k, last_frame[k]);
        for (int i = 0; i < n && i < 4; i++)
            len += snprintf(line + len, sizeof(line) - len, " %s %.2f@%.2f,%.2f,%.2f,%.2f", labels[r->box[i].cls],
                            r->box[i].score, fr[i][0], fr[i][1], fr[i][2], fr[i][3]);
        s->seen_once = 1;
        if (quiet < PHOTO_REARM) {
            msg("detect%s: %d,%s (again after %.0f s, no photo)", log_tag[k], n, line, quiet);
        } else {
            msg("detect%s: %d,%s", log_tag[k], n, line);
            vrec_person_event(k);
        }
    } else if (!n && s->present && t - s->last_seen >= HOLD_SEC) {
        s->present = 0;
        msg("detect%s: gone", log_tag[k]);
    }
}

/* npu_classes ("person,car,dog") → cls_on. У модели с одним классом фильтра нет. 0 — хоть один класс есть. */
static int classes_parse(int classes)
{
    char buf[sizeof(c.classes)], *t, *save = NULL;
    int any = 0;

    memset(cls_on, 0, sizeof(cls_on));
    cls_filter = classes > 1;
    if (!cls_filter)
        return 0;
    snprintf(buf, sizeof(buf), "%s", c.classes[0] ? c.classes : "person");
    for (t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        int k;

        while (*t == ' ')
            t++;
        for (k = 0; k < classes && strcmp(t, labels[k]); k++)
            ;
        if (k == classes) {
            msg("npu: class '%s' is not in this model (%d classes), ignored", t, classes);
            continue;
        }
        cls_on[k] = 1;
        any = 1;
    }
    return any ? 0 : -1;
}

static int model_up(void)
{
    struct hal_npu_info i;
    double t = now_sec();

    if (hal_npu_init(c.model)) {
        set_error(-1, "model %s: cannot be loaded, see the log", c.model);
        return -1;
    }
    if (hal_npu_info(&i) || i.classes < 1 || i.classes > HAL_NPU_MAX_CLASS) {
        set_error(-1, "model %s: bad number of classes", c.model);
        return -1;
    }
    for (int k = 0; k < i.classes; k++)
        snprintf(labels[k], sizeof(labels[k]), "%s", hal_npu_label(k, (char[HAL_NPU_LABEL_LEN]){ 0 }, HAL_NPU_LABEL_LEN));
    if (classes_parse(i.classes)) {
        set_error(-1, "npu_classes '%s': no class of this model", c.classes);
        return -1;
    }
    pthread_mutex_lock(&mtx);
    M = i;
    pthread_mutex_unlock(&mtx);
    msg("npu: model %s loaded in %.0f ms: %s, input %dx%d, %d classes%s%s", c.model, (now_sec() - t) * 1000, i.kind,
        i.w, i.h, i.classes, cls_filter ? ", used: " : "", cls_filter ? c.classes : "");
    return 0;
}

static void src_close(int k)
{
    struct src *s = &S[k];

    if (s->open)
        hal_npu_close(s->p);
    s->open = 0;
    s->present = 0;
    s->held_n = 0;
    osd_boxes(k, NULL, 0);
}

/* Один прогон источника k. -1 — ускоритель не работает. */
static int src_run(int k)
{
    struct src *s = &S[k];
    struct hal_npu_result r;
    float lo = s->thr - HYST < HYST_MIN ? HYST_MIN : s->thr - HYST;
    double t0 = now_sec();
    int rc = hal_npu_run(s->p, lo < s->thr ? lo : s->thr, cls_filter ? cls_on : NULL, &r);

    if (rc < 0)
        return ++s->fails < MAX_FAILS ? 0 : -1;
    if (rc == 0) {
        if (msg_due(&s->no_frames, NO_FRAMES_LOG))
            msg("npu%s: no frames", log_tag[k]);
        return 0;
    }
    s->fails = 0;
    hysteresis(s, &r);
    snapshots(k, &r, t0);
    result(k, &r);
    hal_npu_release(s->p);
    return 0;
}

static void *npu_thread(void *arg)
{
    double period = 1.0 / c.rate;

    (void)arg;
    if (model_up())
        goto out;
    /* Источники: каждый сам по себе — не поднялся gun, main работает (и наоборот). */
    for (int k = 0; k < NSRC; k++) {
        struct src *s = &S[k];

        if (!s->p || s->drop_req)
            continue;
        if (hal_npu_open(s->p)) {
            set_error(k, "no input from the %s pipeline, see the log", src_name[k]);
            continue;
        }
        s->open = 1;
        set_state(k, "running");
        msg("npu%s: %d runs/s, threshold %.2f", log_tag[k], c.rate, s->thr);
    }

    while (!stop) {
        double wake = now_sec() + 0.1;      /* не реже: stop и drop_req проверяются здесь */
        int live = 0;

        for (int k = 0; k < NSRC && !stop; k++) {
            struct src *s = &S[k];
            double t = now_sec();

            if (s->drop_req && !s->dropped) {   /* npu_drop: этот конвейер сейчас остановят */
                if (s->open) {
                    src_close(k);
                    set_state(k, "off");
                    msg("npu%s: input released", log_tag[k]);
                }
                s->dropped = 1;
            }
            if (!s->open)
                continue;
            live = 1;
            if (t >= s->next) {
                s->next = s->next + period > t ? s->next + period : t + period;
                if (src_run(k)) {
                    set_error(-1, "inference failed %d times in a row", MAX_FAILS);
                    goto out;
                }
            }
            if (s->next < wake)
                wake = s->next;
        }
        if (!live)
            break;
        wake -= now_sec();
        if (wake > 0)
            usleep(wake * 1e6);
    }

out:
    for (int k = 0; k < NSRC; k++)
        src_close(k);
    hal_npu_deinit();
    pthread_mutex_lock(&mtx);
    for (int k = 0; k < NSRC; k++) {
        S[k].n = 0;
        if (strcmp(S[k].state, "error"))
            S[k].state = "off";
    }
    pthread_mutex_unlock(&mtx);
    th_running = 0;                         /* входы закрыты: npu_drop больше не ждёт */
    return NULL;
}

int npu_start(const struct npu_cfg *cf)
{
    if (th_on)
        return 0;
    if (!labels && !(labels = calloc(HAL_NPU_MAX_CLASS, sizeof(*labels)))) {
        msg("npu: no memory");
        return -1;
    }
    c.rate = cf->rate > 0 ? cf->rate : 1;
    snprintf(c.model, sizeof(c.model), "%s", cf->model);
    snprintf(c.classes, sizeof(c.classes), "%s", cf->classes);
    stop = 0;
    pthread_mutex_lock(&mtx);
    for (int k = 0; k < NSRC; k++) {
        S[k].p = cf->pipe[k];
        S[k].thr = cf->thr_pct[k] / 100.0f;
        S[k].state = S[k].p ? "starting" : "off";
    }
    pthread_mutex_unlock(&mtx);
    th_running = 1;
    if (pthread_create(&th, NULL, npu_thread, NULL)) {
        th_running = 0;
        set_error(-1, "pthread_create failed");
        return -1;
    }
    th_on = 1;
    return 0;
}

void npu_stop(void)
{
    if (!th_on)
        return;
    stop = 1;
    pthread_join(th, NULL);
    th_on = 0;
}

/* Освободить вход источника src до остановки его конвейера (gun выключается на ходу). Ждёт поток NPU — он
 * проверяет запрос между прогонами, — не дольше 3 с. */
void npu_drop(int src)
{
    if (src < 0 || src >= NSRC)
        return;
    S[src].drop_req = 1;
    for (int i = 0; i < 300 && th_on && th_running && !S[src].dropped; i++)
        usleep(10000);
}

/* Объект для /tmp/vrec.json. "persons" — найденные объекты классов npu_classes (у модели людей — люди). */
void npu_json(FILE *f, int src)
{
    const struct src *s = &S[src < 0 || src >= NSRC ? 0 : src];
    struct json j;
    char buf[32];

    pthread_mutex_lock(&mtx);
    json_open(&j, f);
    json_obj(&j, NULL);
    json_str_kv(&j, "state", s->state);
    json_str_kv(&j, "error", s->error);
    json_uint(&j, "runs", s->runs);
    json_num(&j, "infer_ms", s->infer_ms, 1);
    json_num(&j, "post_ms", s->post_ms, 1);
    json_uint(&j, "events", s->events);
    json_num(&j, "last_run", s->last_run, 2);
    json_num(&j, "last_seen", s->last_seen, 2);
    json_str_kv(&j, "model", M.classes ? M.kind : "");
    snprintf(buf, sizeof(buf), "%dx%d", M.w, M.h);
    json_str_kv(&j, "input", buf);
    snprintf(buf, sizeof(buf), "%dx%d", s->w, s->h);
    json_str_kv(&j, "frame", buf);
    json_int(&j, "classes", M.classes);
    json_int(&j, "persons", s->n);
    boxes_json(&j, s->boxes, s->n);
    json_end(&j);
    pthread_mutex_unlock(&mtx);
}
