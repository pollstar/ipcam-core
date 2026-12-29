/*
 * defaults.h — what in the settings is set by the board, not by the common code.
 *
 * conf.c knows the mechanics: read vrec.conf, parse key=value, apply command line
 * switches, check consistency, emit the "config" object in /tmp/vrec.json. But the NUMBERS themselves are
 * a property of the camera, not of the mechanics: motor travel, frame sizes, sensor rate, path to the
 * NPU model are specific to each board. Keeping them in common code means storing another camera's constants there.
 *
 * So a board project must provide two definitions (usually src/plat/defaults.c):
 *
 *   board_defaults()    — fill struct vrec_cfg with default values. Called first,
 *                         before vrec.conf is read. Fields the board does not touch remain
 *                         zero: zero for all keys is a meaningful "off" or "auto".
 *   board_frame_sizes() — table of allowed frame sizes and the bitrates for them.
 *
 * What EXACTLY the board must set, otherwise the camera will not come up (checked in check_cfg):
 *   width, height, fps, sensor_fps   — without them there is nothing to encode;
 *   status                           — where to write the state;
 *   rtsp_path (with rtsp_port)       — otherwise the stream is not addressable;
 *   container, full_policy           — strings, an empty string has no reasonable meaning.
 * The rest may be left unset: 0 turns a feature off rather than breaking startup.
 */
#ifndef IPCAM_DEFAULTS_H
#define IPCAM_DEFAULTS_H

struct vrec_cfg;

/*
 * Allowed frame size and the bitrate for it (kbit/s at fps_ref, see board_frame_sizes).
 * The set of sizes is not a matter of taste: on Allwinner scaling in VIPP requires multiples of 16,
 * and the amount of memory limits it from above. The board lists what really works on it.
 */
struct frame_size {
    int w, h, kbps;
};

/*
 * Size table: returns its start, puts the number of entries into *n.
 *
 * fps_steps / *nfps — allowed frame rates (ascending). A rate above sensor_fps
 * conf.c rejects itself, it need not be listed in the table.
 *
 * fps_ref — the rate to which the kbps in the table refer: at another rate conf.c recalculates
 * (auto_kbps). Zero here is a board error, division by zero.
 */
const struct frame_size *board_frame_sizes(int *n, const int **fps_steps, int *nfps, int *fps_ref);

/* Default values. Called before vrec.conf and before the command line switches. */
void board_defaults(struct vrec_cfg *c);

/*
 * Verbosity of the platform SDK log (keys log_level, log_burst): what the levels mean and how many messages
 * from one place to pass is known only to the SDK itself, so the variables are defined by the board. A board without its
 * own log still has to define them, even if nobody looks at them: the keys stay in vrec.conf,
 * so that the settings file does not differ between cameras.
 */
extern int board_log_level;             /* 0..3 */
extern int board_log_burst;             /* messages from one place, 0 — no limit */

#endif
