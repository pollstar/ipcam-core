/*
 * coco.h — names of the 80 COCO classes. All boards call classes by these names (npu_classes, hal_npu_label),
 * including those whose network is not YOLO: that is why the list is separate from yolo.c.
 */
#ifndef CORE_COCO_H
#define CORE_COCO_H

#define COCO_CLASSES 80

const char *coco_name(int cls);         /* NULL — no such number */
int coco_index(const char *name);       /* -1 — no such name */

#endif
