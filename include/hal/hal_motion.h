/*
 * hal_motion.h — motion detection.
 *
 * It is done in different ways, and the difference is substantial:
 *   V851SE: MotionSearch inside the encoder — motion is known only after a non-key frame
 *           has been encoded, the result is tied to macroblocks.
 *   ST426:  bgm.ko — a separate block that compares a downscaled luma frame with a reference one, independent
 *           of the encoder. The stock firmware does not load it, we load it ourselves.
 *
 * Common code (zones, recording events, white light on motion) needs the same answer from
 * both: how many areas of the frame are moving and where exactly. So the HAL returns an area map,
 * and what it was computed with is its own business.
 */
#ifndef IPCAM_HAL_MOTION_H
#define IPCAM_HAL_MOTION_H

struct pipe;

/*
 * Motion map of a frame: a cols x rows grid, one byte per cell.
 *
 * A cell value is the MOTION LEVEL 0..5, not a raw counter: 0 — quiet, 5 — motion is visible
 * even at the lowest sensitivity. The platform does the grading, because it measures in its own
 * units and they cannot be compared between platforms:
 *
 *   V851SE: the encoder's MotionSearch gives per-cell macroblock counters (total, intra, with a large
 *           vector, with a small one, with a large SAD); the level comes from three ratios with their own thresholds
 *           (thresholds 12/20/30 % verified on camera 2026-11-19).
 *   ST426:  bgm.ko marks changed pixels; the level comes from their share in a cell, with its own thresholds.
 *
 * Zones (src/core/zones.c) need only the level: how many cells of a zone are moving and how
 * confidently. How many cells must trigger at each sensitivity is decided by the common code.
 */
#define HAL_MOTION_MAX_LEVEL 5

struct hal_motion_map {
    const unsigned char *cells;         /* cols*rows levels 0..5; HAL memory, lives until the next poll */
    int cols, rows;
    int regions;                        /* how many connected areas the platform counted */
};

int hal_motion_enable(struct pipe *p);  /* 1 — enabled, 0 — the board cannot, -1 — error */
void hal_motion_disable(struct pipe *p);

/* Fresh motion map. 1 — there is a map, 0 — none yet (not ready), -1 — failure.
 * Called from the encoder thread of this pipeline. */
int hal_motion_poll(struct pipe *p, struct hal_motion_map *m);

#endif
