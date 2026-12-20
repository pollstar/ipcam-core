/*
 * event.c — окно события записи (ROADMAP_SD 5.13, 5.15): rec_mode=1 — люди в кадре (NPU), rec_mode=2 — событие
 * зоны (zones.c). Детекция продлевает окно на event_post с; пока оно открыто, record.c пишет файл конвейера.
 */
#define LOG_TAG "vrec"
#include <pthread.h>
#include <stdio.h>

#include "core/core.h"

/* Запись по событию: до какого момента (now_sec) писать. Пишет поток NPU, читают потоки кодеров. */
static pthread_mutex_t g_emtx = PTHREAD_MUTEX_INITIALIZER;
static double g_event_until[2];         /* по конвейерам */
static unsigned long g_event_count[2];

static void event_extend(int i)
{
    double t = now_sec();                   /* один отсчёт: и «окно закрыто», и новый срок */

    if (t >= g_event_until[i])
        g_event_count[i]++;
    g_event_until[i] = t + cfg.event_post;
}

void vrec_person_seen(int src)
{
    if (cfg.rec_mode != 1)                  /* 2 — пишется по событиям зон, 0 — запись непрерывная, событий нет */
        return;
    pthread_mutex_lock(&g_emtx);
    event_extend(src ? 1 : 0);              /* только свой сенсор: без своего NPU событий нет — по событию не пишется */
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

void event_json(FILE *f)                /* объект "event" для /tmp/vrec.json */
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
