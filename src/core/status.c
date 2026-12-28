/*
 * status.c — состояние vrec в /tmp/vrec.json (ROADMAP_SD 5.5): читает cgi-bin/api. Свои объекты каждый модуль
 * печатает сам (store_json, audio_json, ...), здесь — общий порядок и поля процесса и конвейеров.
 */
#define LOG_TAG "vrec"
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_video.h"

pthread_mutex_t g_smtx = PTHREAD_MUTEX_INITIALIZER;     /* поля struct pipe «под g_smtx», счётчики фото и снимков */

/* Состояние процесса для /tmp/vrec.json (поля конвейера 0 — на верхнем уровне, как до gun). */
static struct {
    const char *state;
    double started;
} vst = { .state = "starting" };

void status_init(void)
{
    vst.started = now_sec();
}

/* Статистика конвейера в текущий объект: fps, kbps (факт), bitrate (цель CBR), frames, no_frame, rtsp_clients,
 * webrtc_clients, file. */
static void json_pipe_stats(struct json *j, const struct pipe *p)
{
    json_num(j, "fps", p->fps_now, 1);
    json_num(j, "kbps", p->kbps_now, 0);
    json_int(j, "bitrate", p->kbps);
    json_uint(j, "frames", p->frames);
    json_uint(j, "no_frame", p->no_frame);
    json_int(j, "rtsp_clients", p->clients);
    json_int(j, "webrtc_clients", p->wclients);
    json_str_kv(j, "file", p->file);
}

/* /tmp/vrec.json: пишется во временный файл и переименовывается, читатель не видит половину.
 * Верхний уровень — процесс и основной конвейер; "gun" — второй конвейер (плоский объект) или null.
 * Читатели (cgi-bin/api, mqtt.sh, onvif-ptz.sh) разбирают файл jsonfilter-ом, вложенность объектов для них не важна
 * (ROADMAP_SD 5.46). Порядок важен в трёх местах: "pid" — первый ключ (cgi-bin/api и mqtt.sh проверяют по началу
 * файла, жив ли писавший; то же в vrec.ptz.json), "mode" — первый ключ объектов "light" и "event" (опрос раз в 2 с
 * в mqtt.sh разбирает текст без запуска процессов). */
void status_write(const char *state)
{
    char tmp[sizeof(cfg.status) + 8];
    struct json j;
    FILE *f;

    pthread_mutex_lock(&g_smtx);
    if (state)
        vst.state = state;
    if (!cfg.status[0])
        goto out;
    snprintf(tmp, sizeof(tmp), "%s.tmp", cfg.status);
    f = fopen(tmp, "w");
    if (!f)
        goto out;
    json_open(&j, f);
    json_obj(&j, NULL);
    json_int(&j, "pid", getpid());
    json_str_kv(&j, "state", vst.state);
    json_str_kv(&j, "core_version", CORE_VERSION);      /* коммит ipcam-core, из mk/common.mk */
    json_num(&j, "started", vst.started, 2);
    json_num(&j, "updated", now_sec(), 2);
    json_pipe_stats(&j, &pipes[0]);
    if (npipes > 1) {
        const struct pipe *g = &pipes[1];

        json_obj(&j, "gun");
        json_str_kv(&j, "state", g->state);
        json_int(&j, "vipp", g->vipp);
        json_str_kv(&j, "rtsp_path", g->rtsp >= 0 ? g->rtsp_path : "");
        json_pipe_stats(&j, g);
        json_end(&j);
    } else {
        json_null(&j, "gun");
    }
    /* Модули печатают свои объекты сами. */
    hal_video_json(&j);                 /* ключи платформы: сенсор, журнал SDK, экспозиция */
    store_json(json_raw(&j, "storage"));
    photo_json(json_raw(&j, "photo"));
    snap_json(json_raw(&j, "snap"));
    audio_json(json_raw(&j, "audio"));
    npu_json(json_raw(&j, "npu"), 0);
    npu_json(json_raw(&j, "npu_gun"), 1);
    event_json(json_raw(&j, "event"));
    osd_json(json_raw(&j, "osd"));
    light_json(json_raw(&j, "light"));
    zoom_json(json_raw(&j, "zoom"));
    json_config(json_raw(&j, "config"));
    json_end(&j);
    fputc('\n', f);
    file_commit(f, tmp, cfg.status);
out:
    pthread_mutex_unlock(&g_smtx);
}
