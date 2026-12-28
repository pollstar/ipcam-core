/*
 * PTZ: поворот и наклон головы. Моторы — hal_ptz.h, здесь только логика.
 *
 * HAL зовёт один поток PTZ, поэтому своей блокировки у него нет.
 *
 * Положение — в шагах от механического упора: pan 0 — левый, tilt 0 — нижний. Концевиков нет: при старте хоминг —
 * ход в упор с запасом (шаги отсчитываются и тогда, когда мотор стоит в упоре), затем выезд в исходное. Положение
 * хранится в /tmp/vrec.ptz.pos: после перезапуска vrec (драйвер моторов не сбрасывался) хоминга нет.
 * Перед каждым ходом файл помечается «moving»: процесс умер на ходу (kill -9, OOM, сторож 5.23) — положение
 * неизвестно, при старте хоминг. Последнее положение, где ось встала, пишется ещё и на карту (pc.last): после
 * хоминга (перезагрузка, смерть на ходу) голова едет в него. Исходное после хоминга: слот «boot» пресетов, иначе
 * последнее положение с карты, иначе середина.
 * Хоминг только этот, при старте: команды «home» нет. Моторы наводят помехи на MIPI, на ходу кадры теряются. На V851SE
 * при 25 fps захват после хоминга не восстанавливался до перезапуска (2 из 2, на 15 fps — 0 из 2, 2026-11-18), поэтому
 * там 25 fps ждёт конца хоминга (ptz_homing); на ST426 восстанавливается сам, как только мотор встал (2026-12-26).
 *
 * Люфт (pc.pan_backlash, pc.tilt_backlash, 0 — не учитывать): после смены направления мотор сначала выбирает зазор, голова стоит.
 * Положение здесь — это положение головы, а счётчик HAL — мотора: счётчик = pos − gap, где gap — сколько шагов в «+»
 * мотор пройдёт вхолостую. Лишние шаги добавляет ax_start. Точка отсчёта — подход слева и снизу, как после
 * хоминга; в упоре pos равно люфту.
 *
 * Команда: строка в /tmp/vrec.ptz (писать во временный файл и переименовывать), поток проверяет файл раз в 20 мс:
 *   goto <pan> <tilt>      абсолютное положение в шагах, -1 — ось не трогать
 *   step <dpan> <dtilt>    относительно цели
 *   move <pan> <tilt>      -1 / 0 / 1: ехать до края, пока не придёт stop (0 — ось не трогать)
 *   stop                   остановить обе оси
 * Состояние — JSON в /tmp/vrec.ptz.json при каждом изменении и раз в 200 мс на ходу.
 *
 * Пресеты ведёт HTTP API в файле pc.presets (строки «<слот> <pan> <tilt> <zoom> <имя>» и «boot <слот>»).
 * Здесь он читается только после хоминга: есть «boot N» и слот N — ехать в него, а не в середину.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/ipcam.h"
#include "hal/hal_ptz.h"

#ifndef PTZ_TEST
#define PTZ_CMD "/tmp/vrec.ptz"
#define PTZ_JSON "/tmp/vrec.ptz.json"
#define PTZ_POS "/tmp/vrec.ptz.pos"
#else                                   /* tests/ptz_test.c: файлы — в текущем каталоге */
#define PTZ_CMD "ptz.cmd"
#define PTZ_JSON "ptz.json"
#define PTZ_POS "ptz.pos"
#endif
#define POLL_US 20000
#define HOME_EXTRA_PCT 15               /* запас хода в упор при хоминге */
#define MARGIN 3                        /* программный предел — столько шагов не доезжать до упора */

enum { PAN, TILT };
static const char *const ax_name[2] = { "pan", "tilt" };

static struct ptz_cfg pc;
struct axis {
    int max;                            /* полный ход между упорами, шагов */
    int pos;                            /* положение, когда ось стоит; на ходу — начало хода */
    int target;
    int busy, n, plus;                  /* идёт ход головы на n шагов, plus — в сторону «+» */
    int done;                           /* пройдено шагов мотора вместе с люфтом (на ходу — по счётчику HAL) */
    int play;                           /* люфт, шагов */
    int gap;                            /* не выбрано в «+»: 0 — подошли с «−», play — с «+»; на ходу — на начало хода */
    int slack;                          /* шагов вхолостую в начале этого хода */
};
static struct {
    struct axis ax[2];
    const char *state;                  /* off, homing, moving, idle, error */
    int homed, homing;                  /* homing: 1 — в упор, 2 — выезд в исходное */
    int lost;                           /* сбой драйвера на ходу: положению не верить до хоминга (рестарт vrec) */
    char error[120];
} st = { .state = "off" };
static pthread_mutex_t st_mtx = PTHREAD_MUTEX_INITIALIZER;     /* st: поток PTZ пишет (и сам печатает JSON), читают ptz_moving, ptz_homing, ptz_pos */
static pthread_t th;
static int th_on;
static volatile int quit;

static int clampi(int v, int a, int b) { return v < a ? a : v > b ? b : v; }

/* ---------- моторы ---------- */

/* Обёртка вызовов HAL: ошибка копится в hw_err и проверяется в конце прохода; hw_ops — были ли вызовы вообще. */
static int hw_err, hw_ops;
static int hw(int rc)
{
    hw_ops++;
    if (rc < 0)
        hw_err = errno ? errno : EIO;
    return rc;
}

/* Пройдено шагов мотора в текущем ходе оси i. */
static int ax_done(const struct axis *a, int i)
{
    int c, d;

    if (hw(hal_ptz_pos(i, &c)) < 0)
        return a->done;
    d = c - (a->pos - a->gap);
    if (!a->plus)
        d = -d;
    return d < 0 ? 0 : d > a->n + a->slack ? a->n + a->slack : d;
}

/* Сколько из done шагов мотора прошла голова. */
static int ax_head(const struct axis *a, int done)
{
    return done > a->slack ? done - a->slack : 0;
}

/* ---------- оси ---------- */

static int lo(int i) { return st.ax[i].play + MARGIN; }    /* упор — на pos = play */
static int hi(int i) { return st.ax[i].max - MARGIN; }

/* Начало хода — разбудить поток OSD (ptz_wait): маски с @ должны получить запас сразу, а не через опрос (osd.c). */
static pthread_mutex_t ev_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ev_cv;
static pthread_once_t ev_once = PTHREAD_ONCE_INIT;
static unsigned ev_seq;

static void ev_init(void)               /* монотонные часы: перевод часов назад не растягивает сон потока OSD */
{
    pthread_condattr_t a;

    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&ev_cv, &a);
    pthread_condattr_destroy(&a);
}

static void move_event(void)
{
    pthread_once(&ev_once, ev_init);
    pthread_mutex_lock(&ev_mtx);
    ev_seq++;
    pthread_cond_broadcast(&ev_cv);
    pthread_mutex_unlock(&ev_mtx);
}

/* Снимок для ptz_now: поток PTZ держит st_mtx весь проход (вызовы драйвера, в конце хоминга — чтение с карты), а ptz_now зовут
 * поток OSD и писатель /tmp/vrec.json под g_smtx — им ждать проход нельзя. Снимок кладётся в конце прохода
 * (now_pub, под st_mtx) и отстаёт от st не больше чем на проход. */
static pthread_mutex_t now_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct { int r, pan, tilt; double still_t; } now_snap = { -1, 0, 0, 0 };   /* still_t — когда голова встала */
static int ev_pend;                     /* ax_start в этом проходе: move_event после now_pub. Только поток PTZ. */

static int ax_now(int i);

static void now_pub(void)
{
    int r = st.homing ? -2 : !st.homed || st.lost ? -1 :   /* ошибка на стоящей голове — не сбивает */
        (st.ax[PAN].busy ? 1 : 0) | (st.ax[TILT].busy ? 2 : 0);

    pthread_mutex_lock(&now_mtx);
    if (r == 0 && now_snap.r != 0)      /* встала в этом проходе: конец хода, хоминга; положение стало известно */
        now_snap.still_t = now_sec();
    now_snap.r = r;
    now_snap.pan = ax_now(PAN);
    now_snap.tilt = ax_now(TILT);
    pthread_mutex_unlock(&now_mtx);
    if (ev_pend) {
        ev_pend = 0;
        move_event();
    }
}

int ptz_wait(unsigned *seq, long us)
{
    struct timespec ts;
    int woke;

    pthread_once(&ev_once, ev_init);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += us / 1000000;
    ts.tv_nsec += (us % 1000000) * 1000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&ev_mtx);
    while (*seq == ev_seq && pthread_cond_timedwait(&ev_cv, &ev_mtx, &ts) == 0)
        ;
    woke = *seq != ev_seq;
    *seq = ev_seq;
    pthread_mutex_unlock(&ev_mtx);
    return woke;
}

/* Начать ход головы на delta шагов (без пределов — их проверяет вызывающий). Под st_mtx. */
static void ax_start(int i, int delta)
{
    struct axis *a = &st.ax[i];

    ev_pend = 1;                        /* разбудить — после now_pub: проснувшийся поток OSD увидит ход в снимке */
    a->busy = 1;
    a->n = abs(delta);
    a->plus = delta > 0;
    a->done = 0;
    a->slack = a->plus ? a->gap : a->play - a->gap;
    hw(hal_ptz_move(i, a->plus ? delta + a->slack : delta - a->slack));
}

/* Ход закончен или прерван: положение = начало ± пройдено. */
static void ax_finish(int i, int done)
{
    struct axis *a = &st.ax[i];

    a->pos += a->plus ? ax_head(a, done) : -ax_head(a, done);
    a->gap = clampi(a->plus ? a->gap - done : a->gap + done, 0, a->play);
    a->busy = 0;
    a->done = 0;
}

static int ax_now(int i)
{
    const struct axis *a = &st.ax[i];

    return a->busy ? a->pos + (a->plus ? 1 : -1) * ax_head(a, a->done) : a->pos;
}

/* Остановить ось на ходу. Под st_mtx. */
static void ax_stop(int i)
{
    struct axis *a = &st.ax[i];

    if (!a->busy)
        return;
    hw(hal_ptz_stop(i));
    ax_finish(i, ax_done(a, i));
    a->target = a->pos;
}

/* ---------- состояние ---------- */

static int file_put(const char *path, const char *text, int do_sync)
{
    char tmp[160];
    int fd, n = strlen(text), rc = -1;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
        return -1;
    if (write(fd, text, n) == n && (!do_sync || fsync(fd) == 0))
        rc = 0;
    if (close(fd))
        rc = -1;
    if (rc == 0 && rename(tmp, path) == 0)
        return 0;
    unlink(tmp);
    return -1;
}

/* Ось встала: положение в /tmp (для перезапуска vrec) и на карту (для хоминга), если поменялось. Карта — с fsync,
 * это бывает дольше секунды: pos_save (под st_mtx) только готовит строку, пишет last_flush — уже без блокировки,
 * иначе проход (и команды, ptz_moving, ptz_pos) стоял бы за картой. Оба — только из потока PTZ. */
static int last_saved[2] = { -1, -1 }, last_pend[2];
static char last_buf[64];
static void pos_save(void)
{
    char buf[64];

    if (st.lost) {                      /* положение под сомнением: рестарт vrec — хоминг; на карту не писать */
        file_put(PTZ_POS, "lost\n", 0);
        return;
    }
    snprintf(buf, sizeof(buf), "%d %d %d %d\n", st.ax[PAN].pos, st.ax[TILT].pos, st.ax[PAN].max, st.ax[TILT].max);
    if (st.ax[PAN].play || st.ax[TILT].play) {  /* с какой стороны подошли: без этого после перезапуска положение неизвестно */
        char b[96];

        snprintf(b, sizeof(b), "%.*s %d %d %d %d\n", (int)strcspn(buf, "\n"), buf, st.ax[PAN].gap, st.ax[TILT].gap,
                 st.ax[PAN].play, st.ax[TILT].play);
        file_put(PTZ_POS, b, 0);
    } else {
        file_put(PTZ_POS, buf, 0);
    }
    if (pc.last && (st.ax[PAN].pos != last_saved[PAN] || st.ax[TILT].pos != last_saved[TILT])) {
        memcpy(last_buf, buf, sizeof(last_buf));
        last_pend[PAN] = st.ax[PAN].pos;
        last_pend[TILT] = st.ax[TILT].pos;
    }
}

static void last_flush(void)
{
    if (!last_buf[0] || st.lost)        /* lost: положение под сомнением — на карту не писать (без st_mtx: пишет
                                         * st.lost только этот поток) */
        return;
    if (file_put(pc.last, last_buf, 1) == 0) {
        last_saved[PAN] = last_pend[PAN];
        last_saved[TILT] = last_pend[TILT];
    } else {
        msg("ptz: cannot write %s: %s", pc.last, strerror(errno));
    }
    last_buf[0] = '\0';
}

/* Ход начался: положение в /tmp станет верным только когда ось встанет. */
static void pos_moving(void)
{
    file_put(PTZ_POS, "moving\n", 0);
}

/* Последнее положение с карты: 0 — есть и ход осей тот же. */
static int last_load(int *p, int *t)
{
    int a, b, mp, mt, rc = -1;
    FILE *f;

    if (!pc.last || !(f = fopen(pc.last, "r")))
        return -1;
    if (fscanf(f, "%d %d %d %d", &a, &b, &mp, &mt) == 4 && mp == st.ax[PAN].max && mt == st.ax[TILT].max) {
        *p = a;
        *t = b;
        last_saved[PAN] = a;
        last_saved[TILT] = b;
        rc = 0;
    }
    fclose(f);
    return rc;
}

/* Сохранённое положение годится, если драйвер не сбрасывался, ход осей и люфт те же. */
static int pos_load(void)
{
    int p, t, mp, mt, n, gp = 0, gt = 0, pp = 0, pt = 0;
    FILE *f = fopen(PTZ_POS, "r");

    if (!f)
        return -1;
    n = fscanf(f, "%d %d %d %d %d %d %d %d", &p, &t, &mp, &mt, &gp, &gt, &pp, &pt);
    fclose(f);
    if ((n != 4 && n != 8) || mp != st.ax[PAN].max || mt != st.ax[TILT].max || pp != st.ax[PAN].play ||
        pt != st.ax[TILT].play)
        return -1;
    st.ax[PAN].gap = clampi(gp, 0, pp);
    st.ax[TILT].gap = clampi(gt, 0, pt);
    st.ax[PAN].pos = st.ax[PAN].target = clampi(p, 0, mp);
    st.ax[TILT].pos = st.ax[TILT].target = clampi(t, 0, mt);
    return 0;
}

static void ax_json(struct json *j, int i, int range_deg)
{
    const struct axis *a = &st.ax[i];
    int now = clampi(ax_now(i), 0, a->max);     /* в хоминге счёт идёт с запасом */

    json_obj(j, ax_name[i]);
    json_int(j, "pos", now);
    json_int(j, "target", a->target);
    json_int(j, "max", a->max);
    json_int(j, "min_soft", lo(i));
    json_int(j, "max_soft", hi(i));
    json_bool(j, "moving", a->busy);
    json_num(j, "deg", a->max ? (double)now * range_deg / a->max : 0.0, 1);
    json_int(j, "range_deg", range_deg);
    json_end(j);
}

/* 0 — файл на месте; -1 — не записан (errno), на диске прежнее состояние. */
static int json_write(void)
{
    FILE *f = fopen(PTZ_JSON ".tmp", "w");
    struct json j;

    if (!f)
        return -1;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_int(&j, "pid", getpid());
    json_num(&j, "updated", now_sec(), 2);
    json_str_kv(&j, "state", st.state);
    json_bool(&j, "homed", st.homed);
    json_int(&j, "period", pc.period);
    ax_json(&j, PAN, pc.pan_deg);
    ax_json(&j, TILT, pc.tilt_deg);
    json_str_kv(&j, "error", st.error);
    json_bool(&j, "lost", st.lost);
    json_end(&j);
    fputc('\n', f);
    return file_commit(f, PTZ_JSON ".tmp", PTZ_JSON);
}

/* Слот «boot» из файла пресетов: 0 — есть, положение в *p, *t. */
static int preset_boot(int *p, int *t)
{
    char line[160];
    int boot = 0, n, a, b, rc = -1;
    FILE *f;

    if (!pc.presets || !(f = fopen(pc.presets, "r")))
        return -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "boot %d", &n) == 1)
            boot = n;
    rewind(f);
    while (boot > 0 && fgets(line, sizeof(line), f))
        if (sscanf(line, "%d %d %d", &n, &a, &b) == 3 && n == boot) {
            *p = a;
            *t = b;
            rc = 0;
        }
    fclose(f);
    if (rc == 0)
        msg("ptz: boot preset %d: pan %d, tilt %d", boot, *p, *t);
    return rc;
}

/* ---------- команды ---------- */

/* Сбой драйвера на первой фазе хоминга (в упоры): мог потеряться пуск или стоп хода — ось могла не дойти до упора, а счётчик
 * обнулили бы как в упоре. Фаза повторяется целиком (до HOME_RETRY раз): одиночная помеха (голова в упоре даёт помехи)
 * не теряет положение; сбой и на последней — lost. Только поток PTZ. */
#define HOME_RETRY 2
static int home_err, home_try;

static void home_begin(void)
{
    int i;

    st.homed = 0;
    st.homing = 1;
    st.lost = 0;
    st.state = "homing";
    pos_moving();                       /* убьют на хоминге — при старте снова хоминг */
    msg("ptz: homing: to the end stops (pan %d, tilt %d steps + %d %%)", st.ax[PAN].max, st.ax[TILT].max,
        HOME_EXTRA_PCT);
    for (i = 0; i < 2; i++) {
        ax_stop(i);
        int n = st.ax[i].max * (100 + HOME_EXTRA_PCT) / 100;    /* заведомо дальше любого места: до 0 — в упор */

        st.ax[i].gap = st.ax[i].play;   /* люфт — в том же запасе */
        st.ax[i].pos = n + st.ax[i].gap;
        hw(hal_ptz_set_pos(i, n));
        ax_start(i, -n);
    }
}

static void set_target(int i, int t)
{
    st.ax[i].target = clampi(t, lo(i), hi(i));
}

/* Разбор строки команды. Под st_mtx. */
static void command(char *line)
{
    char op[8] = "";
    int a = 0, b = 0, n, i;

    n = sscanf(line, "%7s %d %d", op, &a, &b);
    if (n < 1)
        return;
    if (st.homing) {
        msg("ptz: '%s' ignored: homing", line);
        return;
    }
    if (!strcmp(op, "stop")) {
        for (i = 0; i < 2; i++)
            ax_stop(i);
    } else if (!strcmp(op, "goto") && n == 3) {
        if (st.lost) {                  /* цель — от счётчика, которому нельзя верить: голова уехала бы не туда */
            msg("ptz: '%s' ignored: head position lost (motor driver error during a move), restart vrec to home", line);
            return;
        }
        if (a >= 0)
            set_target(PAN, a);
        if (b >= 0)
            set_target(TILT, b);
    } else if (!strcmp(op, "step") && n == 3) {
        set_target(PAN, st.ax[PAN].target + a);
        set_target(TILT, st.ax[TILT].target + b);
    } else if (!strcmp(op, "move") && n == 3) {
        int d[2] = { a, b };

        for (i = 0; i < 2; i++)
            if (d[i])
                set_target(i, d[i] > 0 ? hi(i) : lo(i));
    } else {
        msg("ptz: bad command '%s'", line);
        return;
    }
    /* новая цель по другую сторону от хода — остановить, следующий цикл поедет заново */
    for (i = 0; i < 2; i++) {
        struct axis *x = &st.ax[i];

        if (x->busy && (x->plus ? x->target < x->pos + x->n : x->target > x->pos - x->n)) {
            int t = x->target;

            ax_stop(i);
            x->target = t;
        }
    }
}

static int cmd_read(char *buf, size_t sz)
{
    FILE *f = fopen(PTZ_CMD, "r");

    if (!f)
        return 0;
    if (!fgets(buf, sz, f))
        buf[0] = '\0';
    fclose(f);
    unlink(PTZ_CMD);
    buf[strcspn(buf, "\r\n")] = '\0';
    return buf[0] != '\0';
}

/* ---------- поток ---------- */

static void *ptz_thread(void *arg)
{
    char line[64];
    double last_json = 0, probe_t = 0;
    int busy0, probe_fail, hw_quiet = 0;
    double hw_log = 0;
    int i, changed = 1, fresh;
    double wr_log = 0;
    const struct hal_ptz_cfg hc = { pc.pan_steps, pc.tilt_steps, pc.period };

    (void)arg;
    pthread_mutex_lock(&st_mtx);
    if (hal_ptz_init(&hc)) {
        snprintf(st.error, sizeof(st.error), "motors: %s", strerror(errno));
        st.state = "error";
        msg("ptz: %s, PTZ off", st.error);
        json_write();
        pthread_mutex_unlock(&st_mtx);
        return NULL;
    }
    fresh = hal_ptz_needs_homing();
    unlink(PTZ_CMD);
    if (!fresh && pos_load() == 0) {
        int p, t;

        for (i = 0; i < 2; i++)
            hw(hal_ptz_set_pos(i, st.ax[i].pos - st.ax[i].gap));
        st.homed = 1;
        st.state = "idle";
        msg("ptz: position from %s: pan %d, tilt %d, no homing", PTZ_POS, st.ax[PAN].pos, st.ax[TILT].pos);
        last_load(&p, &t);                              /* что уже на карте — не переписывать зря */
        pos_save();
    } else {
        msg("ptz: position unknown (%s), homing", fresh ? "motor driver just started" : "no valid " PTZ_POS);
        home_begin();
    }
    now_pub();
    pthread_mutex_unlock(&st_mtx);

    while (!quit) {
        pthread_mutex_lock(&st_mtx);
        hw_err = hw_ops = 0;
        busy0 = st.ax[PAN].busy || st.ax[TILT].busy;
        if (cmd_read(line, sizeof(line))) {
            command(line);
            changed = 1;
        }
        for (i = 0; i < 2; i++) {
            struct axis *a = &st.ax[i];

            if (!a->busy)
                continue;
            if (hw(hal_ptz_moving(i))) {    /* и при ошибке: ось считается едущей, положение — ниже */
                a->done = ax_done(a, i);
                continue;
            }
            ax_finish(i, ax_done(a, i));
            changed = 1;
        }
        /* Ошибка висит, а голова стоит — обмена нет, и ошибка не снялась бы до следующего хода. Опрашивать драйвер раз
         * в секунду, а если ход ждёт — в каждом проходе: прошло — ошибка снимается ниже. Ход при ошибке начинается
         * только после удачной проверки в этом же проходе: иначе сбой стоящей головы сошёл бы за сбой на ходу
         * (st.lost); пока драйвер не отвечает, команда ждёт. */
        probe_fail = 0;
        if (st.error[0] && !st.ax[PAN].busy && !st.ax[TILT].busy) {
            int wait = st.homing != 1 && (st.ax[PAN].pos != st.ax[PAN].target || st.ax[TILT].pos != st.ax[TILT].target);

            if (wait || now_sec() - probe_t >= 1.0) {
                probe_t = now_sec();
                probe_fail = hw(hal_ptz_moving(PAN)) < 0;
            } else {
                probe_fail = 1;         /* проверки не было: ход не начинать (его и нет — wait 0) */
            }
        }
        if (st.homing == 1 && !st.ax[PAN].busy && !st.ax[TILT].busy && home_err && home_try < HOME_RETRY) {
            home_try++;
            home_err = 0;
            msg("ptz: motor driver error during homing to the end stops, repeating (%d of %d)", home_try, HOME_RETRY);
            home_begin();
            changed = 1;
        } else if (st.homing == 1 && !st.ax[PAN].busy && !st.ax[TILT].busy) {
            if (home_err) {             /* и последний повтор со сбоем: упорам не верить */
                home_err = 0;
                st.lost = 1;
                last_buf[0] = '\0';
                pos_save();
                msg("ptz: motor driver error during homing to the end stops after %d repeats: head position is not trusted "
                    "until homing (restart vrec)", HOME_RETRY);
                changed = 1;
            }
            for (i = 0; i < 2; i++) {                           /* обе оси в упоре, зазор выбран в «−» */
                st.ax[i].pos = st.ax[i].gap = st.ax[i].play;
                hw(hal_ptz_set_pos(i, 0));
            }
            {
                int p = pc.home_pan < 0 ? st.ax[PAN].max / 2 : pc.home_pan;
                int t = pc.home_tilt < 0 ? st.ax[TILT].max * 64 / 100 : pc.home_tilt;

                if (preset_boot(&p, &t) && last_load(&p, &t) == 0)
                    msg("ptz: last position from %s: pan %d, tilt %d", pc.last, p, t);
                set_target(PAN, p);
                set_target(TILT, t);
            }
            st.homing = 2;
            msg("ptz: homing: at the end stops, going to pan %d, tilt %d", st.ax[PAN].target, st.ax[TILT].target);
        }
        if (st.homing != 1 && !probe_fail)
            for (i = 0; i < 2; i++)
                if (!st.ax[i].busy && st.ax[i].pos != st.ax[i].target) {
                    if (!st.ax[PAN].busy && !st.ax[TILT].busy)
                        pos_moving();
                    ax_start(i, st.ax[i].target - st.ax[i].pos);
                }
        if (st.ax[PAN].busy || st.ax[TILT].busy) {
            if (!st.homing)
                st.state = "moving";
        } else if (strcmp(st.state, "idle") &&
                   !(st.homing && (st.ax[PAN].pos != st.ax[PAN].target || st.ax[TILT].pos != st.ax[TILT].target))) {
            /* хоминг кончен, только когда доехал до цели: вторая фаза могла не начаться (ошибка драйвера, проверки в этом
             * проходе не было) — она начнётся на следующем, это ещё хоминг */
            if (st.homing)
                msg("ptz: homing done: pan %d, tilt %d", st.ax[PAN].pos, st.ax[TILT].pos);
            st.homing = 0;
            st.homed = 1;
            st.state = "idle";
            pos_save();
            changed = 1;
        }
        /* Сбой обмена, пока ось ехала (или её стартовали, останавливали) — и в хоминге тоже: пройденные шаги или
         * «стоп» могли потеряться — положению не верить до следующего хоминга (первая фаза хоминга — повтор, выше). Маски с @ закрывают весь кадр (osd.c),
         * зоны с пресетом и сдвигом не работают (ptz_pos), файл положения — «lost»: рестарт vrec сделает хоминг (больше
         * HOME_RETRY повторов в упоры не делаем: при сломанном драйвере голова билась бы в упоры без конца). Сбой при стоящей голове
         * положения не трогает. */
        if (hw_err && st.homing == 1) {
            home_err = 1;               /* первая фаза: повтор по её концу (выше), не lost */
        } else if (hw_err && !st.lost && (st.homing || busy0 || st.ax[PAN].busy || st.ax[TILT].busy)) {
            st.lost = 1;
            last_buf[0] = '\0';            /* ось могла встать в этом же проходе: её положение — не на карту */
            pos_save();
            msg("ptz: motor driver error during a move: head position is not trusted until homing (restart vrec)");
            changed = 1;
        }
        /* В поле — текущая ошибка; в логе — появление, смена и восстановление, но не чаще раза в 10 с (сбои
         * помехами идут сериями): между сообщениями — счёт. Нынешнее состояние — всегда в vrec.ptz.json. */
        if (hw_err) {
            char e[sizeof(st.error)];

            snprintf(e, sizeof(e), "motors: %s", strerror(hw_err));
            if (strcmp(e, st.error)) {
                snprintf(st.error, sizeof(st.error), "%s", e);
                if (msg_due(&hw_log, 10)) {
                    msg("ptz: %s%s", st.error, hw_quiet ? " (more errors and recoveries since the last message)" : "");
                    hw_quiet = 0;
                } else {
                    hw_quiet++;
                }
                changed = 1;
            }
        } else if (hw_ops && st.error[0]) {    /* обмен снова проходит: давний сбой не висит до перезапуска */
            if (msg_due(&hw_log, 10)) {
                msg("ptz: motors work again (was: %s)%s", st.error,
                    hw_quiet ? " (more errors and recoveries since the last message)" : "");
                hw_quiet = 0;
            } else {
                hw_quiet++;
            }
            st.error[0] = '\0';
            changed = 1;
        }
        if (hw_quiet && msg_due(&hw_log, 10)) {   /* смены без сообщения — дописать нынешнее состояние */
            if (st.error[0])
                msg("ptz: %s (%d driver changes since the last message)", st.error, hw_quiet);
            else
                msg("ptz: motors work (%d driver changes since the last message)", hw_quiet);
            hw_quiet = 0;
        }
        if (changed || ((st.ax[PAN].busy || st.ax[TILT].busy) && now_sec() - last_json >= 0.2)) {
            if (json_write() == 0) {
                changed = 0;
            } else if (msg_due(&wr_log, 10)) {      /* changed остаётся: следующий проход запишет снова */
                msg("ptz: cannot write %s (through .tmp): %s", PTZ_JSON, strerror(errno));
            }
            last_json = now_sec();
        }
        now_pub();
        pthread_mutex_unlock(&st_mtx);
        last_flush();                   /* карта — без блокировок */
        usleep(POLL_US);
    }

    /* выход: остановить моторы, положение сохранить */
    pthread_mutex_lock(&st_mtx);
    busy0 = st.ax[PAN].busy || st.ax[TILT].busy;
    hw_err = 0;
    for (i = 0; i < 2; i++)
        ax_stop(i);
    if (hw_err && busy0 && !st.lost) {     /* сбой при остановке на ходу: пройденное могло потеряться — как на ходу */
        st.lost = 1;
        last_buf[0] = '\0';
        msg("ptz: motor driver error while stopping a move: head position is not trusted, next start homes");
    }
    hal_ptz_deinit();
    if (st.homing)
        unlink(PTZ_POS);                /* хоминг не закончен — положение неизвестно */
    else
        pos_save();
    st.state = "off";
    json_write();
    now_pub();
    pthread_mutex_unlock(&st_mtx);
    last_flush();
    return NULL;
}

/* Идёт ли ход или хоминг: детектор движения (подсветка, 5.30) в это время кадр не судит. */
int ptz_moving(void)
{
    int m;

    pthread_mutex_lock(&st_mtx);
    m = st.homing || st.ax[0].busy || st.ax[1].busy;
    pthread_mutex_unlock(&st_mtx);
    return m;
}

int ptz_homing(void)
{
    int h;

    pthread_mutex_lock(&st_mtx);
    h = st.homing;
    pthread_mutex_unlock(&st_mtx);
    return h;
}

/* Голова стоит в известном положении (зоны с пресетом, zones.c). Сбой драйвера на ходу (st.lost) — положение неизвестно;
 * сбой при стоящей голове (st.error) положения не сбивает. */
int ptz_pos(int *pan, int *tilt)
{
    int ok;

    pthread_mutex_lock(&st_mtx);
    ok = th_on && st.homed && !st.homing && !st.lost && !st.ax[0].busy && !st.ax[1].busy;
    *pan = st.ax[PAN].pos;
    *tilt = st.ax[TILT].pos;
    pthread_mutex_unlock(&st_mtx);
    return ok;
}

/* Положение головы и на ходу (маски приватности за сценой, osd.c): -2 — хоминг, -1 — неизвестно (нет PTZ, хоминга
 * не было или сбой на ходу — st.lost: счётчику шагов верить нельзя), 0 — стоит, иначе биты едущих осей. Ошибка драйвера
 * на стоящей голове (st.error) положения не сбивает: ход после неудачной проверки не начнётся, а сбой
 * на ходу сразу даёт st.lost. Биты
 * едущих осей: 1 — pan, 2 — tilt; pan, tilt — шаги сейчас (на ходу — по счётчику HAL, раз в POLL_US). */
int ptz_now(int *pan, int *tilt)
{
    int r;

    pthread_mutex_lock(&now_mtx);       /* снимок прохода (now_pub), не st: проход потока PTZ не ждать */
    r = th_on ? now_snap.r : -1;
    *pan = now_snap.pan;
    *tilt = now_snap.tilt;
    pthread_mutex_unlock(&now_mtx);
    return r;
}

/* Кадр для привязки маски (npu.c, кадр редактора): с какого времени (now_sec) голова стоит; -1 — едет. Положение
 * неизвестно (нет PTZ, хоминг, lost) — 0: привязать маску всё равно нельзя, кадр нужен только смотреть. */
double ptz_still_since(void)
{
    double t;

    pthread_mutex_lock(&now_mtx);
    t = !th_on || now_snap.r < 0 ? 0 : now_snap.r > 0 ? -1 : now_snap.still_t;
    pthread_mutex_unlock(&now_mtx);
    return t;
}

int ptz_start(const struct ptz_cfg *c)
{
    pc = *c;
    st.ax[PAN].max = pc.pan_steps;
    st.ax[TILT].max = pc.tilt_steps;
    st.ax[PAN].play = pc.pan_backlash;
    st.ax[TILT].play = pc.tilt_backlash;
    quit = 0;
    if (pthread_create(&th, NULL, ptz_thread, NULL)) {
        msg("ptz: pthread_create failed");
        return -1;
    }
    th_on = 1;
    return 0;
}

void ptz_stop(void)
{
    if (!th_on)
        return;
    quit = 1;
    pthread_join(th, NULL);
    th_on = 0;
}
