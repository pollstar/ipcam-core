/*
 * board.h — what this board has. FEAT_* values come from the platform's board.mk
 * as -DFEAT_*; here are only the defaults and the flags derived from them.
 *
 * Rule: common code does not ask "which platform is this", it asks "is there the feature".
 * Checks like #if HAL_FULLHAN in src/core/ are forbidden — for differences there is the HAL (include/hal).
 */
#ifndef IPCAM_BOARD_H
#define IPCAM_BOARD_H

/* ---------- board features; 0 — absent, a stub is built ---------- */

#ifndef FEAT_PTZ
#define FEAT_PTZ 0                      /* pan/tilt platform */
#endif
#ifndef FEAT_ZOOM
#define FEAT_ZOOM 0                     /* optical or digital zoom with steps */
#endif
#ifndef FEAT_GUN
#define FEAT_GUN 0                      /* second optics (separate sensor + pipeline) */
#endif
#ifndef FEAT_NPU
#define FEAT_NPU 0                      /* neural accelerator */
#endif
#ifndef FEAT_MOTION
#define FEAT_MOTION 0                   /* motion detection */
#endif
#ifndef FEAT_AUDIO
#define FEAT_AUDIO 0                    /* microphone */
#endif
#ifndef FEAT_SPEAKER
#define FEAT_SPEAKER 0                  /* speaker */
#endif
#ifndef FEAT_LIGHT
#define FEAT_LIGHT 0                    /* IR illumination, IR-cut, white light */
#endif
#ifndef FEAT_WIFI
#define FEAT_WIFI 0
#endif
#ifndef FEAT_PHOTO
#define FEAT_PHOTO 0                    /* JPEG snapshots and thumbnails */
#endif
#ifndef FEAT_OSD
#define FEAT_OSD 0                      /* overlaying text and boxes on the picture */
#endif

/* Network features: independent of hardware but require their libraries in the build. */
#ifndef FEAT_RTSP
#define FEAT_RTSP 0                     /* live555 */
#endif
#ifndef FEAT_WEBRTC
#define FEAT_WEBRTC 0                   /* mbedTLS + libsrtp */
#endif

/* How many pipelines: main + gun. Common code walks pipes[0..NPIPES-1]. */
#if FEAT_GUN
#define NPIPES 2
#else
#define NPIPES 1
#endif

/* Board name for /tmp/vrec.json and the banner; set in board.mk via -DBOARD_NAME=... */
#ifndef BOARD_NAME
#define BOARD_NAME "unknown"
#endif

#endif
