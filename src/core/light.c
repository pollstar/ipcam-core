/*
 * light.c — подсветка (ROADMAP_SD 5.10, 5.30, 5.31): режимы, автомат день/ночь по датчику освещённости, белый по
 * движению; команды из /tmp/vrec.light (после SIGUSR2).
 *
 * Чем это делается на железе — в hal_light.h: импульс IR-cut, ИК-светодиоды, белый, датчик. Чёрно-белый профиль —
 * hal_isp_load_cfg. Белый по движению (white_auto) требует FEAT_MOTION: без карты движения режим ведёт себя как
 * ir_mono, белый в нём зажигается только вручную.
 */
#define LOG_TAG "vrec"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/core.h"
#include "core/defaults.h"
#include "core/ipcam.h"
#include "hal/hal_light.h"
#include "hal/hal_video.h"

volatile sig_atomic_t g_light_cmd;
int ir_hw_mode = IR_OFF;                /* режим ИК на железе и в ISP (light_apply) */
static int hw_ok;                       /* hal_light_init прошёл */

const char *const LIGHT_MODES[] = { "off", "ir_mono", "white", "white_night", "white_auto" };

int light_mode_idx(const char *m)
{
    for (int i = 0; i < L_N; i++)
        if (!strcmp(m, LIGHT_MODES[i]))
            return i;
    return -1;
}

/* ---------- ИК: подсветка, IR-cut, профиль ISP (ROADMAP_SD 5.10) ---------- */

static const char *ir_name(int mode)
{
    return mode == IR_MONO ? "on, mono" : "off";
}

/* Подсветка и фильтр. Днём: сначала подсветку выключить, потом поставить фильтр; ночью — наоборот. */
/* Щелчок соленоида IR-cut — громче голоса (ROADMAP_SD 5.20, шаг 0): звук на время импульса глушится.
 * Окно открывается до переключения (кадры PCM обрабатываются по ходу импульса) и закрывается после него. */
#define IRCUT_MUTE_PRE_US  50000ULL
#define IRCUT_MUTE_POST_US 200000ULL

static void ir_hw(int mode)
{
    int night = mode != IR_OFF, rc = 0;
    unsigned long long t0;

    if (!night)
        rc |= hal_ir_led(0);
    t0 = (unsigned long long)(now_sec() * 1e6);
    audio_mute(t0 - IRCUT_MUTE_PRE_US, ~0ULL);
    rc |= hal_ircut_set(night ? HAL_IR_ON : HAL_IR_OFF);
    audio_mute(t0 - IRCUT_MUTE_PRE_US, (unsigned long long)(now_sec() * 1e6) + IRCUT_MUTE_POST_US);
    if (night)
        rc |= hal_ir_led(1);
    msg("ir: %s (IR LEDs %s, IR-cut filter %s)%s", ir_name(mode), night ? "on" : "off", night ? "out" : "in",
        rc ? ", with errors" : "");
}

/* ---------- Подсветка: режимы, день/ночь, белый свет (ROADMAP_SD 5.30, 5.31) ---------- */

#define LIGHT_CMD "/tmp/vrec.light"
#define LIGHT_SETTLE 4.0                /* с после переключения ламп: датчик и детектор движения не судят */
/* Белый засвечивает датчик до потолка (hal_light_sensor_sat; столько же он даёт в светлой комнате): с ним утро не увидеть.
 * Поэтому при белом от режима «ночью» раз в LIGHT_PROBE_SEC он гаснет на LIGHT_PROBE_OFF с и датчик читается
 * чистым; день — два таких замера подряд не ниже light_day.
 * Так же проверяется ИК, когда датчик показывает день, а за вычетом прибавки от лампы (offset) выходит ночь. Прибавка
 * меряется один раз, и свет, изменившийся в эти секунды, попадает в неё; при потолке датчика вычитать её и вовсе
 * нельзя. Без замера камера осталась бы в ночи навсегда. Замер даёт верную прибавку, а день дальше признаёт обычная
 * выдержка light_hold; повторяется он, только если датчик в потолке: ниже потолка измеренная прибавка верна и дальше. */
#define LIGHT_PROBE_SEC 300
#define LIGHT_PROBE_OFF 1.5
#define PTZ_MOTION_GRACE 3.0            /* с после хода PTZ: кодер ещё видит сдвиг кадра */

static struct {
    int mode;                           /* L_* из cfg.light */
    int force;                          /* -1 — день/ночь по датчику, 0 — день, 1 — ночь (API, не сохраняется) */
    int night;
    int adc_ok, adc, amb, offset;       /* датчик; освещённость без своей лампы (adc - offset); прибавка от лампы */
    int pre_adc;                        /* датчик до переключения ламп, -1 — нет: offset уточняется после LIGHT_SETTLE */
    int offset_clean;                   /* offset измерен с погашенной лампой, а не по скачку при включении */
    double cand_t, settle_until, adc_t;
    int white_on, bright;               /* белый на железе */
    double manual_until;                /* ручное включение: > 0 — до этого времени, -1 — до выключения, 0 — нет */
    double auto_until;                  /* white_auto: свет по движению до этого времени */
    double probe_next, probe_until;     /* раньше не мерить; > 0 — лампа погашена на замер до этого времени */
    int probe_day, probe_adc;           /* белый: замеров подряд не ниже light_day; датчик с лампой перед замером */
    double ptz_t;                       /* когда PTZ последний раз ехал */
    unsigned long motion_count;
    int def_night, def_day, def_hold;   /* пороги и выдержка платы (board_defaults), до vrec.conf */
} L = { .force = -1, .pre_adc = -1 };

/* Детектор движения для подсветки: карта hal_motion основного канала (record.c), итог забирает главный поток.
 * Сетка — MS_COLS × MS_ROWS, та же, что у зон (zones.c). */
static volatile int g_motion, g_motion_regions;

/* Поток кодера основного канала, после каждого не ключевого кадра: ячеек с движением n; moving — движение есть. */
void light_motion(int n, int moving)
{
    g_motion_regions = n;
    if (moving)
        g_motion = 1;
}

/* Нет железа (hal_light_init не прошёл) — режимы ведутся, но сказать об этом надо один раз, а не на каждую смену. */
static void white_set(int bright)
{
    if (hal_white_led(bright) && hw_ok)
        msg("light: white LED %d%%: failed", bright);
}

static int sensor_read(void)
{
    int v;

    return hal_light_sensor(&v) ? -1 : v;
}

/* Режим ИК на железе и в ISP: железо — только если ИК вкл/выкл поменялось (импульс IR-cut щёлкает),
 * профиль ISP — если поменялись ч/б и цвет. force — железо в любом случае (старт). */
static void ir_apply(int mode, int force)
{
    int was_mono = ir_hw_mode == IR_MONO, i;

    if (force || (mode != IR_OFF) != (ir_hw_mode != IR_OFF))
        ir_hw(mode);
    ir_hw_mode = mode;
    if (was_mono != (mode == IR_MONO))
        for (i = 0; i < npipes; i++)
            if (pipes[i].isp_on)
                hal_isp_load_cfg(&pipes[i], mode);
}

/* Что должно гореть сейчас — по режиму, дню/ночи, движению и ручному включению — и на железо.
 * Белый и ИК вместе не горят: белый → ИК выкл, фильтр стоит, ISP цветной. Порядок: при включении белого
 * сначала гаснет ИК, при выключении белого сначала гаснет белый. */
static void light_apply(int force)
{
    double t = now_sec();
    int m = L.mode, n = L.night, w, ir, bright, lamps;

    w = L.manual_until != 0 || m == L_WHITE || (n && (m == L_WHITE_NIGHT || (m == L_WHITE_AUTO && L.auto_until > t)));
    ir = w || !n ? IR_OFF : m == L_IR_MONO || m == L_WHITE_AUTO ? IR_MONO : IR_OFF;
    bright = m == L_WHITE ? cfg.white_bright : 100;     /* яркость — только у постоянного; по событию и ночью — полная */
    if (!force && w == L.white_on && ir == ir_hw_mode && (!w || bright == L.bright))
        return;
    lamps = w != L.white_on || (ir != IR_OFF) != (ir_hw_mode != IR_OFF);
    if (lamps) {                        /* датчик увидит свою лампу: прибавку уточнить после LIGHT_SETTLE */
        L.pre_adc = L.adc_ok ? L.adc : -1;
        L.settle_until = t + LIGHT_SETTLE;
        L.probe_next = w ? t + LIGHT_PROBE_SEC : 0;
        L.probe_day = 0;
        L.offset_clean = 0;
    }
    if (w) {
        ir_apply(IR_OFF, force);
        if (force || !L.white_on || bright != L.bright)
            white_set(bright);
    } else {
        if (force || L.white_on)
            white_set(0);
        ir_apply(ir, force);
    }
    zones_mute(-1, 3.0);                            /* лампы, фильтр, профиль ISP: картинка меняется сама */
    if (lamps || force)
        msg("light: %s, %s: white %s, IR %s", LIGHT_MODES[m], n ? "night" : "day",
            w ? (L.manual_until ? "on (manual)" : m == L_WHITE_AUTO ? "on (motion)" : "on") : "off", ir_name(ir));
    L.white_on = w;
    L.bright = w ? bright : 0;
    if (!w && ir == IR_OFF) {           /* своих ламп нет — датчик чистый */
        L.offset = 0;
        L.pre_adc = -1;
    }
    status_write(NULL);
}

/* Горящая лампа — на время замера и обратно, в обход light_apply: режим не меняется. */
static void lamp_blink(int on)
{
    if (L.white_on)
        white_set(on ? L.bright : 0);
    else if (hal_ir_led(on) && hw_ok)
        msg("light: IR LEDs: failed");
}

static int probe_due(double t)
{
    if (L.force >= 0 || !L.night || !L.adc_ok || L.pre_adc >= 0 || t < L.settle_until || t < L.probe_next)
        return 0;
    if (L.white_on)
        return L.mode == L_WHITE_NIGHT && !L.manual_until && L.adc >= hal_light_sensor_sat();
    return ir_hw_mode != IR_OFF && L.adc >= cfg.light_day && L.amb < cfg.light_day &&
           (!L.offset_clean || L.adc >= hal_light_sensor_sat());
}

/* Главный поток, раз в 200 мс: датчик раз в секунду, смена дня/ночи с выдержкой light_hold, движение, таймеры. */
void light_tick(void)
{
    double t = now_sec();
    int motion = g_motion, v_probe;

    g_motion = 0;
    if (t - L.adc_t >= 1) {
        int v = sensor_read();

        L.adc_t = t;
        if (v < 0 && L.adc_ok)
            msg("light: day/night sensor lost");
        L.adc_ok = v >= 0;
        if (L.adc_ok)
            L.adc = v;
        if (L.pre_adc >= 0 && t >= L.settle_until && L.adc_ok) {
            int was = L.offset;

            L.offset += L.adc - L.pre_adc;
            if (L.offset < 0)
                L.offset = 0;
            L.pre_adc = -1;
            if (L.offset != was)
                msg("light: sensor %d with own lamps, offset %d -> %d", L.adc, was, L.offset);
        }
        L.amb = L.adc - L.offset;
    }
    if (L.probe_until > 0) {            /* замер без своей лампы идёт */
        if (t < L.probe_until)
            return;
        L.probe_until = 0;
        L.probe_next = t + LIGHT_PROBE_SEC;
        if ((v_probe = sensor_read()) >= 0) {
            if (L.white_on)
                L.probe_day = v_probe >= cfg.light_day ? L.probe_day + 1 : 0;
            else {
                L.offset = L.probe_adc > v_probe ? L.probe_adc - v_probe : 0;
                L.offset_clean = 1;
            }
            msg("light: probe without %s: sensor %d%s", L.white_on ? "white" : "IR", v_probe,
                v_probe >= cfg.light_day ? " (day?)" : "");
            if (L.probe_day >= 2 && L.force < 0) {
                L.night = 0;
                L.probe_day = 0;
                msg("light: day (two probes without white >= %d)", cfg.light_day);
            }
        }
        L.pre_adc = -1;                 /* прибавку больше не пересчитывать: от белого датчик засвечен, от ИК — уже измерена */
        L.settle_until = t + LIGHT_SETTLE;
        zones_mute(-1, 3.0);            /* кадр снова меняется сам: белый возвращается или день (light_apply) */
        if (L.night)
            lamp_blink(1);
        else
            light_apply(0);
        return;
    }
    if (probe_due(t)) {
        zones_mute(-1, LIGHT_PROBE_OFF + 3.0);  /* свет гаснет в обход light_apply: зоны не судят и во время пробы */
        L.probe_adc = L.adc;
        lamp_blink(0);
        L.probe_until = t + LIGHT_PROBE_OFF;
        return;
    }
    if (L.force >= 0) {
        if (L.night != L.force) {
            L.night = L.force;
            msg("light: forced %s", L.night ? "night" : "day");
        }
    } else if (L.adc_ok && t >= L.settle_until && L.pre_adc < 0 && !(L.white_on && L.adc >= hal_light_sensor_sat())) {
        int flip = L.night ? L.amb >= cfg.light_day : L.amb <= cfg.light_night;

        if (!flip)
            L.cand_t = 0;
        else if (!L.cand_t)
            L.cand_t = t;
        else if (t - L.cand_t >= cfg.light_hold) {
            L.night = !L.night;
            L.cand_t = 0;
            msg("light: %s (sensor %d, own lamps %d, thresholds night <= %d, day >= %d)", L.night ? "night" : "day",
                L.adc, L.offset, cfg.light_night, cfg.light_day);
        }
    }
    if (ptz_moving())
        L.ptz_t = t;
    if (motion && L.mode == L_WHITE_AUTO && L.night && t >= L.settle_until && t - L.ptz_t >= PTZ_MOTION_GRACE) {
        if (!(L.auto_until > t)) {
            L.motion_count++;
            msg("light: motion (%d zones), white for %d s", g_motion_regions, cfg.white_sec);
        }
        L.auto_until = t + cfg.white_sec;
    }
    if (L.manual_until > 0 && t >= L.manual_until) {
        L.manual_until = 0;
        msg("light: manual white timer over");
    }
    light_apply(0);
}

/* Старт: день/ночь сразу по датчику (порог — середина между light_night и light_day), лампы — на железо. */
void light_start(void)
{
    static struct vrec_cfg def;         /* не на стеке: структура в килобайты */
    int v;

    board_defaults(&def);
    L.def_night = def.light_night;
    L.def_day = def.light_day;
    L.def_hold = def.light_hold;

    hw_ok = hal_light_init() == 0;
    if (!hw_ok)
        msg("light: hardware is not available, modes will have no effect");
    v = sensor_read();
    L.mode = light_mode_idx(cfg.light);
    L.adc_ok = v >= 0;
    L.adc = L.amb = v;
    L.adc_t = now_sec();
    L.night = L.adc_ok && v < (cfg.light_night + cfg.light_day) / 2;
    if (!L.adc_ok)
        msg("light: no day/night sensor, day until forced");
    else
        msg("light: sensor %d at start: %s", v, L.night ? "night" : "day");
    light_apply(1);
}

void light_json(FILE *f)
{
    /* Состояние меняет главный поток без замка, а статус пишут потоки записи и фото: печатать из копии, чтобы поля
     * одного объекта были сняты в один момент (как было с одним fprintf). */
    __typeof__(L) S = L;
    double t = now_sec(), left = S.manual_until > 0 ? S.manual_until - t : S.auto_until > t ? S.auto_until - t : 0;
    struct json j;

    json_open(&j, f);
    json_obj(&j, NULL);
    json_str_kv(&j, "mode", LIGHT_MODES[S.mode]);
    json_bool(&j, "night", S.night);
    json_str_kv(&j, "daynight", S.force < 0 ? "auto" : S.force ? "night" : "day");
    if (S.adc_ok) {
        json_int(&j, "sensor", S.adc);
    } else {                            /* датчик не читается: sensor — null, последнее значение — в sensor_raw */
        json_null(&j, "sensor");
        json_int(&j, "sensor_raw", S.adc);
    }
    json_int(&j, "ambient", S.amb);
    json_int(&j, "lamp_offset", S.offset);
    json_bool(&j, "white", S.white_on);
    json_int(&j, "bright", S.bright);
    json_num(&j, "white_left", left > 0 ? left : 0.0, 0);
    json_str_kv(&j, "white_src", !S.white_on ? "" : S.manual_until ? "manual" : S.mode == L_WHITE_AUTO ? "motion" : "mode");
    json_int(&j, "ir_hw", ir_hw_mode);
    json_int(&j, "def_night", S.def_night);     /* умолчания платы и потолок датчика — для ползунков страницы */
    json_int(&j, "def_day", S.def_day);
    json_int(&j, "def_hold", S.def_hold);
    json_int(&j, "sensor_max", hal_light_sensor_sat());
    json_int(&j, "motion_zones", g_motion_regions);
    json_uint(&j, "motion_count", S.motion_count);
    json_end(&j);
}

/* /tmp/vrec.light (после SIGUSR2), главный поток. Слова key=value через пробел:
 *   mode=off|ir_mono|white|white_night|white_auto   daynight=auto|day|night (не сохраняется)
 *   white=1 [sec=N] — зажечь вручную (sec=0 — до выключения): 100 %, в режиме white — как горит, white_bright;
 *   white=0 — погасить ручное и по движению
 *   white_bright= white_sec= light_night= light_day= light_hold= motion_min= — настройки (HTTP API пишет их и в vrec.conf) */
void light_command(void)
{
    char buf[256] = "", *t, *v, *save = NULL;
    int on = -1, sec = -1, iv, nn = cfg.light_night, dd = cfg.light_day;
    FILE *f;

    g_light_cmd = 0;
    if (!(f = fopen(LIGHT_CMD, "r")))
        return;
    if (!fgets(buf, sizeof(buf), f))
        buf[0] = '\0';
    fclose(f);
    buf[strcspn(buf, "\r\n")] = '\0';
    msg("light: command '%s'", buf);
    for (t = strtok_r(buf, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
        if (!(v = strchr(t, '=')))
            continue;
        *v++ = '\0';
        iv = atoi(v);
        if (!strcmp(t, "mode") && light_mode_idx(v) >= 0) {
            snprintf(cfg.light, sizeof(cfg.light), "%s", v);
            L.mode = light_mode_idx(v);
            L.auto_until = 0;
        } else if (!strcmp(t, "daynight")) {
            L.force = !strcmp(v, "day") ? 0 : !strcmp(v, "night") ? 1 : -1;
            L.cand_t = 0;
        } else if (!strcmp(t, "white"))
            on = iv;
        else if (!strcmp(t, "sec"))
            sec = iv;
        else if (!strcmp(t, "white_bright") && iv >= 1 && iv <= 100)
            cfg.white_bright = iv;
        else if (!strcmp(t, "white_sec") && iv >= 1 && iv <= 3600)
            cfg.white_sec = iv;
        else if (!strcmp(t, "light_night") && iv >= 0 && iv <= 4095)
            nn = iv;                    /* пару проверяем после цикла: порядок слов не важен */
        else if (!strcmp(t, "light_day") && iv >= 0 && iv <= 4095)
            dd = iv;
        else if (!strcmp(t, "light_hold") && iv >= 1 && iv <= 600)
            cfg.light_hold = iv;
#if FEAT_MOTION
        else if (!strcmp(t, "motion_min") && iv >= 1 && iv <= MS_COLS * MS_ROWS)
            cfg.motion_min = iv;
#endif
        else
            msg("light: ignored '%s=%s'", t, v);
    }
    if (nn < dd) {
        cfg.light_night = nn;
        cfg.light_day = dd;
    } else
        msg("light: ignored thresholds night %d >= day %d", nn, dd);
    if (on == 1) {
        if (sec < 0)
            sec = cfg.white_sec;
        L.manual_until = sec > 0 ? now_sec() + sec : -1;
    } else if (on == 0) {
        L.manual_until = 0;
        L.auto_until = 0;
    }
    light_tick();
    status_write(NULL);
}

/* При выходе vrec: лампы сами не гаснут. Фильтр остаётся, где стоял: его поставит следующий запуск.
 * Зовётся и из main, и через atexit: повторный hal_light_deinit безопасен. */
void light_stop(void)
{
    hal_light_deinit();
    L.white_on = 0;
}
