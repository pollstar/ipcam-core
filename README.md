**English** | [Русский](README.ru.md)

# ipcam-core

The common part of an IP camera application and its environment on the camera: recording to the card, RTSP/WebRTC,
zones, PTZ, photos, OSD, HTTP API, control page, startup order and upload to the card.
Hardware code does not belong here — for that there is the HAL ([include/hal/](include/hal/)), which each
board project implements on its own side.

The repository is added to a camera project as a submodule and built by its Makefile.
What exactly gets built is decided by the **board configuration file** (`board.mk`), not by editing the common code.

Where it comes from: split out of the `vrec` application and the environment of the `openipc_v851se` project
(Allwinner V851SE) while porting to `openipc_st426_8m` (Fullhan FH8852V201).

## How it is organized

```
include/core/board.h    FEAT_* — what the board has; values come from board.mk as -D
include/core/core.h     struct vrec_cfg, struct pipe — shared state (without MPP types)
include/core/ipcam.h    interfaces of the common modules; a missing feature has static inline stubs
include/core/log.h      vmsg
include/hal/            contract with the hardware: video, PTZ, illumination, motion, NPU, audio
src/core/               the common modules themselves
www/ api.d/ lib/        control page, HTTP/JSON API, shell libraries
runtime/                startup on the camera: start.sh, app/run.sh, settings templates
tools/                  upload over SSH and building static utilities
mk/common.mk            common build rules: from FEAT_* to -D and to the module list
tests/                  make check: build on a PC with HAL stubs and various FEAT_* sets
doc/runtime.md          startup order, boundary with the platform, order of moving things out
```

The code is half the job: the application needs an environment (our own busybox, SSH, httpd, time, logs,
restart after a crash). Its common part is in [`runtime/`](runtime/) and [`tools/`](tools/),
and the boundary is described in [doc/runtime.md](doc/runtime.md). The platform-specific part — the entry point into the stock
boot and `start.local.sh` — stays in the board project.

The boundary rule: **common code asks "is there such a feature", not "which platform is this"**.
There should be no checks like `#if HAL_FULLHAN` in `src/core/` — the HAL exists for hardware differences.
If you feel like writing such a check, it means the HAL is missing a call.

## Version on the camera

`/tmp/vrec.json` contains `core_version` — the `ipcam-core` commit that `vrec` was built from; `-dirty` at
the end means there were uncommitted changes, `unknown` means it was built without git. `make core-info` shows the same before the build.

## Board configuration

A camera project puts its own `board.mk` next to the application:

```makefile
BOARD_NAME  := st426-8m
FEAT_GUN    := 0        # no second lens → one pipeline, no gun_* fields at all
FEAT_ZOOM   := 0        # no optical zoom
FEAT_PTZ    := 1        # there is a pan-tilt platform
FEAT_MOTION := 1
FEAT_NPU    := 1
VREC_CONF   := /mnt/sdcard/custom/app/vrec.conf
```

A disabled feature is removed entirely: its module is not compiled, its fields disappear from
`struct vrec_cfg`, and calls to it resolve to stubs. This is checked:

```
$ make core-info                       # ST426
board:    st426-8m
features: PTZ WIFI
common:   vrec pipe record status util json mux ring store event conf ptz

$ make core-info BOARD_MK=.../v851se-board.mk
board:    v851se
features: PTZ ZOOM GUN NPU MOTION AUDIO SPEAKER LIGHT PHOTO RTSP WEBRTC OSD
common:   ... ptz zoom npu yolo light audio speaker zones photo webrtc rtsp
```

Here the ST426 has `NPIPES=1` and `sizeof(cfg)=1944`, the V851SE `NPIPES=2` and `3040`.

The full list of `FEAT_*` is in [include/core/board.h](include/core/board.h), one per feature,
with a default value of 0. All of them are passed to the compiler, including disabled ones (as an explicit `=0`), so that
a typo in a name does not silently enable a feature.

## Adding it to a board project

```makefile
CORE     ?= $(abspath ../../../ipcam-core)
BOARD_MK := $(abspath board.mk)
HAL_SRC  := $(wildcard src/hal/*.c)     # implementation of include/hal/*.h
PLAT_SRC := $(wildcard src/plat/*.c)    # platform pipeline modules
include $(CORE)/mk/common.mk
```

Before the `include` the project sets `CROSS`, `CFLAGS`, `CPPFLAGS` (paths to the SDK headers), `LDLIBS`,
`BUILD`, `OUT`. The common code is built with the same flags as the platform code and sees only
the `include/` of this repository.

Whether the headers agree with a particular `board.mk` can be checked without a toolchain or SDK:

```sh
make headers        # each header is compiled by the host cc with the -DFEAT_* of this board
```

To check the common code itself on the feature sets of all boards, run in this repository before committing:

```sh
make check          # what it catches and what it does not: tests/README.md
```

## Running on the camera

The application needs an environment: our own busybox, SSH, httpd for the page and API, time, logs and
restart after a crash. Its common part is here, the platform part is in the board project:

```
runtime/start.sh          startup order; a service is brought up if its script is on the card
runtime/app/run.sh        running the application with a supervisor (start|stop|restart|status)
runtime/app/app.conf.sample   what to run (APP, ARGS, LIBS, RMMOD, restart policy)
runtime/etc/*.sample      settings templates: network, time, ports, log copying
tools/deploy.sh           upload to the card over SSH, without pulling the card out
tools/build_live555.sh    the RTSP server library and patches to it; needed with FEAT_RTSP=1
tools/build_jsonfilter.sh JSON parsing utility; without it cgi-bin/api answers 500
```

A board project adds:

- **an entry point** into the stock boot — each camera has its own, there is no common code;
- `start.local.sh` with the functions `local_early` and `local_late` — kernel modules, card partitions,
  diagnostics;
- `app/app.conf`, `etc/net.conf` — settings with this board's paths and names;
- wrappers around `tools/*` with `CROSS`, `DL`, `DEST`, `SD_SRC`, `SD_DEST`.

The startup order and the reasons for it, the boundary with the platform and the order of moving out the rest are
[doc/runtime.md](doc/runtime.md).

## What is required of the platform

The minimum for the application to run is [hal_video.h](include/hal/hal_video.h): MPP initialization,
capture, encoder, frame delivery (`hal_venc_get`/`hal_venc_release`). The other HALs are needed only for
the `FEAT_*` that are enabled.

The range of hardware for which the boundary has already been drawn:

| | V851SE | ST426-8M |
|---|---|---|
| MPP | Allwinner `AW_MPI_*`, SDK is open | Fullhan `FH_*`, SDK is closed |
| PTZ | TMI8150 over SPI, the application counts steps | `motor.ko`, `/dev/motor-*`, the kernel counts steps |
| Motion | MotionSearch inside the encoder | `bgm.ko`, frame comparison separate from the encoder |
| Optics | two sensors + MIPI switch, zoom | one sensor, no zoom |

That is why, for example, `hal_ptz` is "axes in steps" and not "pulses to the windings": both manual
control of a chip and a kernel driver stayed on one side of the boundary. Homing, presets and tracking of "died
while moving" are common, in `src/core/ptz.c`.

## License

[GPL-3.0-or-later](LICENSE): anyone may use, study and change the project. If you distribute it, changed or not, including
as built firmware, you must do so under the same license and provide the source code.

`www/mpegts.js` is a third-party library under [its own license](www/mpegts.js.LICENSE).
