/*
 * pipe.c — the pipeline as a whole: capture (sensor + ISP) → encoder, with overlay and zoom. 0 — main, 1 — gun.
 * Here is how to build and tear down a pipeline; when to do it is decided by main (vrec.c), with what — by the HAL (hal_video.h).
 */
#define LOG_TAG "vrec"
#include <string.h>

#include "core/core.h"
#include "hal/hal_video.h"

struct pipe pipes[NPIPES];
int npipes;

void pipe_init(struct pipe *p, int id)
{
    memset(p, 0, sizeof(*p));
    p->id = id;
    p->rtsp = -1;
    p->webrtc = -1;
    p->state = "starting";
    if (id == 0) {
        p->vipp = cfg.vipp;
        p->width = cfg.width;
        p->height = cfg.height;
        p->fps = cfg.fps;
        p->kbps = cfg.kbps ? cfg.kbps : auto_kbps(p->width, p->height, p->fps);
        p->rot180 = cfg.rot180;
        p->rec = cfg.rec;
        p->rtsp_path = cfg.rtsp_path;
        p->suffix = "";
    }
#if FEAT_GUN
    else {
        p->vipp = 1;
        p->width = cfg.gun_width;
        p->height = cfg.gun_height;
        p->fps = cfg.gun_fps;
        p->kbps = cfg.gun_kbps ? cfg.gun_kbps : auto_kbps(p->width, p->height, p->fps);
        p->rot180 = cfg.gun_rot180;
        p->rec = cfg.rec && cfg.gun_rec;          /* record=0 turns recording off for both */
        p->rtsp_path = cfg.gun_rtsp_path;
        p->suffix = "_gun";
    }
#endif
}

int pipe_start(struct pipe *p)
{
    if (hal_vi_start(p))
        return -1;
    p->vipp_on = 1;
    p->isp_on = 1;                                  /* from here on light.c changes the profile on the fly */
    hal_isp_load_cfg(p, ir_hw_mode);
    if (hal_venc_create(p))
        return -1;
    p->venc_on = 1;
    osd_attach_vi(p->id, p->vipp, p->width, p->height);    /* people boxes (osd_items=boxes); if it failed — without them */
    if (p->id == 0)
        zoom_start(p);
    /* The encoder is already up but has seen no frames. If it failed — video without OSD. */
#if FEAT_ZOOM
    osd_attach(p->id, p->id, p->width, p->height, p->id == 0 && cfg.zoom);
#else
    osd_attach(p->id, p->id, p->width, p->height, 0);
#endif
    return 0;
}

int pipe_run(struct pipe *p)
{
    p->recv_on = 1;                                 /* before the call: after a failure it has to be stopped too */
    if (hal_venc_start(p))
        return -1;
    if (hal_venc_header(p, &p->hdr, &p->hdr_len)) {
        p->hdr = NULL;
        p->hdr_len = 0;
        msg("%s: no SPS/PPS from encoder", pipe_name(p));
    }
    return 0;
}

/* The encoder thread is already stopped. The order is the reverse of building: the encoder stops accepting, the overlay is removed,
 * the encoder is deleted, then the capture. */
void pipe_stop(struct pipe *p)
{
    if (p->id == 0)
        zoom_stop();
    osd_detach_vi(p->id);
    if (p->recv_on)
        hal_venc_stop(p);
    p->recv_on = 0;
    osd_detach(p->id);
    p->hdr = NULL;
    p->hdr_len = 0;
    if (p->venc_on)
        hal_venc_destroy(p);
    p->venc_on = 0;
    p->isp_on = 0;
    if (p->vipp_on)
        hal_vi_stop(p);
    p->vipp_on = 0;
}

int pipe_running(const struct pipe *p)
{
    return p->recv_on && p->thread_on && !p->done && !p->stop;
}

/* store.c: one of the pipelines is writing the file — do not delete. */
int vrec_file_open(const char *path)
{
    int open = 0;

    pthread_mutex_lock(&g_smtx);
    for (int i = 0; i < npipes; i++)
        if (pipes[i].file[0] && !strcmp(pipes[i].file, path))
            open = 1;
    pthread_mutex_unlock(&g_smtx);
    return open;
}
