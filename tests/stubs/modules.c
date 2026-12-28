/*
 * Общие модули, которых в src/core ещё нет (src/plat-pending/README.md): audio.c и zoom.c. Без них набор с
 * FEAT_AUDIO или FEAT_ZOOM не линкуется. Модуль перенесён — его раздел отсюда убрать, иначе линковка
 * скажет про двойное определение.
 */
#include <string.h>

#include "core/core.h"

#if FEAT_AUDIO
int audio_codec_parse(const char *s)
{
    return !strcmp(s, "off") ? AUDIO_OFF : !strcmp(s, "aac") ? AUDIO_AAC : !strcmp(s, "g711a") ? AUDIO_G711A : -1;
}
void audio_mute(unsigned long long from_us, unsigned long long to_us) {}
int audio_aec_on(void) { return 0; }
int audio_rec_on(void) { return 0; }
int audio_rec_drain(struct mux *m, uint64_t upto_pts) { return 0; }
int audio_start(const struct audio_cfg *c) { return 0; }
void audio_stop(void) {}
void audio_json(FILE *f) { fputs("null", f); }
#endif

#if FEAT_ZOOM
volatile sig_atomic_t g_zoom_cmd;
void zoom_start(struct pipe *p) {}
void zoom_stop(void) {}
void zoom_command(void) {}
int zoom_tick(void) { return 0; }
void zoom_json(FILE *f) { fputs("null", f); }
int vrec_zoom_grade(void) { return 0; }
#endif
