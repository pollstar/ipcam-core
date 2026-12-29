**English** | [Русский](README.ru.md)

# make check

Checking the common code on a PC: host gcc, HAL stubs and various `FEAT_*` sets. No camera, toolchain or SDK
is needed. Run before committing to `src/core`, `include` and `mk`.

```sh
make check                                  # all sets
make check BOARD=../board/board.mk          # also the real board.mk of a board
make check-no_PTZ                           # a single set
make check NET=0                            # without rtsp.cpp and webrtc.c
```

The first run builds live555, mbedTLS, libsrtp and vo-aacenc for the PC from the archives in `DL` (by default
`~/openipc_v851se/sdk/dl`); after that they are taken from `out/check`.

## Sets

- `none` — all features off; `st426` and `v851se` — the boards' features. `v851se` enables everything.
- `only_X` — a single feature; `no_X` — everything except it, without the network modules.

The boards' features are recorded in `boards/`. If a board project's `board.mk` changed, update it here too.

## What is caught

- a field or a call of a feature the set does not have, outside `#if FEAT_*`; a typo in a `FEAT_*` name;
- a changed HAL signature and a new call without an implementation;
- invalid JSON in `config` and `/tmp/vrec.json`: an empty `*_json` stub, a duplicate key;
- shell script syntax;
- `make check-audio`: `audio.c` with a fake microphone and a real encoder — timestamps against the video clock,
  the muting window, A-law, packets for the recording file, `mic_gain` on the fly. Needs `ffmpeg`;
- `make check-ptz`: `ptz.c` with fake motors — homing, stops on the move, restart and backlash: the position in
  the state must match the position of the head;
- `make check-zones`: `zones.c` — whether a person falls into a zone by the NPU box, including one clipped by the bottom of the frame.

## What is not caught

- work with the hardware and the video pipeline itself: the stubs give no frames, the threads are not started;
- differences of the 32-bit build: type sizes, `printf` formats, soft-float. Only a board build sees them;
- whether a particular board's HAL matches the contract: its `hal_*.c` are not built here;
- runtime errors in the scripts, and the control page.

## When the contract changes

A new function in `include/hal` — add a stub to `stubs/hal.c`. `zoom.c` moved — remove
its section from `stubs/modules.c`. A new `FEAT_*` — add it to `FEATS` in the root `Makefile`.
