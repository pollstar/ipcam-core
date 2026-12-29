/*
 * hal_ptz.h — pan-tilt platform motors.
 *
 * The boundary is drawn so that all the hardware variation we have already seen falls on different sides:
 *
 *   V851SE: TMI8150 over SPI (/dev/spidev3.0), EN via GPIO. The driver in the application counts the steps itself,
 *           no limit switches, homing is a move into the end stop with a margin. The same chip provides the IR-cut pulse.
 *   ST426:  motor.ko, /dev/motor-0 (pan) and /dev/motor-1 (tilt). The kernel counts the steps and keeps the position.
 *
 * So the HAL is "axes in steps", not "pulses to the windings". Everything above (commands from a file,
 * presets, the boot slot, JSON state, homing, tracking "died while moving") is common, in src/core/ptz.c.
 *
 * Position is everywhere in steps from the mechanical end stop: pan 0 — left (counterclockwise), tilt 0 — bottom.
 * All functions are called by one thread (ptz.c). Error — -1 and errno.
 */
#ifndef IPCAM_HAL_PTZ_H
#define IPCAM_HAL_PTZ_H

enum { PTZ_PAN, PTZ_TILT, PTZ_AXES };

struct hal_ptz_cfg {
    int pan_steps, tilt_steps;          /* full axis travel in steps */
    int period;                         /* step period, platform units */
};

int hal_ptz_init(const struct hal_ptz_cfg *c);  /* open the devices, stop the axes, power the driver */
void hal_ptz_deinit(void);                      /* stop the motors, close the devices */

/* Start a move of steps steps (signed) and return immediately; the common code learns of the end via hal_ptz_moving.
 * The axis is still at this moment. The counter does not leave 0..full travel, the homing of the common code accounts for this:
 * first hal_ptz_set_pos with a margin, then a move down by the same amount. */
int hal_ptz_move(int axis, int steps);
int hal_ptz_stop(int axis);             /* return when the axis has stopped */
int hal_ptz_moving(int axis);           /* 1 — moving, 0 — still, -1 — error */

int hal_ptz_pos(int axis, int *pos);    /* step counter, correct during a move too */
int hal_ptz_set_pos(int axis, int pos); /* declare the current position */

/* After hal_ptz_init: 1 — the driver has just been started, the previous position cannot be trusted. */
int hal_ptz_needs_homing(void);

#endif
