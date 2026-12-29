/*
 * hal_light.h — IR illumination, mechanical IR-cut, white light, light sensor.
 *
 * The common logic (modes, day/night by two measurements, white light on motion, hold) is in
 * src/core/light.c. Only what this is done with in hardware lives here: on V851SE the IR-cut
 * pulse goes through the same TMI8150 as the motors, and therefore sits under a mutex shared with PTZ;
 * on another board it may be a pair of GPIOs. The HAL hides such a dependency inside itself.
 */
#ifndef IPCAM_HAL_LIGHT_H
#define IPCAM_HAL_LIGHT_H

enum { HAL_IR_OFF, HAL_IR_ON };         /* position of the mechanical IR-cut filter */

int hal_light_init(void);               /* lamps off, filter not touched */
void hal_light_deinit(void);            /* turn everything off; calling again is safe */

int hal_ircut_set(int mode);            /* HAL_IR_*: pulse to the filter mechanics */
int hal_ir_led(int on);                 /* IR LEDs */
int hal_white_led(int percent);         /* white light, 0..100; a board without dimming — 0 or 100 */

/* Light sensor (ADC, GPIO or an estimate from the ISP exposure): higher means brighter.
 * Returns 0 and a value 0..4095 in board units (thresholds light_night, light_day are in the same ones), -1 — no sensor. */
int hal_light_sensor(int *value);
int hal_light_sensor_sat(void);         /* from this value on the sensor is saturated: it no longer distinguishes anything brighter */

#endif
