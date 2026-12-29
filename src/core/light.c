/*
 * light.c — illumination (ROADMAP_SD 5.10, 5.30, 5.31): modes, day/night state machine by the light sensor, white on
 * motion; commands from /tmp/vrec.light (after SIGUSR2).
 *
 * What this is done with in hardware is in hal_light.h: IR-cut pulse, IR LEDs, white, sensor. The black-and-white profile —
 * hal_isp_load_cfg. White on motion (white_auto) requires FEAT_MOTION: without a motion map the mode behaves like
 * ir_mono, white in it is lit only manually.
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
int ir_hw_mode = IR_OFF;                /* IR mode in hardware and in ISP (light_apply) */
static int hw_ok;                       /* hal_light_init succeeded */

const char *const LIGHT_MODES[] = { "off", "ir_mono", "white", "white_night", "white_auto" };

int light_mode_idx(const char *m)
{
    for (int i = 0; i < L_N; i++)
        if (!strcmp(m, LIGHT_MODES[i]))
            return i;
    return -1;
}

/* ---------- IR: illumination, IR-cut, ISP profile (ROADMAP_SD 5.10) ---------- */

static const char *ir_name(int mode)
{
    return mode == IR_MONO ? "on, mono" : "off";
}

/* Illumination and filter. By day: first turn the illumination off, then put the filter in; at night the other way round. */
/* The click of the IR-cut solenoid is louder than a voice (ROADMAP_SD 5.20, step 0): sound is muted for the pulse.
 * The window opens before switching (PCM frames are processed while the pulse goes) and closes after it. */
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

/* ---------- Illumination: modes, day/night, white light (ROADMAP_SD 5.30, 5.31) ---------- */

#define LIGHT_CMD "/tmp/vrec.light"
#define LIGHT_SETTLE 4.0                /* s after switching the lamps: the sensor and motion detector do not judge */
/* White light saturates the sensor to the ceiling (hal_light_sensor_sat; it gives as much in a bright room): with it morning cannot be seen.
 * So with white on from the mode "at night", once every LIGHT_PROBE_SEC it goes out for LIGHT_PROBE_OFF s and the sensor is read
 * clean; day is two such measurements in a row not below light_day.
 * IR is checked the same way when the sensor shows day but, minus the lamp's contribution (offset), it comes out as night. The contribution
 * is measured once, and light that changed during those seconds gets into it; with the sensor at the ceiling it cannot be subtracted
 * at all. Without the measurement the camera would stay in night forever. The measurement gives the correct contribution, and day is then recognised by the usual
 * light_hold delay; it is repeated only if the sensor is at the ceiling: below the ceiling the measured contribution remains correct. */
#define LIGHT_PROBE_SEC 300
#define LIGHT_PROBE_OFF 1.5
#define PTZ_MOTION_GRACE 3.0            /* s after a PTZ move: the encoder still sees the frame shift */

static struct {
    int mode;                           /* L_* from cfg.light */
    int force;                          /* -1 — day/night by sensor, 0 — day, 1 — night (API, not saved) */
    int night;
    int adc_ok, adc, amb, offset;       /* sensor; light level without own lamp (adc - offset); contribution of the lamp */
    int pre_adc;                        /* sensor before switching the lamps, -1 — none: offset is refined after LIGHT_SETTLE */
    int offset_clean;                   /* offset was measured with the lamp off, not by the jump at switch-on */
    double cand_t, settle_until, adc_t;
    int white_on, bright;               /* white in hardware */
    double manual_until;                /* manual on: > 0 — until this time, -1 — until turned off, 0 — none */
    double auto_until;                  /* white_auto: light on motion until this time */
    double probe_next, probe_until;     /* do not measure earlier; > 0 — the lamp is off for a measurement until this time */
    int probe_day, probe_adc;           /* white: measurements in a row not below light_day; sensor with the lamp before the measurement */
    double ptz_t;                       /* when PTZ last moved */
    unsigned long motion_count;
    int def_night, def_day, def_hold;   /* board thresholds and delays (board_defaults), before vrec.conf */
} L = { .force = -1, .pre_adc = -1 };

/* Motion detector for illumination: the hal_motion map of the main channel (record.c), the main thread takes the result.
 * The grid is MS_COLS × MS_ROWS, the same as for zones (zones.c). */
static volatile int g_motion, g_motion_regions;

/* Encoder thread of the main channel, after each non-key frame: n cells with motion; moving — there is motion. */
void light_motion(int n, int moving)
{
    g_motion_regions = n;
    if (moving)
        g_motion = 1;
}

/* No hardware (hal_light_init failed) — modes are still tracked, but this has to be said once, not at every change. */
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

/* IR mode in hardware and in ISP: hardware only if IR on/off changed (the IR-cut pulse clicks),
 * ISP profile if b/w and colour changed. force — hardware in any case (start). */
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

/* What must be lit now — by mode, day/night, motion and manual switch-on — and send it to the hardware.
 * White and IR are never lit together: white → IR off, filter in place, ISP in colour. Order: when turning white on,
 * IR goes out first; when turning white off, white goes out first. */
static void light_apply(int force)
{
    double t = now_sec();
    int m = L.mode, n = L.night, w, ir, bright, lamps;

    w = L.manual_until != 0 || m == L_WHITE || (n && (m == L_WHITE_NIGHT || (m == L_WHITE_AUTO && L.auto_until > t)));
    ir = w || !n ? IR_OFF : m == L_IR_MONO || m == L_WHITE_AUTO ? IR_MONO : IR_OFF;
    bright = m == L_WHITE ? cfg.white_bright : 100;     /* brightness applies only to steady light; on event and at night — full */
    if (!force && w == L.white_on && ir == ir_hw_mode && (!w || bright == L.bright))
        return;
    lamps = w != L.white_on || (ir != IR_OFF) != (ir_hw_mode != IR_OFF);
    if (lamps) {                        /* the sensor will see own lamp: refine the contribution after LIGHT_SETTLE */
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
    zones_mute(-1, 3.0);                            /* lamps, filter, ISP profile: the picture changes by itself */
    if (lamps || force)
        msg("light: %s, %s: white %s, IR %s", LIGHT_MODES[m], n ? "night" : "day",
            w ? (L.manual_until ? "on (manual)" : m == L_WHITE_AUTO ? "on (motion)" : "on") : "off", ir_name(ir));
    L.white_on = w;
    L.bright = w ? bright : 0;
    if (!w && ir == IR_OFF) {           /* no own lamps — the sensor is clean */
        L.offset = 0;
        L.pre_adc = -1;
    }
    status_write(NULL);
}

/* A lit lamp — off for the measurement and back, bypassing light_apply: the mode does not change. */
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

/* Main thread, every 200 ms: sensor once a second, day/night change with the light_hold delay, motion, timers. */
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
    if (L.probe_until > 0) {            /* a measurement without own lamp is in progress */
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
        L.pre_adc = -1;                 /* do not recompute the contribution any more: white saturates the sensor, for IR it is already measured */
        L.settle_until = t + LIGHT_SETTLE;
        zones_mute(-1, 3.0);            /* the frame changes by itself again: white comes back or day (light_apply) */
        if (L.night)
            lamp_blink(1);
        else
            light_apply(0);
        return;
    }
    if (probe_due(t)) {
        zones_mute(-1, LIGHT_PROBE_OFF + 3.0);  /* the light goes out bypassing light_apply: zones do not judge during the probe either */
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

/* Start: day/night right away by the sensor (threshold — midpoint between light_night and light_day), lamps to hardware. */
void light_start(void)
{
    static struct vrec_cfg def;         /* not on the stack: the structure is kilobytes */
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
    /* The state is changed by the main thread without a lock, while status is written by the recording and photo threads: print from a copy, so that the fields
     * of one object are taken at one moment (as it was with a single fprintf). */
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
    } else {                            /* the sensor is not readable: sensor is null, the last value is in sensor_raw */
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
    json_int(&j, "def_night", S.def_night);     /* board defaults and the sensor ceiling — for the page sliders */
    json_int(&j, "def_day", S.def_day);
    json_int(&j, "def_hold", S.def_hold);
    json_int(&j, "sensor_max", hal_light_sensor_sat());
    json_int(&j, "motion_zones", g_motion_regions);
    json_uint(&j, "motion_count", S.motion_count);
    json_end(&j);
}

/* /tmp/vrec.light (after SIGUSR2), main thread. key=value words separated by spaces:
 *   mode=off|ir_mono|white|white_night|white_auto   daynight=auto|day|night (not saved)
 *   white=1 [sec=N] — light manually (sec=0 — until turned off): 100 %, in white mode as it is lit, white_bright;
 *   white=0 — turn off the manual and on-motion light
 *   white_bright= white_sec= light_night= light_day= light_hold= motion_min= — settings (the HTTP API writes them to vrec.conf too) */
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
            nn = iv;                    /* check the pair after the loop: the word order does not matter */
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

/* When vrec exits: the lamps do not go out by themselves. The filter stays where it was: the next run will set it.
 * Called both from main and via atexit: a repeated hal_light_deinit is safe. */
void light_stop(void)
{
    hal_light_deinit();
    L.white_on = 0;
}
