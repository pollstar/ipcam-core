/*
 * board.h — что есть на этой плате. Значения FEAT_* приходят из board.mk платформы
 * как -DFEAT_*; здесь только значения по умолчанию и производные от них признаки.
 *
 * Правило: общий код не спрашивает «какая это платформа», он спрашивает «есть ли функция».
 * Проверки вида #if HAL_FULLHAN в src/core/ запрещены — для различий есть HAL (include/hal).
 */
#ifndef IPCAM_BOARD_H
#define IPCAM_BOARD_H

/* ---------- функции платы; 0 — нет, собирается заглушка ---------- */

#ifndef FEAT_PTZ
#define FEAT_PTZ 0                      /* поворотная платформа */
#endif
#ifndef FEAT_ZOOM
#define FEAT_ZOOM 0                     /* оптический или цифровой зум со ступенями */
#endif
#ifndef FEAT_GUN
#define FEAT_GUN 0                      /* вторая оптика (отдельный сенсор + конвейер) */
#endif
#ifndef FEAT_NPU
#define FEAT_NPU 0                      /* нейроускоритель */
#endif
#ifndef FEAT_MOTION
#define FEAT_MOTION 0                   /* детекция движения */
#endif
#ifndef FEAT_AUDIO
#define FEAT_AUDIO 0                    /* микрофон */
#endif
#ifndef FEAT_SPEAKER
#define FEAT_SPEAKER 0                  /* динамик */
#endif
#ifndef FEAT_LIGHT
#define FEAT_LIGHT 0                    /* ИК-подсветка, IR-cut, белый свет */
#endif
#ifndef FEAT_WIFI
#define FEAT_WIFI 0
#endif
#ifndef FEAT_PHOTO
#define FEAT_PHOTO 0                    /* снимки JPEG и миниатюры */
#endif
#ifndef FEAT_OSD
#define FEAT_OSD 0                      /* наложение текста и рамок на картинку */
#endif

/* Сетевые функции: от железа не зависят, но требуют своих библиотек в сборке. */
#ifndef FEAT_RTSP
#define FEAT_RTSP 0                     /* live555 */
#endif
#ifndef FEAT_WEBRTC
#define FEAT_WEBRTC 0                   /* mbedTLS + libsrtp */
#endif

/* Сколько конвейеров: основной + gun. Общий код ходит по pipes[0..NPIPES-1]. */
#if FEAT_GUN
#define NPIPES 2
#else
#define NPIPES 1
#endif

/* Имя платы для /tmp/vrec.json и баннера; задаётся в board.mk через -DBOARD_NAME=... */
#ifndef BOARD_NAME
#define BOARD_NAME "unknown"
#endif

#endif
