/*
 * coco.h — имена 80 классов COCO. Этими именами классы называют все платы (npu_classes, hal_npu_label),
 * в том числе те, у кого сеть не YOLO: поэтому список отдельно от yolo.c.
 */
#ifndef CORE_COCO_H
#define CORE_COCO_H

#define COCO_CLASSES 80

const char *coco_name(int cls);         /* NULL — нет такого номера */
int coco_index(const char *name);       /* -1 — нет такого имени */

#endif
