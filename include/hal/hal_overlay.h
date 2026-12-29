/*
 * hal_overlay.h — overlaying a ready picture on video (OSD, boxes, privacy masks).
 *
 * The common code (src/core/osd.c) draws by itself: font, line layout, strftime, object boxes,
 * mask polygons — all of these are pixels in its own buffer and do not depend on the platform. The HAL
 * is left with just "show this buffer on top of such-and-such channel":
 *
 *   V851SE: AW_MPI_RGN_Create / AttachToChn / SetBitMap — Allwinner MPP regions.
 *   ST426:  VPU graphics layer (GOSD) on a VPSS channel — the stock command FH_VPSS_SetChnGraphV2.
 *           The layer lies before the encoder: one text overlay for H.264 and JPEG, there is no region for the JPEG channel.
 *
 * Buffer format is ARGB1555 (as on both platforms): 16 bits per pixel, the top bit is transparency.
 * Per-pixel alpha: bit 15 = 1 — the pixel is visible, 0 — transparent.
 *
 * The common code aligns region size and position to 16 pixels (align16 in osd.c): both
 * platforms require it (on Allwinner — mpi_venc.c checkRegionValidForVenc). One pixel format per
 * channel, it cannot be changed on a region already set up.
 *
 * A region is set up once per channel and then only rewritten (hal_overlay_update):
 * recreating it on every frame is expensive, and on some platforms also unsafe —
 * the result buffer is reallocated without a lock shared with the encoder thread.
 */
#ifndef IPCAM_HAL_OVERLAY_H
#define IPCAM_HAL_OVERLAY_H

#include <stdint.h>

enum { HAL_OVL_VENC, HAL_OVL_VI };      /* on top of the encoder (gets into the stream) or on top of the capture */

/* Set up a region on a channel. handle — what the platform returned, used by the common code.
 * target — HAL_OVL_*, chn — encoder channel or capture channel number.
 * w, h — buffer size in pixels, x, y — where to put it in the frame. -1 — error. */
int hal_overlay_create(int target, int chn, int x, int y, int w, int h);

/* Rewrite the region contents: argb1555 is w*h*2 bytes. */
int hal_overlay_update(int handle, const uint16_t *argb1555, int w, int h);

/* Show or hide without destroying the region. */
int hal_overlay_show(int handle, int on);

void hal_overlay_destroy(int handle);

/* The channel is hung (see photo.c): forget the region without calling anything on the platform. */
void hal_overlay_forget(int handle);

/*
 * Privacy masks. On the platforms this is a separate mechanism, cheaper than overlaying a picture:
 * solid rectangles are filled by the hardware block. n — number of rectangles, 4 numbers each
 * (x, y, w, h) in frame pixels. n == 0 — remove all. -1 — the platform cannot do masks,
 * and then the common code draws them with a regular overlay.
 */
int hal_mask_set(int chn, const int *rects, int n);

/*
 * Object boxes (NPU). The third primitive: not a picture and not a fill, but the OUTLINE of a rectangle.
 *
 *   V851SE: ORL_RGN on VI — VIPP itself draws into its output frame. So the boxes get into
 *           H.264 and photos too, and are applied before the encoder's GDC zoom: the box grows with the picture.
 *   ST426:  there is no outline primitive; the HAL draws the lines itself in a separate VPU layer, 1 bit per pixel.
 *
 * target — HAL_OVL_*, chn — channel. rects — 4 numbers each (x, y, w, h) in frame pixels, n of them;
 * n == 0 — remove all. thick — line thickness in pixels.
 *
 * At setup the common code calls with n == 0: -1 here means the platform cannot do boxes, and there will be none (there is
 * no fallback path in osd.c). -1 with n > 0 — it did not work now, the next run will retry.
 */
int hal_box_set(int target, int chn, const int *rects, int n, int thick);

#endif
