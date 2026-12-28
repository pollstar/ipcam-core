/*
 * Общий модуль, которого в src/core ещё нет (src/plat-pending/README.md): zoom.c. Без него набор с FEAT_ZOOM не
 * линкуется. Перенесён — раздел отсюда убрать, иначе линковка скажет про двойное определение.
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
