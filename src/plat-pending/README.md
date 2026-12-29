**English** | [Русский](README.ru.md)

# Not yet separated

The directory is empty: `osd.c`, `conf.c`, `vrec.c`, `pipe.c`, `record.c`, `light.c`, `ptz.c`, `photo.c` and `audio.c` are already separated from Allwinner MPP and are
in `src/core/`.

`zoom.c` remains: it is still in the V851SE board project (`openipc_v851se/app/src/vrec/`). The directory is kept as a place for the next module being
moved and as a reminder that the move is not finished.

## What remained for the V851SE when `vrec.c` was moved

The V851SE itself has not yet been switched to the common `vrec.c` and builds with its own copy. When it is switched, this
will go into its `hal_video.c`:

- `AW_MPI_SYS_*`, `log_init`, the cedarc log level, `ALSA_CONFIG_PATH` — into `hal_video_init`;
- switching the sensor to 25 fps and its guard (`sensor_check`, `sensor_fail`, `sensor_restore`) — to the
  capture; a once-a-second call may be needed, which the contract does not have yet;
- `mpp_log_json` and `sensor_json` — into `hal_video_json`;
- `Bind` and `EnableVirChn` — into `hal_venc_create`, `StartRecvPic` — into `hal_venc_start`.

## What remained for the V851SE when `light.c` was moved

The V851SE itself builds with its own copy. When it is switched, its `hal_light.c` will take:

- IR — GPIO 131; IR-cut — GPIO 138 together with a TMI8150 pulse (`tmi_ircut`) — `hal_ir_led`, `hal_ircut_set`;
- white — sysfs pwm2, period 50 µs, inverted polarity, `enable=0` does not turn the light off — `hal_white_led`;
- sensor — `/sys/class/gpadc/data` — `hal_light_sensor`; ceiling 1790 — `hal_light_sensor_sat`.

A difference from the old copy: on exit the IR goes off too, not only the white light. The ISP profile is now loaded by `pipe_start`;
that call has to be removed from `vi.c`.

## What remained for the V851SE when `ptz.c` was moved

The common `ptz.c` talks to the motors only through `hal_ptz.h`. The TMI8150 code stayed entirely in the old copy
(`openipc_v851se/app/src/vrec/ptz.c`). When switched, the V851SE `hal_ptz.c` will take:

- the SPI exchange, chip enable (GPIO224), `tmi_init`; "the chip has come out of reset" — `hal_ptz_needs_homing`;
- the chip counter is 13-bit, so travel longer than 8191 steps has to be split by hand, and `hal_ptz_pos` assembled from the start of travel and
  the distance covered;
- `tmi_ircut` and the mutex shared with the motors — needed by its `hal_light.c`;
- the working range of `ptz_period` is 155..159: above 159 the speed is non-monotonic, below 136 the motor loses steps.

## What remained for the V851SE when `photo.c` was moved

The common `photo.c` takes a ready JPEG through `hal_snap_get` / `hal_snap_release`. In the old copy
(`openipc_v851se/app/src/vrec/photo.c`) there remain:

- a second VI channel as the snapshot source and a check of free ION memory before it;
- `photo_zoom` — enlarging the snapshot via GDC;
- OSD overlay onto the JPEG;
- the guard for a hung encoder: in the common code `photo_stuck()` is always 0, `photo_exit_claim()` always 1.

## What remained for the V851SE when `npu.c` was moved

The common `npu.c` receives ready boxes from `hal_npu.h`. The V851SE itself builds with its own copy
(`openipc_v851se/app/src/vrec/npu.c`). When switched, its `hal_npu.c` will take:

- VIPLite: loading the model via mmap, buffers, flushing them, copying outputs into cached memory — `hal_npu_init`,
  `hal_npu_run`; decoding is `yolo.c` from `src/core` (`NPU_YOLO := 1` in `board.mk`), the network type is `hal_npu_info`;
- a separate VIPP for the model input (vipp + 4), mirroring, letterbox — `hal_npu_open` / `hal_npu_close`; boxes
  are to be returned already without the padding;
- frames of this VIPP pile up in the VirChn. The old thread read every one, the common one calls `hal_npu_run` only `npu_rate` times a
  second: the HAL must discard the accumulated ones itself and take the freshest;
- the inference frame is `hal_npu_frame`: NV12 without padding, for NV21 models swap U and V. The frame lies in the network's input
  buffer, which is one for both sensors — so another source is not run between `run` and `release`.

`vipp`, `frames` and `post_cpu_ms` are gone from `/tmp/vrec.json`; `model` is the network type from the HAL, `input` has no "nv12"/"nv21".

## What remained for the V851SE when `audio.c` was moved

The common `audio.c` takes PCM through `hal_ai_*` and encodes it itself (vo-aacenc, own A-law). The V851SE itself builds with its own
copy (`openipc_v851se/app/src/vrec/audio.c`). When switched, its `hal_audio.c` will take:

- `AW_MPI_AI_*` together with AEC and ANS (`ai_aec_en`, `aec_delay_ms`, `ai_ans_en`) — `hal_ai_start`, `hal_ai_get`,
  `hal_ai_release`;
- the ALSA mixer: `MIC1 gain volume` — `hal_ai_gain`, `MIC1 Switch` — turn on in `hal_ai_start`, turn off in
  `hal_ai_stop`, including without `start`;
- `AW_MPI_AENC_*` is not needed. Keeping the hardware encoder would mean bringing packets back into the contract; no reason to for now.

The separate packet thread was not carried over from the copy: encoding runs in the capture thread.

## How to move a module

On the modules done so far the order turned out as follows:

1. **Find what exactly in the module is platform-specific.** Not only SDK calls: `conf.c` had no MPP calls
   at all, and the platform-specific things turned out to be *numbers* — motor travel, frame sizes, the path to the
   NPU model. One camera's defaults in common code are the same coupling as a direct SDK call.
2. **Describe the boundary before editing.** `include/hal/hal_overlay.h` for overlay,
   `include/core/defaults.h` for settings. The boundary is written for both boards at once: if the second
   board lacks a primitive (Fullhan has no box outlines), this is solved at the boundary — by returning -1 and
   a fallback path, not by `#if` on the platform name.
3. **Check the build on the extreme feature sets**, not only on your own: all `FEAT_*` at 1 and
   all at 0. The fields of `struct vrec_cfg` are split by `#if FEAT_*`, and code that touches them
   must be split the same way.
4. **Delete the old copy** once the old board moves to the common module too. Two copies of one module diverge within a week.

## What remained for the V851SE when `speaker.c` was moved

The common `speaker.c` plays only through `hal_audio.h` (`hal_ao_*`); there is no ALSA in it any more. The V851SE itself
builds with its own copy (`openipc_v851se/app/src/vrec/speaker.c`). When switched, its `hal_audio.c` will take:

- `plughw:0,0`, S16 mono 16 kHz, 100 ms buffer — `hal_ao_start`, `hal_ao_send`, `snd_pcm_drain` — `hal_ao_drain`;
- the amplifier: `LINEOUT volume` = 27, `LINEOUT Switch`, `SPK Switch` — in `hal_ao_start` / `hal_ao_stop`
  (`hal_ao_stop` without `start` simply turns the amplifier off);
- the AEC reference: open and prepare `hw:1,0` for the duration of output (`ref_open`) — in `hal_ao_start`;
- the amplifier guard: MPP at capture start and the stock ALSA hook leave `SPK Switch` on; the old copy
  checked and turned it off once a second. The contract has no such call — turn it off in `hal_ai_start` after starting
  capture, or by a timer of its own in the HAL;
- paths: `SPK_SOUNDS := /media/custom/sounds`, `SPK_VOICE_DIRS := /usr/bin/VoiceGeneral /usr/bin/VoiceEN` in `board.mk`.
