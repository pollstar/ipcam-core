/*
 * PTZ: поворот и наклон головы (ROADMAP_SD 5.14, разбор чипа — ../../PTZ.md).
 *
 * Два шаговых мотора на TMI8150 по SPI (/dev/spidev3.0), EN/RESET чипа — GPIO224. Этот модуль — единственный
 * владелец чипа в vrec: импульс IR-cut (5.10, регистр 0x11) тоже идёт через tmi_ircut() под тем же мьютексом.
 *
 * Оси: pan — канал B (0x1X), 0x5 — по часовой; tilt — канал A (0x0X), 0x5 — вниз. Проверено на камере 2026-11-17.
 * Положение — в шагах от механического упора: pan 0 — упор против часовой, tilt 0 — нижний упор. Концевиков нет:
 * при старте хоминг — ход в упор с запасом (чип отсчитывает шаги и тогда, когда мотор стоит в упоре), затем выезд
 * в исходное. Положение хранится в /tmp/vrec.ptz.pos: после перезапуска vrec (EN чипа не сбрасывался) хоминга нет.
 * Перед каждым ходом файл помечается «moving»: процесс умер на ходу (kill -9, OOM, сторож 5.23) — положение
 * неизвестно, при старте хоминг. Последнее положение, где ось встала, пишется ещё и на карту (pc.last): после
 * хоминга (перезагрузка, смерть на ходу) голова едет в него. Исходное после хоминга: слот «boot» пресетов, иначе
 * последнее положение с карты, иначе середина.
 * Хоминг только этот, при старте: команды «home» нет. Мотор в упоре наводит помехи на MIPI, и на 25 fps (sensor.c)
 * VI терял кадры до перезапуска vrec (2 из 2, на 15 fps — 0 из 2, 2026-11-18); 25 fps ждёт конца хоминга (ptz_homing).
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
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/spi/spidev.h>

#include "core/ipcam.h"

#define TMI_EN_GPIO 224                 /* PH0 */
#define TMI_SPI "/dev/spidev3.0"
#define TMI_HZ 500000
#define PTZ_CMD "/tmp/vrec.ptz"
#define PTZ_JSON "/tmp/vrec.ptz.json"
#define PTZ_POS "/tmp/vrec.ptz.pos"
#define CNT_MOD 0x2000                  /* счётчик позиции чипа — 13 бит */
#define MAX_MOVE (CNT_MOD - 1)
#define POLL_US 20000
#define HOME_EXTRA_PCT 15               /* запас хода в упор при хоминге */
#define MARGIN 3                        /* программный предел — столько шагов не доезжать до упора */

/* регистры канала, смещение канала B — 0x10 */
#define R_GLOBAL 0x02
#define R_CLK 0x03
#define R_CTRL 0x04                     /* 3 — стоп, 0x83 — старт; бит 7 — едет */
#define R_MODE 0x05                     /* микрошаг (биты 6:4) | направление 0x5 / 0xA */
#define R_PERIOD 0x06
#define R_POS_LO 0x08
#define R_POS_HI 0x09
#define R_TGT_LO 0x0B
#define R_TGT_HI 0x0C
#define R_IRCUT 0x11

enum { PAN, TILT };
static const char *const ax_name[2] = { "pan", "tilt" };
static const int ax_base[2] = { 0x10, 0x00 };
static const int ax_plus05[2] = { 1, 0 };   /* «+» оси идёт режимом 0x5: pan по часовой — да, tilt вверх — нет */

static struct ptz_cfg pc;
static pthread_mutex_t tmi_mtx = PTHREAD_MUTEX_INITIALIZER;    /* транзакции SPI и tmi_fd */
static int tmi_fd = -1;

struct axis {
    int max;                            /* полный ход между упорами, шагов */
    int pos;                            /* положение, когда ось стоит; на ходу — начало хода */
    int target;
    int busy, n, plus;                  /* идёт ход на n шагов, plus — в сторону «+» */
    int done;                           /* пройдено шагов (на ходу — по счётчику чипа) */
};
static struct {
    struct axis ax[2];
    const char *state;                  /* off, homing, moving, idle, error */
    int homed, homing;                  /* homing: 1 — в упор, 2 — выезд в исходное */
    int lost;                           /* сбой SPI на ходу: положению не верить до хоминга (рестарт vrec) */
    char error[120];
} st = { .state = "off" };
static pthread_mutex_t st_mtx = PTHREAD_MUTEX_INITIALIZER;     /* st: поток PTZ пишет (и сам печатает JSON), читают ptz_moving, ptz_homing, ptz_pos */
static pthread_t th;
static int th_on;
static volatile int quit;

/* ---------- TMI8150 ---------- */

static int sysfs_put(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY), rc = -1;

    if (fd < 0)
        return -1;
    if (write(fd, val, strlen(val)) == (ssize_t)strlen(val))
        rc = 0;
    close(fd);
    return rc;
}

static int en_get(void)
{
    char c = 0;
    int fd = open("/sys/class/gpio/gpio224/value", O_RDONLY);

    if (fd < 0)
        return -1;
    if (read(fd, &c, 1) != 1)
        c = 0;
    close(fd);
    return c == '1';
}

/* Включить чип (EN high) и открыть SPI. Под tmi_mtx. 1 — чип только что вышел из сброса. */
static int tmi_open(int *fresh)
{
    uint8_t mode = SPI_MODE_0, bits = 8;
    uint32_t hz = TMI_HZ;

    *fresh = 0;
    if (en_get() != 1) {
        if (access("/sys/class/gpio/gpio224", F_OK))
            sysfs_put("/sys/class/gpio/export", "224");
        if (sysfs_put("/sys/class/gpio/gpio224/direction", "high")) {
            msg("ptz: gpio %d: %s", TMI_EN_GPIO, strerror(errno));
            return -1;
        }
        usleep(10000);
        *fresh = 1;
    }
    if (tmi_fd >= 0)
        return 0;
    if ((tmi_fd = open(TMI_SPI, O_RDWR)) < 0) {
        msg("ptz: %s: %s", TMI_SPI, strerror(errno));
        return -1;
    }
    if (ioctl(tmi_fd, SPI_IOC_WR_MODE, &mode) < 0 || ioctl(tmi_fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 ||
        ioctl(tmi_fd, SPI_IOC_WR_MAX_SPEED_HZ, &hz) < 0) {
        msg("ptz: %s setup: %s", TMI_SPI, strerror(errno));
        close(tmi_fd);
        tmi_fd = -1;
        return -1;
    }
    return 0;
}

static int xfer(uint8_t a, uint8_t b, uint8_t *rx1)
{
    uint8_t tx[2] = { a, b }, rx[2] = { 0, 0 };
    struct spi_ioc_transfer t;

    memset(&t, 0, sizeof(t));
    t.tx_buf = (uintptr_t)tx;
    t.rx_buf = (uintptr_t)rx;
    t.len = 2;
    t.speed_hz = TMI_HZ;
    t.bits_per_word = 8;
    if (ioctl(tmi_fd, SPI_IOC_MESSAGE(1), &t) < 0)
        return -1;
    if (rx1)
        *rx1 = rx[1];
    return 0;
}

/* Под tmi_mtx. Ошибки копятся в tmi_err, проверяются после серии; tmi_ops — сколько обменов в серии. */
static int tmi_err, tmi_ops;
static void wr(uint8_t reg, uint8_t val)
{
    tmi_ops++;
    if (xfer(reg | 0x80, val, NULL))
        tmi_err = errno;
}

static uint8_t rd(uint8_t reg)
{
    uint8_t v = 0;

    tmi_ops++;
    if (xfer(reg, 0, &v))
        tmi_err = errno;
    return v;
}

/* TMI8150_init и инициализация моторов стока (PTZ.md). Под tmi_mtx. */
static void tmi_init(void)
{
    static const uint8_t zero[] = { 0x0B, 0x0C, 0x08, 0x09, 0x1B, 0x1C, 0x18, 0x19 };
    unsigned i;

    wr(R_GLOBAL, rd(R_GLOBAL));
    usleep(10000);
    wr(R_GLOBAL, rd(R_GLOBAL));
    usleep(10000);
    for (i = 0; i < sizeof(zero); i++)
        wr(zero[i], 0);
    wr(0x04, 7);
    wr(0x06, 3);
    wr(0x14, 7);
    wr(0x16, 3);
    wr(0x07, 0x80);
    wr(0x0A, 0x80);
    wr(0x17, 0x80);
    wr(0x1A, 0x80);
    wr(R_CLK, 0x1D);
    wr(R_GLOBAL, rd(R_GLOBAL) | 2);
}

/* Импульс на мост IR-cut, как aw_set_ir стока (вызывается из light.c, 5.10). Держит чип 200 мс. */
int tmi_ircut(int night)
{
    int fresh, rc = -1;

    pthread_mutex_lock(&tmi_mtx);
    if (tmi_open(&fresh))
        goto out;
    tmi_err = 0;
    wr(R_IRCUT, night ? 0x84 : 0x88);
    wr(R_GLOBAL, 0x8B);
    usleep(200000);
    wr(R_IRCUT, 0x08);
    rc = tmi_err ? -1 : 0;
    if (rc)
        msg("ir: IR-cut over SPI: %s", strerror(tmi_err));
out:
    pthread_mutex_unlock(&tmi_mtx);
    return rc;
}

static void ch_stop(int b)
{
    wr(b + R_TGT_LO, 0);
    wr(b + R_TGT_HI, 0);
    wr(b + R_POS_LO, 0);
    wr(b + R_POS_HI, 0);
    wr(b + R_CTRL, 3);
}

/* Пройдено шагов текущего хода оси i по счётчику чипа: 0x5 — от 0 вверх, 0xA — от 0x2000 вниз.
 * Сразу после старта в 0xA счётчик ещё 0 — это «0 пройдено». Под tmi_mtx. */
static int ch_done(const struct axis *a, int i)
{
    int b = ax_base[i], c = rd(b + R_POS_LO) | rd(b + R_POS_HI) << 8;
    int d = a->plus == ax_plus05[i] ? c : (CNT_MOD - c) % CNT_MOD;

    return d > a->n ? a->n : d;
}

/* ---------- оси ---------- */

static int lo(int i) { (void)i; return MARGIN; }
static int hi(int i) { return st.ax[i].max - MARGIN; }

static int clampi(int v, int a, int b) { return v < a ? a : v > b ? b : v; }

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

/* Снимок для ptz_now: поток PTZ держит st_mtx весь проход (SPI, в конце хоминга — чтение с карты), а ptz_now зовут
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

/* Начать ход оси на delta шагов (без пределов — их проверяет вызывающий). Под st_mtx и tmi_mtx. */
static void ax_start(int i, int delta)
{
    struct axis *a = &st.ax[i];
    int b = ax_base[i], n = abs(delta), plus = delta > 0, use05 = plus == ax_plus05[i];

    ev_pend = 1;                        /* разбудить — после now_pub: проснувшийся поток OSD увидит ход в снимке */
    if (n > MAX_MOVE)
        n = MAX_MOVE;
    a->busy = 1;
    a->n = n;
    a->plus = plus;
    a->done = 0;
    ch_stop(b);
    wr(b + R_PERIOD, pc.period);
    wr(b + R_MODE, use05 ? 0x05 : 0x0A);
    wr(b + R_TGT_LO, (use05 ? n : CNT_MOD - n) & 0xff);
    wr(b + R_TGT_HI, ((use05 ? n : CNT_MOD - n) >> 8) & 0xff);
    wr(b + R_CTRL, 0x03);
    wr(b + R_CTRL, 0x83);
    wr(R_GLOBAL, 0x8B);
}

/* Ход закончен или прерван: положение = начало ± пройдено. */
static void ax_finish(int i, int done)
{
    struct axis *a = &st.ax[i];

    a->pos += a->plus ? done : -done;
    a->busy = 0;
    a->done = 0;
}

static int ax_now(int i)
{
    const struct axis *a = &st.ax[i];

    return a->busy ? a->pos + (a->plus ? a->done : -a->done) : a->pos;
}

/* Остановить ось на ходу. Под st_mtx и tmi_mtx. */
static void ax_stop(int i)
{
    struct axis *a = &st.ax[i];
    int done;

    if (!a->busy)
        return;
    done = ch_done(a, i);
    ch_stop(ax_base[i]);
    ax_finish(i, done);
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
    file_put(PTZ_POS, buf, 0);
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

/* Сохранённое положение годится, если чип не сбрасывался и ход осей тот же. */
static int pos_load(void)
{
    int p, t, mp, mt;
    FILE *f = fopen(PTZ_POS, "r");

    if (!f)
        return -1;
    if (fscanf(f, "%d %d %d %d", &p, &t, &mp, &mt) != 4)
        mp = -1;
    fclose(f);
    if (mp != st.ax[PAN].max || mt != st.ax[TILT].max)
        return -1;
    st.ax[PAN].pos = st.ax[PAN].target = clampi(p, 0, mp);
    st.ax[TILT].pos = st.ax[TILT].target = clampi(t, 0, mt);
    return 0;
}

static void ax_json(struct json *j, int i, int range_deg)
{
    const struct axis *a = &st.ax[i];
    int now = ax_now(i);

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

/* Сбой SPI на первой фазе хоминга (в упоры): мог потеряться пуск или стоп хода — ось могла не дойти до упора, а счётчик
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
        st.ax[i].pos = 0;               /* до упора: положение неизвестно, считаем от 0 вниз */
        ax_start(i, -(st.ax[i].max * (100 + HOME_EXTRA_PCT) / 100));
    }
}

static void set_target(int i, int t)
{
    st.ax[i].target = clampi(t, lo(i), hi(i));
}

/* Разбор строки команды. Под st_mtx и tmi_mtx. */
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
            msg("ptz: '%s' ignored: head position lost (SPI error during a move), restart vrec to home", line);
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
    int busy0, probe_fail, spi_quiet = 0;
    double spi_log = 0;
    int i, changed = 1, fresh;
    double wr_log = 0;

    (void)arg;
    pthread_mutex_lock(&tmi_mtx);
    pthread_mutex_lock(&st_mtx);
    tmi_err = 0;
    if (tmi_open(&fresh) == 0)
        tmi_init();
    if (tmi_fd < 0 || tmi_err) {
        snprintf(st.error, sizeof(st.error), "TMI8150: %s", strerror(tmi_err ? tmi_err : errno));
        st.state = "error";
        msg("ptz: %s, PTZ off", st.error);
        json_write();
        pthread_mutex_unlock(&st_mtx);
        pthread_mutex_unlock(&tmi_mtx);
        return NULL;
    }
    unlink(PTZ_CMD);
    if (!fresh && pos_load() == 0) {
        int p, t;

        st.homed = 1;
        st.state = "idle";
        msg("ptz: position from %s: pan %d, tilt %d, no homing", PTZ_POS, st.ax[PAN].pos, st.ax[TILT].pos);
        last_load(&p, &t);                              /* что уже на карте — не переписывать зря */
        pos_save();
    } else {
        msg("ptz: position unknown (%s), homing", fresh ? "chip was in reset" : "no valid " PTZ_POS);
        home_begin();
    }
    now_pub();
    pthread_mutex_unlock(&st_mtx);
    pthread_mutex_unlock(&tmi_mtx);

    while (!quit) {
        pthread_mutex_lock(&tmi_mtx);
        pthread_mutex_lock(&st_mtx);
        tmi_err = tmi_ops = 0;
        busy0 = st.ax[PAN].busy || st.ax[TILT].busy;
        if (cmd_read(line, sizeof(line))) {
            command(line);
            changed = 1;
        }
        for (i = 0; i < 2; i++) {
            struct axis *a = &st.ax[i];

            if (!a->busy)
                continue;
            if (rd(ax_base[i] + R_CTRL) & 0x80) {
                a->done = ch_done(a, i);
                continue;
            }
            ax_finish(i, a->n);
            changed = 1;
        }
        /* Ошибка висит, а голова стоит — обмена нет, и ошибка не снялась бы до следующего хода. Читать регистр раз
         * в секунду, а если ход ждёт — в каждом проходе: прошло — ошибка снимается ниже. Ход при ошибке начинается
         * только после удачной проверки в этом же проходе: иначе сбой стоящей головы сошёл бы за сбой на ходу
         * (st.lost); пока SPI не отвечает, команда ждёт. */
        probe_fail = 0;
        if (st.error[0] && !st.ax[PAN].busy && !st.ax[TILT].busy) {
            int wait = st.homing != 1 && (st.ax[PAN].pos != st.ax[PAN].target || st.ax[TILT].pos != st.ax[TILT].target);

            if (wait || now_sec() - probe_t >= 1.0) {
                probe_t = now_sec();
                rd(ax_base[PAN] + R_CTRL);
                probe_fail = tmi_err != 0;
            } else {
                probe_fail = 1;         /* проверки не было: ход не начинать (его и нет — wait 0) */
            }
        }
        if (st.homing == 1 && !st.ax[PAN].busy && !st.ax[TILT].busy && home_err && home_try < HOME_RETRY) {
            home_try++;
            home_err = 0;
            msg("ptz: SPI error during homing to the end stops, repeating (%d of %d)", home_try, HOME_RETRY);
            home_begin();
            changed = 1;
        } else if (st.homing == 1 && !st.ax[PAN].busy && !st.ax[TILT].busy) {
            if (home_err) {             /* и последний повтор со сбоем: упорам не верить */
                home_err = 0;
                st.lost = 1;
                last_buf[0] = '\0';
                pos_save();
                msg("ptz: SPI error during homing to the end stops after %d repeats: head position is not trusted "
                    "until homing (restart vrec)", HOME_RETRY);
                changed = 1;
            }
            for (i = 0; i < 2; i++)
                st.ax[i].pos = 0;       /* обе оси в упоре */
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
            /* хоминг кончен, только когда доехал до цели: вторая фаза могла не начаться (ошибка SPI, проверки в этом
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
         * HOME_RETRY повторов в упоры не делаем: при сломанном SPI голова билась бы в упоры без конца). Сбой при стоящей голове
         * (импульс IR-cut) положения не трогает. */
        if (tmi_err && st.homing == 1) {
            home_err = 1;               /* первая фаза: повтор по её концу (выше), не lost */
        } else if (tmi_err && !st.lost && (st.homing || busy0 || st.ax[PAN].busy || st.ax[TILT].busy)) {
            st.lost = 1;
            last_buf[0] = '\0';            /* ось могла встать в этом же проходе: её положение — не на карту */
            pos_save();
            msg("ptz: SPI error during a move: head position is not trusted until homing (restart vrec)");
            changed = 1;
        }
        /* В поле — текущая ошибка; в логе — появление, смена и восстановление, но не чаще раза в 10 с (сбои
         * помехами идут сериями): между сообщениями — счёт. Нынешнее состояние — всегда в vrec.ptz.json. */
        if (tmi_err) {
            char e[sizeof(st.error)];

            snprintf(e, sizeof(e), "SPI: %s", strerror(tmi_err));
            if (strcmp(e, st.error)) {
                snprintf(st.error, sizeof(st.error), "%s", e);
                if (msg_due(&spi_log, 10)) {
                    msg("ptz: %s%s", st.error, spi_quiet ? " (more SPI errors and recoveries since the last message)" : "");
                    spi_quiet = 0;
                } else {
                    spi_quiet++;
                }
                changed = 1;
            }
        } else if (tmi_ops && st.error[0]) {    /* обмен снова проходит: давний сбой не висит до перезапуска */
            if (msg_due(&spi_log, 10)) {
                msg("ptz: SPI works again (was: %s)%s", st.error,
                    spi_quiet ? " (more SPI errors and recoveries since the last message)" : "");
                spi_quiet = 0;
            } else {
                spi_quiet++;
            }
            st.error[0] = '\0';
            changed = 1;
        }
        if (spi_quiet && msg_due(&spi_log, 10)) {   /* смены без сообщения — дописать нынешнее состояние */
            if (st.error[0])
                msg("ptz: %s (%d SPI changes since the last message)", st.error, spi_quiet);
            else
                msg("ptz: SPI works (%d SPI changes since the last message)", spi_quiet);
            spi_quiet = 0;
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
        pthread_mutex_unlock(&tmi_mtx);
        last_flush();                   /* карта — без блокировок */
        usleep(POLL_US);
    }

    /* выход: остановить моторы, положение сохранить */
    pthread_mutex_lock(&tmi_mtx);
    pthread_mutex_lock(&st_mtx);
    busy0 = st.ax[PAN].busy || st.ax[TILT].busy;
    tmi_err = 0;
    for (i = 0; i < 2; i++)
        ax_stop(i);
    if (tmi_err && busy0 && !st.lost) {     /* сбой при остановке на ходу: пройденное могло потеряться — как на ходу */
        st.lost = 1;
        last_buf[0] = '\0';
        msg("ptz: SPI error while stopping a move: head position is not trusted, next start homes");
    }
    if (st.homing)
        unlink(PTZ_POS);                /* хоминг не закончен — положение неизвестно */
    else
        pos_save();
    st.state = "off";
    json_write();
    now_pub();
    pthread_mutex_unlock(&st_mtx);
    pthread_mutex_unlock(&tmi_mtx);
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

/* Голова стоит в известном положении (зоны с пресетом, zones.c). Сбой SPI на ходу (st.lost) — положение неизвестно;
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
 * не было или сбой на ходу — st.lost: счётчику шагов верить нельзя), 0 — стоит, иначе биты едущих осей. Ошибка чипа
 * на стоящей голове (st.error, импульс IR-cut) положения не сбивает: ход после неудачной проверки не начнётся, а сбой
 * на ходу сразу даёт st.lost. Биты
 * едущих осей: 1 — pan, 2 — tilt; pan, tilt — шаги сейчас (на ходу — по счётчику чипа, раз в POLL_US). */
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
