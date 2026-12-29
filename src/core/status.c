/*
 * status.c — vrec state in /tmp/vrec.json (ROADMAP_SD 5.5): read by cgi-bin/api. Each module prints its own objects
 * itself (store_json, audio_json, ...), here are the common order and the process and pipeline fields.
 */
#define LOG_TAG "vrec"
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

#include "core/core.h"
#include "hal/hal_video.h"

pthread_mutex_t g_smtx = PTHREAD_MUTEX_INITIALIZER;     /* struct pipe fields "under g_smtx", photo and snapshot counters */

/* Process state for /tmp/vrec.json (pipeline 0 fields are at the top level, as before gun). */
static struct {
    const char *state;
    double started;
} vst = { .state = "starting" };

void status_init(void)
{
    vst.started = now_sec();
}

/* Pipeline statistics into the current object: fps, kbps (actual), bitrate (CBR target), frames, no_frame, rtsp_clients,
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

/* /tmp/vrec.json: written to a temporary file and renamed, the reader does not see half of it.
 * Top level — the process and the main pipeline; "gun" — the second pipeline (a flat object) or null.
 * Readers (cgi-bin/api, mqtt.sh, onvif-ptz.sh) parse the file with jsonfilter, object nesting does not matter to them
 * (ROADMAP_SD 5.46). Order matters in three places: "pid" is the first key (cgi-bin/api and mqtt.sh check by the start
 * of the file whether its writer is alive; the same in vrec.ptz.json), "mode" is the first key of the "light" and "event" objects (the poll every 2 s
 * in mqtt.sh parses the text without starting processes). */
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
    json_str_kv(&j, "core_version", CORE_VERSION);      /* ipcam-core commit, from mk/common.mk */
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
    /* Modules print their objects themselves. */
    hal_video_json(&j);                 /* platform keys: sensor, SDK log, exposure */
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
