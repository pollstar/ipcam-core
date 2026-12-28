/* Контроль зон (ROADMAP_SD 5.15): движение и люди в заданных многоугольниках кадра.
 *
 * Зоны — в ZONES_CONF (custom/app/zones.conf, пишет HTTP API, формат — zones_parse ниже). Точки — в % кадра
 * сенсора без зума, как маски приватности (osd.c) и кадр NPU. Файл перечитывается на ходу (по mtime, раз в секунду).
 *
 * Движение — карта от hal_motion (record_thread() в record.c): кадр делится на сетку
 * MS_COLS × MS_ROWS, в каждой ячейке — уровень движения 0..5, который выставила платформа
 * (на V851SE — по счётчикам макроблоков MotionSearch кодера, на ST426 — по bgm.ko). Здесь
 * уровни только сравниваются с чувствительностью зоны. Ячейка входит в зону, если её центр
 * (через кроп зума — в кадре без зума) внутри многоугольника.
 *
 * Люди — рамки NPU (npu.c → zones_boxes): человек в зоне, если внутри точка «ноги» (середина нижней стороны рамки).
 * Рамка у нижнего края кадра обрезана — ноги ниже кадра: точка берётся на FEET_MAX, иначе она лежала бы на границе зоны,
 * нарисованной до низа, и человек вплотную к камере в неё не попадал бы.
 *
 * Событие зоны: срабатывание (по режиму: motion — в зоне движутся не меньше need ячеек min_frames кадров подряд;
 * person — в зоне человек; motion+person — человек и движение не старше BOTH_WINDOW) начинает событие, если
 * после конца прошлого прошло cooldown с; конец — через hold с без срабатываний. В начале — строка в логе, фото
 * (photo=1), запись по событию (rec_mode=2, event.c), запись в EVENTS_JSON; в конце — строка в логе.
 *
 * Детектор глушится, пока кадр меняется сам (zones_mute): старт конвейера, ход PTZ и PTZ_GRACE после, шаги зума,
 * переключение ламп и профиля ISP. Зона основного сенсора с @pan,tilt едет за сценой при повороте головы:
 * сдвиг — (положение − at) × kx, ky (ptz_pan_shift, ptz_tilt_shift в vrec.conf, замер 2026-11-19). Ход PTZ глушит оба сенсора — моторы трясут корпус, и gun тоже видит сдвиг. Зона основного сенсора с пресетом PTZ (1..8) действует, только когда голова
 * стоит в этом пресете (и на его ступени зума), иначе выключена.
 *
 * Состояние — ZONES_JSON раз в WRITE_SEC: сетка (уровень движения каждой ячейки), кроп зума, зоны.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


#include "core/ipcam.h"

#define ZONES_MAX 8
#define ZONE_PTS 8
#define ZONE_NAME 48
#define EVENTS_MAX 50
#define CELLS (MS_COLS * MS_ROWS)
#define PERSON_HOLD 1.5                 /* с: человек «в зоне» после прогона NPU, где его ноги были в ней */
#define FEET_MAX 0.97f                  /* точка «ноги» не ниже этой доли кадра сенсора */
#define MOTION_FRESH 0.5                /* с: движение (min_frames подряд) считается текущим */
#define BOTH_WINDOW 2.0                 /* motion+person: движение не старше */
#define PTZ_GRACE 3.0                   /* с после хода PTZ */
#define START_MUTE 3.0                  /* с после первого кадра конвейера: AE, баланс белого */
#define WRITE_SEC 0.5
#define PRESET_TOL 2                    /* шагов: голова «в пресете» */
#define ZONES_JSON "/tmp/vrec.zones.json"
#define EVENTS_JSON "/tmp/vrec.events.json"
#define ONVIF_EV_DIR "/tmp/onvif/events" /* 5.38: файл-флаг есть — событие ONVIF идёт (custom/onvif.sh, onvif_notify_server) */

enum { Z_MOTION, Z_PERSON, Z_BOTH };
static const char *const mode_name[] = { "motion", "person", "motion+person" };
static const char *const src_name[] = { "main", "gun" };

/* Чувствительность 1..5: пороги долей (%) intra+large_mv, intra+large+small, large_sad и ячеек в зоне по умолчанию.
 * 3 — пороги кодера (sample_MotionDetect). */
/* Сколько ячеек зоны должно шевелиться при каждой чувствительности (1..5).
 * Пороги, по которым ячейка получает уровень, — в HAL: платформа мерит в своих единицах
 * (MotionSearch кодера, bgm.ko), сравнивать их между платформами нельзя. */
static const struct { int cells; } SENS[5] = { { 3 }, { 2 }, { 2 }, { 1 }, { 1 } };

struct zone {
    int src, on, mode, sens, preset;
    int np;
    float px[ZONE_PTS], py[ZONE_PTS];   /* доли кадра без зума при положении головы at_pan, at_tilt */
    float ex[ZONE_PTS], ey[ZONE_PTS];   /* то же сейчас: сдвинуто вслед за сценой (поворот головы) */
    int at, at_pan, at_tilt;            /* at — положение, при котором нарисована (только main с PTZ) */
    float ox, oy;                       /* сдвиг ex - px */
    char name[ZONE_NAME];
    /* пресет из ptz.conf */
    int p_ok, p_pan, p_tilt, p_zoom;
    /* состояние */
    unsigned char in[CELLS];            /* ячейки сетки внутри зоны при текущем кропе */
    int ncell, cells, run, valid, warned;
    double motion_t, person_t, trig_t, start_t, end_t, seen_t;
    int active, peak, person, supp_on, ev;   /* ev — индекс события в кольце, -1 — нет */
    unsigned long count, suppressed;
};

struct event {
    unsigned id;
    int zone, src, peak, person, active;
    time_t wall;                        /* начало, время на часах */
    double start, dur;
    char name[ZONE_NAME];
    char photo[160];
};

static struct {
    pthread_mutex_t mtx;
    int on;                             /* zones_start прошёл */
    struct zone z[ZONES_MAX];
    int nz;
    int min_frames, hold, cooldown, photo, min_cells;
    char error[160];                    /* ошибка zones.conf */
    time_t conf_mtime, ptz_mtime;
    off_t conf_size;
    int conf_seen;                      /* файл был (0 — нет файла) */
    float view[2][4];                   /* кроп кодера в долях кадра без зума */
    float sens_fr[2][4];                /* кадр текущего сенсора (NPU) в долях кадра без зума */
    int geom_dirty;
    unsigned char lv[2][CELLS];         /* уровень движения ячейки: 0 — нет, 1..5 — видно уже с этой чувствительности */
    double frame_t[2], mute_until[2];
    int started[2];
    struct event ev[EVENTS_MAX];
    int ev_head, ev_n;                  /* кольцо: ev_head — следующий слот */
    unsigned ev_id;
    int ev_dirty;
    double write_t, check_t;
    const char *conf, *presets;
    int rec_mode;
    float kx, ky;                       /* сдвиг сцены в кадре на шаг pan / tilt, доли кадра; 0 — зоны не едут */
    int pos_ok, pan, tilt;              /* последнее положение головы, когда она стояла */
} zs = {
    .mtx = PTHREAD_MUTEX_INITIALIZER, .min_frames = 2, .hold = 5, .cooldown = 10, .photo = 1,
    .view = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 } }, .sens_fr = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 } },
};

/* ---------- файл зон ---------- */

static int inside(const struct zone *z, float x, float y)
{
    int c = 0;

    for (int i = 0, j = z->np - 1; i < z->np; j = i++)
        if ((z->ey[i] > y) != (z->ey[j] > y) &&
            x < (z->ex[j] - z->ex[i]) * (y - z->ey[i]) / (z->ey[j] - z->ey[i]) + z->ex[i])
            c = !c;
    return c;
}

/* Зона вслед за сценой: голова повернулась от at_pan, at_tilt — многоугольник сдвигается на столько же долей
 * кадра (линейно: дисторсия объектива у краёв не учитывается). Под zs.mtx. 1 — сдвиг изменился. */
static int zone_follow(struct zone *z)
{
    float ox = 0, oy = 0;

    if (z->at && zs.pos_ok) {
        ox = (zs.pan - z->at_pan) * zs.kx;
        oy = (zs.tilt - z->at_tilt) * zs.ky;
    }
    if (ox == z->ox && oy == z->oy && z->ex[0] == z->px[0] + ox)
        return 0;
    z->ox = ox;
    z->oy = oy;
    for (int i = 0; i < z->np; i++) {
        z->ex[i] = z->px[i] + ox;
        z->ey[i] = z->py[i] + oy;
    }
    return 1;
}

static int name_ok(const char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == '"' || *s == '\\' || *s == '{' || *s == '}')
            return 0;
    return 1;
}

static int parse_int(const char *s, int lo, int hi, int *v)
{
    char *e;
    long n = strtol(s, &e, 10);

    if (!*s || *e || n < lo || n > hi)
        return -1;
    *v = (int)n;
    return 0;
}

/* «x,y;x,y;...» в % → доли. */
static int parse_points(char *s, struct zone *z)
{
    char *save = NULL, *t;

    z->np = 0;
    for (t = strtok_r(s, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *e;
        double x = strtod(t, &e), y;

        if (*e != ',' || z->np >= ZONE_PTS)
            return -1;
        y = strtod(e + 1, &e);
        if (*e || x < 0 || x > 100 || y < 0 || y > 100)
            return -1;
        z->px[z->np] = (float)(x / 100);
        z->py[z->np] = (float)(y / 100);
        z->np++;
    }
    return z->np >= 3 ? 0 : -1;
}

/* Разбор zones.conf. Строки (# — комментарий):
 *   min_frames N   1..25    кадров подряд с движением в зоне
 *   hold N         1..600   с без срабатываний — конец события
 *   cooldown N     0..3600  с после конца события, пока новое в этой зоне не начинается
 *   photo 0|1               фото в начале события
 *   min_cells N    0..144   ячеек с движением в зоне; 0 — по чувствительности зоны
 *   zone <main|gun> <on 0|1> <motion|person|motion+person> <чувствительность 1..5> <пресет 0..8> [@pan,tilt] <x,y;x,y;...> [имя]
 * Точки — % кадра без зума, 3..8 точек; @pan,tilt (только main) — положение головы в шагах, при котором они заданы:
 * при повороте зона едет вслед за сценой (zone_follow), без него стоит на месте кадра; имя — до 47 байт UTF-8 без " \ { }. Зон — до 8.
 * Итог — 0; иначе -1 и err. */
static int zones_parse(FILE *f, struct zone *z, int *nz, int set[5], char *err, size_t elen)
{
    char line[512];
    int ln = 0;

    *nz = 0;
    while (fgets(line, sizeof(line), f)) {
        char *k, *v, *save = NULL;
        int iv;

        ln++;
        if (!strchr(line, '\n') && strlen(line) == sizeof(line) - 1) {  /* иначе хвост разобрался бы как строка */
            snprintf(err, elen, "line %d: longer than %d bytes", ln, (int)sizeof(line) - 2);
            return -1;
        }
        line[strcspn(line, "\r\n")] = '\0';
        k = strtok_r(line, " \t", &save);
        if (!k || k[0] == '#')
            continue;
        if (strcmp(k, "zone")) {
            static const char *const keys[] = { "min_frames", "hold", "cooldown", "photo", "min_cells" };
            static const int lo[] = { 1, 1, 0, 0, 0 }, hi[] = { 25, 600, 3600, 1, CELLS };
            int i;

            v = strtok_r(NULL, " \t", &save);
            for (i = 0; i < 5 && strcmp(k, keys[i]); i++)
                ;
            if (i == 5) {
                snprintf(err, elen, "line %d: unknown key '%s'", ln, k);
                return -1;
            }
            if (!v || parse_int(v, lo[i], hi[i], &iv)) {
                snprintf(err, elen, "line %d: %s: need %d..%d", ln, k, lo[i], hi[i]);
                return -1;
            }
            set[i] = iv;
            continue;
        }
        {
            struct zone *n = &z[*nz];
            char *f_src = strtok_r(NULL, " \t", &save), *f_on = strtok_r(NULL, " \t", &save);
            char *f_mode = strtok_r(NULL, " \t", &save), *f_sens = strtok_r(NULL, " \t", &save);
            char *f_pre = strtok_r(NULL, " \t", &save), *f_pts = strtok_r(NULL, " \t", &save), *f_at = NULL;
            char *f_name;

            if (f_pts && f_pts[0] == '@') {     /* @pan,tilt — положение головы, при котором зона нарисована */
                f_at = f_pts + 1;
                f_pts = strtok_r(NULL, " \t", &save);
            }
            f_name = save ? save + strspn(save, " \t") : NULL;

            if (*nz >= ZONES_MAX) {
                snprintf(err, elen, "line %d: more than %d zones", ln, ZONES_MAX);
                return -1;
            }
            memset(n, 0, sizeof(*n));
            n->ev = -1;
            if (!f_pts) {
                snprintf(err, elen, "line %d: zone <main|gun> <0|1> <mode> <sensitivity> <preset> <points> [name]", ln);
                return -1;
            }
            if (!strcmp(f_src, "main"))
                n->src = 0;
            else if (!strcmp(f_src, "gun"))
                n->src = 1;
            else {
                snprintf(err, elen, "line %d: sensor '%s' (main or gun)", ln, f_src);
                return -1;
            }
            if (parse_int(f_on, 0, 1, &n->on)) {
                snprintf(err, elen, "line %d: on: 0 or 1", ln);
                return -1;
            }
            for (n->mode = 0; n->mode < 3 && strcmp(f_mode, mode_name[n->mode]); n->mode++)
                ;
            if (n->mode == 3) {
                snprintf(err, elen, "line %d: mode '%s' (motion, person or motion+person)", ln, f_mode);
                return -1;
            }
            if (parse_int(f_sens, 1, 5, &n->sens)) {
                snprintf(err, elen, "line %d: sensitivity: 1..5", ln);
                return -1;
            }
            if (parse_int(f_pre, 0, 8, &n->preset) || (n->src == 1 && n->preset)) {
                snprintf(err, elen, "line %d: preset: 0..8 (gun: 0, it does not turn)", ln);
                return -1;
            }
            if (f_at) {
                char *e;

                n->at_pan = (int)strtol(f_at, &e, 10);
                if (*e == ',')
                    n->at_tilt = (int)strtol(e + 1, &e, 10);
                if (*e || f_at[0] == ',' || n->src != 0 || n->at_pan < 0 || n->at_pan > 8191 || n->at_tilt < 0 ||
                    n->at_tilt > 8191) {
                    snprintf(err, elen, "line %d: @pan,tilt: head position in steps (main only)", ln);
                    return -1;
                }
                n->at = 1;
            }
            if (parse_points(f_pts, n)) {
                snprintf(err, elen, "line %d: points: 3..%d of x,y in %% separated by ';'", ln, ZONE_PTS);
                return -1;
            }
            memcpy(n->ex, n->px, sizeof(n->ex));
            memcpy(n->ey, n->py, sizeof(n->ey));
            if (f_name) {
                size_t l = strlen(f_name);

                while (l && (f_name[l - 1] == ' ' || f_name[l - 1] == '\t'))
                    f_name[--l] = '\0';
                if (l >= ZONE_NAME || !name_ok(f_name)) {
                    snprintf(err, elen, "line %d: name: up to %d bytes, no \" \\ { }", ln, ZONE_NAME - 1);
                    return -1;
                }
                snprintf(n->name, sizeof(n->name), "%s", f_name);
            }
            if (!n->name[0])
                snprintf(n->name, sizeof(n->name), "%d", *nz + 1);
            (*nz)++;
        }
    }
    if (ferror(f)) {                    /* не конец файла: остаток зон не прочитан */
        snprintf(err, elen, "read error: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static void zone_json(struct json *j, const struct zone *z)
{
    json_obj(j, NULL);
    json_str_kv(j, "src", src_name[z->src]);
    json_int(j, "on", z->on);
    json_str_kv(j, "mode", mode_name[z->mode]);
    json_int(j, "sens", z->sens);
    json_int(j, "preset", z->preset);
    if (z->at) {
        json_arr(j, "at");
        json_int(j, NULL, z->at_pan);
        json_int(j, NULL, z->at_tilt);
        json_arr_end(j);
    } else {
        json_null(j, "at");
    }
    json_str_kv(j, "name", z->name);
    json_arr(j, "points");
    for (int i = 0; i < z->np; i++) {
        json_arr(j, NULL);
        json_num(j, NULL, z->px[i] * 100, 1);
        json_num(j, NULL, z->py[i] * 100, 1);
        json_arr_end(j);
    }
    json_arr_end(j);
    json_end(j);
}

/* vrec -Z <файл>: проверить и напечатать зоны JSON ({"zones":[...],...} или {"error":"..."}). Код — 0 или 1. */
int zones_check(const char *path)
{
    static struct zone z[ZONES_MAX];
    int nz, set[5] = { 2, 5, 10, 1, 0 };
    char err[200] = "";
    FILE *f = fopen(path, "r");
    int e = errno;                      /* до первой записи в stdout: она может сменить errno */
    struct json j;

    json_open(&j, stdout);
    json_obj(&j, NULL);
    if (!f) {
        if (e != ENOENT)
            snprintf(err, sizeof(err), "%s", strerror(e));
        nz = 0;                         /* нет файла — зон нет */
    } else {
        if (zones_parse(f, z, &nz, set, err, sizeof(err)) && !err[0])
            snprintf(err, sizeof(err), "bad zones file");
        fclose(f);
    }
    if (err[0]) {
        if (!f) {                       /* "<путь>: <причина>" — путь целиком, без буфера */
            FILE *o = json_raw(&j, "error");
            const char *p;

            fputc('"', o);
            for (p = path; *p; p++) {
                if (*p == '"' || *p == '\\')
                    fputc('\\', o);
                if ((unsigned char)*p >= 0x20)
                    fputc(*p, o);
            }
            fprintf(o, ": %s\"", err);
        } else {
            json_str_kv(&j, "error", err);
        }
        json_end(&j);
        putchar('\n');
        return 1;
    }
    json_int(&j, "min_frames", set[0]);
    json_int(&j, "hold", set[1]);
    json_int(&j, "cooldown", set[2]);
    json_int(&j, "photo", set[3]);
    json_int(&j, "min_cells", set[4]);
    json_arr(&j, "zones");
    for (int i = 0; i < nz; i++)
        zone_json(&j, &z[i]);
    json_arr_end(&j);
    json_arr(&j, "grid");
    json_int(&j, NULL, MS_COLS);
    json_int(&j, NULL, MS_ROWS);
    json_arr_end(&j);
    json_end(&j);
    putchar('\n');
    return 0;
}

/* Пресеты PTZ: строки «<слот> <pan> <tilt> <zoom> <имя>» (cgi-bin/api). Под zs.mtx. */
static void presets_load(void)
{
    FILE *f = zs.presets ? fopen(zs.presets, "r") : NULL;
    char line[200];

    for (int i = 0; i < zs.nz; i++)
        zs.z[i].p_ok = 0;
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        int slot, pan, tilt, zoom = 0;

        if (sscanf(line, "%d %d %d %d", &slot, &pan, &tilt, &zoom) < 3)
            continue;
        for (int i = 0; i < zs.nz; i++)
            if (zs.z[i].preset == slot) {
                zs.z[i].p_ok = 1;
                zs.z[i].p_pan = pan;
                zs.z[i].p_tilt = tilt;
                zs.z[i].p_zoom = zoom;
            }
    }
    fclose(f);
}

/* Ячейки внутри зон при текущем кропе. Под zs.mtx. */
static void cells_map(void)
{
    for (int i = 0; i < zs.nz; i++) {
        struct zone *z = &zs.z[i];
        const float *v = zs.view[z->src];

        z->ncell = 0;
        for (int c = 0; c < CELLS; c++) {
            float u = (c % MS_COLS + 0.5f) / MS_COLS, w = (c / MS_COLS + 0.5f) / MS_ROWS;

            z->in[c] = inside(z, v[0] + u * (v[2] - v[0]), v[1] + w * (v[3] - v[1]));
            z->ncell += z->in[c];
        }
    }
    zs.geom_dirty = 0;
}

static void event_end(struct zone *z, double t);

/* Перечитать zones.conf. Под zs.mtx. Состояние зон сбрасывается (события, что шли, закрываются). */
static void conf_load(void)
{
    static struct zone nzn[ZONES_MAX];
    int nz = 0, set[5] = { 2, 5, 10, 1, 0 };
    char err[160] = "";
    FILE *f = fopen(zs.conf, "r");
    double t = now_sec();

    if (f) {
        int rc = zones_parse(f, nzn, &nz, set, err, sizeof(err));

        fclose(f);
        if (rc) {
            if (strcmp(err, zs.error))
                msg("zones: %s: %s, zones unchanged", zs.conf, err);
            snprintf(zs.error, sizeof(zs.error), "%s", err);
            return;
        }
    }
    for (int i = 0; i < zs.nz; i++)
        if (zs.z[i].active)
            event_end(&zs.z[i], t);
    memcpy(zs.z, nzn, nz * sizeof(nzn[0]));
    zs.nz = nz;
    zs.min_frames = set[0];
    zs.hold = set[1];
    zs.cooldown = set[2];
    zs.photo = set[3];
    zs.min_cells = set[4];
    zs.error[0] = '\0';
    presets_load();
    for (int i = 0; i < zs.nz; i++)
        zone_follow(&zs.z[i]);
    cells_map();
    {
        int on = 0;

        for (int i = 0; i < nz; i++)
            on += nzn[i].on;
        msg("zones: %d zones (%d on) from %s, hold %d s, cooldown %d s, min_frames %d", nz, on,
            f ? zs.conf : "(no file)", zs.hold, zs.cooldown, zs.min_frames);
    }
}

/* ---------- события ---------- */

/* ONVIF (5.38): onvif_notify_server следит за каталогом (inotify) и шлёт подписчикам событие по появлению
 * и исчезновению файла. motion — идёт событие хоть одной зоны, person — в таком событии был человек.
 * Каталога нет (ONVIF выключен) — open и unlink молча не срабатывают. */
static void onvif_flag(const char *name, int on)
{
    char p[64];

    snprintf(p, sizeof(p), ONVIF_EV_DIR "/%s", name);
    if (on) {
        int fd = open(p, O_WRONLY | O_CREAT, 0644);    /* файл уже есть — нового события не будет */

        if (fd >= 0)
            close(fd);
    } else {
        unlink(p);
    }
}

static void onvif_flags(void)
{
    int motion = 0, person = 0;

    for (int i = 0; i < zs.nz; i++) {
        const struct zone *z = &zs.z[i];

        if (!z->active)
            continue;
        motion = 1;
        if (z->ev >= 0 && zs.ev[z->ev].person)
            person = 1;
    }
    onvif_flag("motion", motion);
    onvif_flag("person", person);
}

static void events_write(void)
{
    static double wr_log;
    FILE *f = fopen(EVENTS_JSON ".tmp", "w");
    double t = now_sec();
    struct json j;

    onvif_flags();
    if (!f)
        goto fail;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_arr(&j, "events");
    for (int k = 0; k < zs.ev_n; k++) {    /* новые сначала */
        const struct event *e = &zs.ev[(zs.ev_head - 1 - k + EVENTS_MAX) % EVENTS_MAX];

        json_obj(&j, NULL);
        json_uint(&j, "id", e->id);
        json_int(&j, "zone", e->zone + 1);
        json_str_kv(&j, "src", src_name[e->src]);
        json_str_kv(&j, "name", e->name);
        json_int(&j, "time", e->wall);
        json_num(&j, "dur", e->active ? t - e->start : e->dur, 1);
        json_bool(&j, "active", e->active);
        json_int(&j, "peak", e->peak);
        json_bool(&j, "person", e->person);
        json_str_kv(&j, "photo", e->photo);
        json_end(&j);
    }
    json_arr_end(&j);
    json_end(&j);
    fputc('\n', f);
    if (file_commit(f, EVENTS_JSON ".tmp", EVENTS_JSON) == 0) {
        zs.ev_dirty = 0;
        return;
    }
fail:                                   /* ev_dirty остаётся: следующий проход запишет снова */
    if (msg_due(&wr_log, 10))
        msg("zones: cannot write %s (through .tmp): %s", EVENTS_JSON, strerror(errno));
}

static void event_start(struct zone *z, double t)
{
    struct event *e = &zs.ev[zs.ev_head];
    int zi = (int)(z - zs.z);

    memset(e, 0, sizeof(*e));
    e->id = ++zs.ev_id;
    e->zone = zi;
    e->src = z->src;
    e->wall = time(NULL);
    e->start = t;
    e->active = 1;
    e->peak = z->cells;
    e->person = t - z->person_t <= PERSON_HOLD;
    snprintf(e->name, sizeof(e->name), "%s", z->name);
    z->ev = zs.ev_head;
    zs.ev_head = (zs.ev_head + 1) % EVENTS_MAX;
    if (zs.ev_n < EVENTS_MAX)
        zs.ev_n++;
    for (int i = 0; i < zs.nz; i++)         /* слот, на который смотрела другая зона, занят новым */
        if (&zs.z[i] != z && zs.z[i].ev == z->ev)
            zs.z[i].ev = -1;
    z->active = 1;
    z->start_t = z->trig_t = t;
    z->peak = z->cells;
    z->count++;
    z->supp_on = 0;
    zs.ev_dirty = 1;
    msg("zone %d '%s' (%s): event %u start, %s, %d of %d cells%s", zi + 1, z->name, src_name[z->src], e->id,
        mode_name[z->mode], z->cells, z->ncell, e->person ? ", person" : "");
    if (zs.photo)
        vrec_zone_photo(z->src);
    vrec_zone_seen(z->src);
    z->seen_t = t;
}

static void event_end(struct zone *z, double t)
{
    int zi = (int)(z - zs.z);

    z->active = 0;
    z->end_t = t;
    if (z->ev >= 0 && zs.ev[z->ev].active) {
        struct event *e = &zs.ev[z->ev];

        e->active = 0;
        e->dur = t - e->start;
        e->peak = z->peak;
        msg("zone %d '%s' (%s): event %u over, %.1f s, peak %d cells%s", zi + 1, z->name, src_name[z->src], e->id,
            e->dur, e->peak, e->person ? ", person" : "");
        zs.ev_dirty = 1;
    }
    z->ev = -1;
}

/* Срабатывание и таймеры зоны на момент t. Под zs.mtx. */
static void zone_eval(struct zone *z, double t)
{
    int mot = t - z->motion_t <= MOTION_FRESH, per = t - z->person_t <= PERSON_HOLD, trig;

    if (!z->on || !z->valid) {
        if (z->active)
            event_end(z, t);
        return;
    }
    trig = z->mode == Z_MOTION ? mot : z->mode == Z_PERSON ? per : per && t - z->motion_t <= BOTH_WINDOW;
    if (trig) {
        if (z->active) {
            z->trig_t = t;
            if (z->cells > z->peak)
                z->peak = z->cells;
            if (per && z->ev >= 0 && !zs.ev[z->ev].person) {
                zs.ev[z->ev].person = 1;
                zs.ev_dirty = 1;
            }
            if (t - z->seen_t >= 0.5) {     /* запись по событию (rec_mode=2): продлить */
                vrec_zone_seen(z->src);
                z->seen_t = t;
            }
        } else if (z->count && t - z->end_t < zs.cooldown) {
            if (!z->supp_on) {
                z->supp_on = 1;
                z->suppressed++;
            }
        } else {
            event_start(z, t);
        }
    } else {
        z->supp_on = 0;
    }
    if (z->active && t - z->trig_t >= zs.hold)
        event_end(z, t);
}

/* ---------- вход: кодер, NPU, глушение ---------- */

void zones_motion(int src, const unsigned char *cells, int cols, int rows)
{
    int n = cols * rows;
    double t = now_sec();
    int muted;

    if (!zs.on || src < 0 || src > 1)
        return;
    pthread_mutex_lock(&zs.mtx);
    if (!zs.started[src]) {
        zs.started[src] = 1;
        if (zs.mute_until[src] < t + START_MUTE)
            zs.mute_until[src] = t + START_MUTE;
    }
    if (ptz_moving())                       /* моторы трясут весь корпус: gun тоже видит «движение» (2026-11-19) */
        for (int i = 0; i < 2; i++)
            if (zs.mute_until[i] < t + PTZ_GRACE)
                zs.mute_until[i] = t + PTZ_GRACE;
    if (zs.geom_dirty)
        cells_map();
    zs.frame_t[src] = t;
    for (int c = 0; c < CELLS; c++)
        zs.lv[src][c] = c < n ? cells[c] : 0;   /* уровень 0..5 уже выставил HAL */
    muted = t < zs.mute_until[src];
    for (int i = 0; i < zs.nz; i++) {
        struct zone *z = &zs.z[i];
        int cnt = 0, need;

        if (z->src != src)
            continue;
        for (int c = 0; c < CELLS; c++)
            cnt += z->in[c] && zs.lv[src][c] >= 6 - z->sens;
        z->cells = muted ? 0 : cnt;
        need = zs.min_cells ? zs.min_cells : SENS[z->sens - 1].cells;
        if (!muted && cnt >= need) {
            if (++z->run >= zs.min_frames)
                z->motion_t = t;
        } else {
            z->run = 0;
        }
        zone_eval(z, t);
    }
    pthread_mutex_unlock(&zs.mtx);
}

void zones_boxes(int src, const float (*r)[4], int n)
{
    double t = now_sec();

    if (!zs.on || src < 0 || src > 1)
        return;
    pthread_mutex_lock(&zs.mtx);
    if (t >= zs.mute_until[src]) {
        const float *s = zs.sens_fr[src];

        for (int b = 0; b < n; b++) {       /* ноги: середина нижней стороны → кадр без зума */
            float x = s[0] + (r[b][0] + r[b][2]) / 2 * (s[2] - s[0]), fy = r[b][3] < FEET_MAX ? r[b][3] : FEET_MAX,
                  y = s[1] + fy * (s[3] - s[1]);

            for (int i = 0; i < zs.nz; i++)
                if (zs.z[i].src == src && inside(&zs.z[i], x, y))
                    zs.z[i].person_t = t;
        }
    }
    for (int i = 0; i < zs.nz; i++)
        if (zs.z[i].src == src)
            zone_eval(&zs.z[i], t);
    pthread_mutex_unlock(&zs.mtx);
}

void zones_mute(int src, double sec)
{
    double t = now_sec() + sec;

    pthread_mutex_lock(&zs.mtx);
    for (int i = 0; i < 2; i++)
        if ((src < 0 || src == i) && zs.mute_until[i] < t)
            zs.mute_until[i] = t;
    pthread_mutex_unlock(&zs.mtx);
}

void zones_geom(int src, const float view[4], const float sensor[4])
{
    if (src < 0 || src > 1)
        return;
    pthread_mutex_lock(&zs.mtx);
    memcpy(zs.view[src], view, sizeof(zs.view[src]));
    memcpy(zs.sens_fr[src], sensor, sizeof(zs.sens_fr[src]));
    zs.geom_dirty = 1;
    pthread_mutex_unlock(&zs.mtx);
}

void zones_photo_done(int src, const char *path)
{
    pthread_mutex_lock(&zs.mtx);
    for (int k = 0; k < zs.ev_n; k++) {     /* последнее событие этого сенсора без фото */
        struct event *e = &zs.ev[(zs.ev_head - 1 - k + EVENTS_MAX) % EVENTS_MAX];

        if (e->src == src) {
            if (!e->photo[0]) {
                snprintf(e->photo, sizeof(e->photo), "%s", path);
                zs.ev_dirty = 1;
            }
            break;
        }
    }
    pthread_mutex_unlock(&zs.mtx);
}

void zones_photo_renamed(const char *from, const char *to)
{
    pthread_mutex_lock(&zs.mtx);
    for (int k = 0; k < zs.ev_n; k++) {
        struct event *e = &zs.ev[(zs.ev_head - 1 - k + EVENTS_MAX) % EVENTS_MAX];

        if (!strcmp(e->photo, from)) {
            snprintf(e->photo, sizeof(e->photo), "%s", to);
            zs.ev_dirty = 1;
        }
    }
    pthread_mutex_unlock(&zs.mtx);
}

int zones_active(int src)
{
    int a = 0;

    pthread_mutex_lock(&zs.mtx);
    for (int i = 0; i < zs.nz; i++)
        a |= zs.z[i].src == src && zs.z[i].active;
    pthread_mutex_unlock(&zs.mtx);
    return a;
}

/* ---------- главный поток ---------- */

static void state_write(double t)
{
    FILE *f = fopen(ZONES_JSON ".tmp", "w");
    struct json j;

    if (!f)
        return;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_int(&j, "t", time(NULL));
    json_arr(&j, "grid");
    json_int(&j, NULL, MS_COLS);
    json_int(&j, NULL, MS_ROWS);
    json_arr_end(&j);
    json_bool(&j, "rec", zs.rec_mode == 2);
    json_arr(&j, "shift");
    json_num(&j, NULL, zs.kx, 6);
    json_num(&j, NULL, zs.ky, 6);
    json_arr_end(&j);
    if (zs.pos_ok) {
        json_arr(&j, "pos");
        json_int(&j, NULL, zs.pan);
        json_int(&j, NULL, zs.tilt);
        json_arr_end(&j);
    } else {
        json_null(&j, "pos");
    }
    json_str_kv(&j, "error", zs.error);
    for (int s = 0; s < 2; s++) {
        char lv[CELLS + 1];

        if (t - zs.frame_t[s] > 2) {        /* кадров с MotionSearch нет (конвейер не идёт) */
            json_null(&j, src_name[s]);
            continue;
        }
        json_obj(&j, src_name[s]);
        json_num(&j, "mute", zs.mute_until[s] > t ? zs.mute_until[s] - t : 0.0, 1);
        json_arr(&j, "view");
        for (int c = 0; c < 4; c++)
            json_num(&j, NULL, zs.view[s][c], 4);
        json_arr_end(&j);
        for (int c = 0; c < CELLS; c++)     /* уровень движения ячейки — цифра */
            lv[c] = '0' + zs.lv[s][c];
        lv[CELLS] = '\0';
        json_str_kv(&j, "lv", lv);
        json_end(&j);
    }
    json_arr(&j, "zones");
    for (int i = 0; i < zs.nz; i++) {
        const struct zone *z = &zs.z[i];

        json_obj(&j, NULL);
        json_int(&j, "id", i + 1);
        json_str_kv(&j, "src", src_name[z->src]);
        json_str_kv(&j, "name", z->name);
        json_bool(&j, "on", z->on);
        json_bool(&j, "valid", z->valid);
        json_bool(&j, "active", z->active);
        json_int(&j, "cells", z->cells);
        json_int(&j, "ncell", z->ncell);
        json_int(&j, "need", zs.min_cells ? zs.min_cells : SENS[z->sens - 1].cells);
        json_bool(&j, "person", t - z->person_t <= PERSON_HOLD);
        json_num(&j, "since", z->active ? t - z->start_t : 0.0, 1);
        json_uint(&j, "count", z->count);
        json_uint(&j, "suppressed", z->suppressed);
        json_arr(&j, "off");
        json_num(&j, NULL, z->ox, 4);
        json_num(&j, NULL, z->oy, 4);
        json_arr_end(&j);
        json_end(&j);
    }
    json_arr_end(&j);
    json_end(&j);
    fputc('\n', f);
    file_commit(f, ZONES_JSON ".tmp", ZONES_JSON);
}

/* Раз в 200 мс (главный поток vrec): файл зон, пресеты, действует ли зона, таймеры, файлы состояния. */
void zones_tick(void)
{
    double t = now_sec();
    struct stat sb;
    int pan = 0, tilt = 0, still, grade;

    if (!zs.on)
        return;
    pthread_mutex_lock(&zs.mtx);
    if (t - zs.check_t >= 1) {
        int seen = stat(zs.conf, &sb) == 0;

        zs.check_t = t;
        if (seen != zs.conf_seen || (seen && (sb.st_mtime != zs.conf_mtime || sb.st_size != zs.conf_size))) {
            zs.conf_seen = seen;
            zs.conf_mtime = seen ? sb.st_mtime : 0;
            zs.conf_size = seen ? sb.st_size : 0;
            conf_load();
        }
        if (zs.presets && stat(zs.presets, &sb) == 0 && sb.st_mtime != zs.ptz_mtime) {
            zs.ptz_mtime = sb.st_mtime;
            presets_load();
        }
    }
    still = ptz_pos(&pan, &tilt);
    grade = vrec_zoom_grade();
    if (still && (!zs.pos_ok || pan != zs.pan || tilt != zs.tilt)) {   /* голова встала в новом месте: зоны — за сценой */
        int moved = 0;

        zs.pos_ok = 1;
        zs.pan = pan;
        zs.tilt = tilt;
        for (int i = 0; i < zs.nz; i++)
            moved |= zone_follow(&zs.z[i]);
        if (moved)
            cells_map();
    }
    for (int i = 0; i < zs.nz; i++) {
        struct zone *z = &zs.z[i];
        int v = !z->preset || (z->p_ok && still && abs(pan - z->p_pan) <= PRESET_TOL &&
                               abs(tilt - z->p_tilt) <= PRESET_TOL && (!grade || !z->p_zoom || grade == z->p_zoom));

        if (z->preset && !z->p_ok && !z->warned) {
            z->warned = 1;
            msg("zone %d '%s': PTZ preset %d not saved, zone is off", i + 1, z->name, z->preset);
        }
        if (v != z->valid && z->preset)
            msg("zone %d '%s': %s", i + 1, z->name, v ? "head at its preset, zone on" : "head left its preset, zone off");
        z->valid = v;
        zone_eval(z, t);
    }
    if (zs.ev_dirty)
        events_write();
    if (t - zs.write_t >= WRITE_SEC) {
        zs.write_t = t;
        state_write(t);
    }
    pthread_mutex_unlock(&zs.mtx);
}

int zones_start(const char *conf, const char *presets, int rec_mode, float kx, float ky)
{
    pthread_mutex_lock(&zs.mtx);
    zs.kx = kx;
    zs.ky = ky;
    zs.conf = conf;
    zs.presets = presets;
    zs.rec_mode = rec_mode;
    zs.on = 1;
    zs.check_t = -10;
    for (int i = 0; i < ZONES_MAX; i++)
        zs.z[i].ev = -1;
    events_write();
    pthread_mutex_unlock(&zs.mtx);
    zones_tick();
    return 0;
}

void zones_stop(void)
{
    double t = now_sec();

    pthread_mutex_lock(&zs.mtx);
    for (int i = 0; i < zs.nz; i++)
        if (zs.z[i].active)
            event_end(&zs.z[i], t);
    if (zs.ev_dirty)
        events_write();
    zs.on = 0;
    unlink(ZONES_JSON);
    pthread_mutex_unlock(&zs.mtx);
}
