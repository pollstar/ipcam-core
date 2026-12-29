/*
 * event.c — recording event window (ROADMAP_SD 5.13, 5.15): rec_mode=1 — people in the frame (NPU), rec_mode=2 — a zone
 * event (zones.c). A detection extends the window by event_post s; while it is open, record.c writes the pipeline's file.
 */
#define LOG_TAG "vrec"
#include <pthread.h>
#include <stdio.h>

#include "core/core.h"

/* Event recording: until what moment (now_sec) to write. Written by the NPU thread, read by the encoder threads. */
static pthread_mutex_t g_emtx = PTHREAD_MUTEX_INITIALIZER;
static double g_event_until[2];         /* per pipeline */
static unsigned long g_event_count[2];

static void event_extend(int i)
{
    double t = now_sec();                   /* one reading: both "window closed" and the new deadline */

    if (t >= g_event_until[i])
        g_event_count[i]++;
    g_event_until[i] = t + cfg.event_post;
}

void vrec_person_seen(int src)
{
    if (cfg.rec_mode != 1)                  /* 2 — recording on zone events, 0 — recording is continuous, no events */
        return;
    pthread_mutex_lock(&g_emtx);
    event_extend(src ? 1 : 0);              /* own sensor only: without its own NPU there are no events — nothing is recorded on event */
    pthread_mutex_unlock(&g_emtx);
}

void vrec_zone_seen(int src)
{
    if (cfg.rec_mode != 2)
        return;
    pthread_mutex_lock(&g_emtx);
    event_extend(src ? 1 : 0);
    pthread_mutex_unlock(&g_emtx);
}

int event_active(int src)
{
    int on;

    pthread_mutex_lock(&g_emtx);
    on = now_sec() < g_event_until[src ? 1 : 0];
    pthread_mutex_unlock(&g_emtx);
    return on;
}

double event_left(int src)
{
    double l;

    pthread_mutex_lock(&g_emtx);
    l = g_event_until[src ? 1 : 0] - now_sec();
    pthread_mutex_unlock(&g_emtx);
    return l > 0 ? l : 0;
}

void event_json(FILE *f)                /* "event" object for /tmp/vrec.json */
{
    struct json j;
    double t, l0, l1;

    pthread_mutex_lock(&g_emtx);
    t = now_sec();
    l0 = g_event_until[0] - t;
    l1 = g_event_until[1] - t;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_str_kv(&j, "mode", cfg.rec_mode == 2 ? "zones" : cfg.rec_mode ? "event" : "continuous");
    json_bool(&j, "active", l0 > 0);
    json_num(&j, "left", l0 > 0 ? l0 : 0.0, 1);
    json_uint(&j, "count", g_event_count[0]);
    json_bool(&j, "gun_active", l1 > 0);
    json_num(&j, "gun_left", l1 > 0 ? l1 : 0.0, 1);
    json_uint(&j, "gun_count", g_event_count[1]);
    json_end(&j);
    pthread_mutex_unlock(&g_emtx);
}
