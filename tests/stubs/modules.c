/*
 * A common module that is not yet in src/core (src/plat-pending/README.md): zoom.c. Without it a set with FEAT_ZOOM does not
 * link. Once ported — remove the section from here, otherwise linking will report a duplicate definition.
 */
#include <string.h>

#include "core/core.h"

#if FEAT_ZOOM
volatile sig_atomic_t g_zoom_cmd;
void zoom_start(struct pipe *p) {}
void zoom_stop(void) {}
void zoom_command(void) {}
int zoom_tick(void) { return 0; }
void zoom_json(FILE *f) { fputs("null", f); }
int vrec_zoom_grade(void) { return 0; }
#endif
