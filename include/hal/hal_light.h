/*
 * hal_light.h — ИК-подсветка, механический IR-cut, белый свет, датчик освещённости.
 *
 * Общая логика (режимы, день/ночь по двум замерам, белый по движению, удержание) — в
 * src/core/light.c. Сюда вынесено только то, чем это делается на железе: на V851SE импульс
 * IR-cut идёт через тот же TMI8150, что и моторы, и потому сидит под общим с PTZ мьютексом;
 * на другой плате это может быть пара GPIO. Такую связь HAL прячет внутри себя.
 */
#ifndef IPCAM_HAL_LIGHT_H
#define IPCAM_HAL_LIGHT_H

enum { HAL_IR_OFF, HAL_IR_ON };         /* положение механического фильтра IR-cut */

int hal_light_init(void);
void hal_light_deinit(void);            /* погасить всё */

int hal_ircut_set(int mode);            /* HAL_IR_*: импульс на механику фильтра */
int hal_ir_led(int on);                 /* ИК-светодиоды */
int hal_white_led(int percent);         /* белый свет, 0..100; плата без регулировки — 0 или 100 */

/* Датчик освещённости (ADC, GPIO или оценка по экспозиции ISP).
 * Возвращает 0 и значение 0..1023, -1 — датчика нет. */
int hal_light_sensor(int *value);

#endif
