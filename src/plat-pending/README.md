# Ещё не разделённое

Модули, которые по смыслу общие, но пока содержат вызовы MPP Allwinner. Лежат здесь, а не в
`src/core/`, чтобы не создавать впечатления, будто они уже переносимы: `mk/common.mk` их не
собирает.

## osd.c + osd_font.h

1414 строк, из них платформенных — 32 вызова: `AW_MPI_RGN_Create`/`Destroy`/`AttachToChn`/
`DetachFromChn`/`SetBitMap`/`SetDisplayAttr`. Всё остальное — шрифт, раскладка строк, strftime,
рамки объектов, многоугольники масок приватности, пересчёт координат под зум и поворот головы —
от железа не зависит.

Граница под это уже описана: [`include/hal/hal_overlay.h`](../../include/hal/hal_overlay.h).
Соответствие прямое, обе платформы укладываются:

| osd.c сейчас | hal_overlay | ST426 (Fullhan) |
|---|---|---|
| `AW_MPI_RGN_Create` + `AttachToChn` | `hal_overlay_create` | `FH_VPSS_OpenOsdtext`, `FH_VPSS_SetOsd` |
| `AW_MPI_RGN_SetBitMap` | `hal_overlay_update` | `FH_VPSS_SetOsdAddr` |
| `AW_MPI_RGN_SetDisplayAttr` (bShow) | `hal_overlay_show` | `FH_VPSS_SetOsd` |
| `COVER_RGN` пул под маски | `hal_mask_set` | `FH_VPSS_SetMask` / `ClearMask` |

Формат буфера у обеих платформ ARGB1555, перекодировать не придётся.

Что сделать при переносе:

1. Завести в `osd.c` вместо прямых вызовов `hal_overlay_*`; дескриптор региона у платформы
   свой, поэтому `OSD_HANDLE_BASE + ch` заменить на handle, который вернул `hal_overlay_create`.
2. Пул регионов масок (`o->ncov`, `cover_attr`) свести к одному `hal_mask_set` со списком
   прямоугольников: у Fullhan это один вызов, пул не нужен.
3. Перенести файл в `src/core/` и добавить `osd` в `CORE_MODS` под `FEAT_OSD`.

Пока это не сделано, проект платы может собирать свою версию `osd.c` у себя в `src/plat/`.
