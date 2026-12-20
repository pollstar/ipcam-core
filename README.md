# ipcam-core

Общая часть приложения для IP-камер: запись на карту, RTSP/WebRTC, зоны, PTZ, фото, OSD,
HTTP API и страница управления. Железо сюда не попадает — для него есть HAL
([include/hal/](include/hal/)), который реализует каждый проект платы у себя.

Репозиторий подключается в проект камеры как submodule и собирается его Makefile'ом.
Что именно собирать, решает **файл конфигурации платы** (`board.mk`), а не правка общего кода.

Откуда это: выделено из приложения `vrec` проекта `openipc_v851se` (Allwinner V851SE) при
переносе на `openipc_st426_8m` (Fullhan FH8852V201).

## Как это устроено

```
include/core/board.h    FEAT_* — что есть на плате; значения приходят из board.mk как -D
include/core/core.h     struct vrec_cfg, struct pipe — общее состояние (без типов MPP)
include/core/ipcam.h    интерфейсы общих модулей; у отсутствующей функции — static inline заглушки
include/core/log.h      vmsg
include/hal/            контракт с железом: видео, PTZ, подсветка, движение, NPU, звук
src/core/               сами общие модули
www/ api.d/ lib/        страница управления, HTTP/JSON API, shell-библиотеки
mk/common.mk            общие правила сборки: из FEAT_* в -D и в список модулей
```

Правило границы: **общий код спрашивает «есть ли функция», а не «какая это платформа»**.
Проверок вида `#if HAL_FULLHAN` в `src/core/` быть не должно — для различий железа есть HAL.
Если такую проверку хочется написать, значит в HAL не хватает вызова.

## Конфигурация платы

Проект камеры кладёт рядом с приложением свой `board.mk`:

```makefile
BOARD_NAME  := st426-8m
FEAT_GUN    := 0        # второй оптики нет → один конвейер, полей gun_* нет совсем
FEAT_ZOOM   := 0        # оптического зума нет
FEAT_PTZ    := 1        # поворотная платформа есть
FEAT_MOTION := 1
FEAT_NPU    := 1
VREC_CONF   := /mnt/sdcard/custom/app/vrec.conf
```

Выключенная функция убирается целиком: её модуль не компилируется, её поля исчезают из
`struct vrec_cfg`, а вызовы к ней разрешаются в заглушки. Это проверяется:

```
$ make core-info                       # ST426
плата:    st426-8m
функции:  PTZ NPU MOTION WIFI PHOTO RTSP OSD
общие:    vrec conf status util json pipe record mux ring store event ptz npu yolo zones photo rtsp

$ make core-info BOARD_MK=.../v851se-board.mk
плата:    v851se
функции:  PTZ ZOOM GUN NPU MOTION AUDIO SPEAKER LIGHT PHOTO RTSP WEBRTC OSD
общие:    ... ptz zoom npu yolo light audio speaker zones photo webrtc rtsp
```

У ST426 при этом `NPIPES=1` и `sizeof(cfg)=1944`, у V851SE — `NPIPES=2` и `3040`.

Полный список `FEAT_*` — в [include/core/board.h](include/core/board.h), по одному на функцию,
со значением по умолчанию 0. В компилятор уходят все, включая выключенные (явным `=0`), чтобы
опечатка в имени не включила функцию молча.

## Подключение к проекту платы

```makefile
CORE     ?= $(abspath ../../../ipcam-core)
BOARD_MK := $(abspath board.mk)
HAL_SRC  := $(wildcard src/hal/*.c)     # реализация include/hal/*.h
PLAT_SRC := $(wildcard src/plat/*.c)    # платформенные модули конвейера
include $(CORE)/mk/common.mk
```

До `include` проект задаёт `CROSS`, `CFLAGS`, `CPPFLAGS` (пути к заголовкам SDK), `LDLIBS`,
`BUILD`, `OUT`. Общий код собирается теми же флагами, что платформенный, и видит только
`include/` этого репозитория.

Проверить, что заголовки согласованы с конкретным `board.mk`, можно без тулчейна и SDK:

```sh
make headers        # каждый заголовок компилируется хостовым cc с -DFEAT_* этой платы
```

## Что требуется от платформы

Минимум, чтобы приложение поехало, — [hal_video.h](include/hal/hal_video.h): инициализация MPP,
захват, кодер, выдача кадров (`hal_venc_get`/`hal_venc_release`). Остальные HAL нужны только под
те `FEAT_*`, которые включены.

Разброс железа, под который граница уже проведена:

| | V851SE | ST426-8M |
|---|---|---|
| MPP | Allwinner `AW_MPI_*`, SDK открыт | Fullhan `FH_*`, SDK закрыт |
| PTZ | TMI8150 по SPI, шаги считает приложение | `motor.ko`, `/dev/motor-*`, шаги считает ядро |
| Движение | MotionSearch внутри кодера | `bgm.ko`, моделирование фона отдельно от кодера |
| Оптика | два сенсора + коммутатор MIPI, зум | один сенсор, без зума |

Поэтому, например, `hal_ptz` — это «оси в шагах», а не «импульсы на обмотки»: по одну сторону
границы осталось и ручное управление чипом, и ядровой драйвер. Хоминг, пресеты, учёт «умер на
ходу» — общие, в `src/core/ptz.c`.
