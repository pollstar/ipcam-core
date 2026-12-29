# Checking the common code on a PC, without a camera, toolchain or SDK. The application is not built here: that is done by
# the board project via mk/common.mk.
#
#   make check                      all FEAT_* sets, status and script syntax
#   make check BOARD=<path>/board.mk   also the real board.mk of a board project
#   make check NET=0                without rtsp.cpp and webrtc.c, if there are no live555 and mbedTLS archives
#   make check-<set>                one set: st426, v851se, none, only_PTZ, no_PTZ, ...
#   make clean
#
# What is caught and what is not — tests/README.md.

ROOT := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
O    := $(ROOT)/out/check
NET  ?= 1
# Source archives of live555, mbedTLS, libsrtp and vo-aacenc: links are in the headers of tools/build_*.sh.
DL   ?= $(HOME)/openipc_v851se/sdk/dl
# The prefix is needed by the library build scripts: they do not accept an empty one.
HOST_CROSS ?= $(shell gcc -dumpmachine)-

# The sets are built in parallel; the caller's own -j takes precedence.
ifeq ($(filter -j% --jobserver%,$(MAKEFLAGS)),)
MAKEFLAGS += -j$(shell nproc)
endif
MAKEFLAGS += --no-print-directory

# Features that have code in src/core. For each — a set "only it" and a set "everything but it":
# this exposes a field or call forgotten outside #if FEAT_*. Network ones are built in the board sets.
FEATS := PTZ ZOOM GUN NPU MOTION AUDIO SPEAKER LIGHT PHOTO OSD
SETS  := none st426 v851se $(FEATS:%=only_%) $(FEATS:%=no_%) $(if $(BOARD),board)

.PHONY: check check-audio check-ptz check-zones clean scripts $(SETS:%=check-%)
check: $(SETS:%=check-%) scripts check-audio check-ptz check-zones
	@echo "make check: $(words $(SETS)) sets, all passed$(if $(filter 0,$(NET)), (WITHOUT rtsp and webrtc: NET=0))"

SUB = @+$(MAKE) -f $(ROOT)/tests/check.mk CORE=$(ROOT) O=$(O) SET=$(@:check-%=%)
NONET := FEAT_RTSP=0 FEAT_WEBRTC=0

ifneq ($(NET),0)
NETLIBS := $(O)/live555/cppflags $(O)/webrtc/cppflags
endif

# The AAC encoder is needed by any set with FEAT_AUDIO, including ones without network.
$(filter-out check-none,$(SETS:%=check-%)): $(O)/aacenc/cppflags

check-none:
	$(SUB) BOARD_MK=$(ROOT)/tests/boards/none.mk
check-st426 check-v851se: check-%: $(NETLIBS)
	$(SUB) BOARD_MK=$(ROOT)/tests/boards/$*.mk $(if $(filter 0,$(NET)),$(NONET))
check-board: $(NETLIBS)
	$(SUB) BOARD_MK=$(abspath $(BOARD)) $(if $(filter 0,$(NET)),$(NONET))
$(FEATS:%=check-only_%): check-only_%:
	$(SUB) BOARD_MK=$(ROOT)/tests/boards/none.mk FEAT_$*=1
$(FEATS:%=check-no_%): check-no_%:
	$(SUB) BOARD_MK=$(ROOT)/tests/boards/v851se.mk FEAT_$*=0 $(NONET)

# Libraries for the PC are built once with the same scripts as for the boards, and rebuilt after an edit
# of the script or patches. MAKEFLAGS is removed: the scripts have their own make -j.
LIB_ENV = env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL CROSS=$(HOST_CROSS) DL="$(DL)" OPT=-O1 CXXWARN=-w
$(O)/live555/cppflags: $(ROOT)/tools/build_live555.sh $(wildcard $(ROOT)/tools/live555-patches/*)
$(O)/webrtc/cppflags: $(ROOT)/tools/build_webrtc.sh $(wildcard $(ROOT)/tools/webrtc/*)
$(O)/aacenc/cppflags: $(ROOT)/tools/build_aacenc.sh
$(O)/live555/cppflags $(O)/webrtc/cppflags $(O)/aacenc/cppflags:
	@mkdir -p $(@D); echo "building $(notdir $(@D)) for the PC (once)"
	@$(LIB_ENV) DEST=$(@D) sh $< > $(@D).log 2>&1 \
	    || { rm -f $@; tail -15 $(@D).log >&2; \
	         echo "$(notdir $(@D)) failed to build, log: $(@D).log. No archives? Set DL=<directory> or NET=0" >&2; exit 1; }
	@touch $@

# audio.c in action: a fake microphone, the real encoder. ffmpeg is needed; the sets run in turn — audio.c has shared
# files in /tmp.
AT := $(O)/audio
check-audio: $(O)/aacenc/cppflags
	@mkdir -p $(AT)
	@gcc -O1 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers -Iinclude -Isrc/core \
	    -DFEAT_AUDIO=1 -DFEAT_RTSP=1 -DFEAT_WEBRTC=1 @$(O)/aacenc/cppflags tests/audio_test.c src/core/audio.c \
	    src/core/util.c src/core/json.c $(O)/aacenc/lib/libvo-aacenc.a -lpthread -lm -o $(AT)/audio_test
	@for c in aac g711a; do $(AT)/audio_test $$c $(AT)/$$c.bin > $(AT)/$$c.json 2> $(AT)/$$c.log \
	    && python3 -I tests/audio_check.py $(AT)/$$c.json $(AT)/$$c.bin $$c || { cat $(AT)/$$c.log >&2; exit 1; }; done

# ptz.c in action: fake motors with backlash and end stops. Command and state files are in the test directory, not in /tmp.
check-ptz:
	@mkdir -p $(O)/ptz
	@gcc -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers -Iinclude -Isrc/core \
	    -DFEAT_PTZ=1 tests/ptz_test.c src/core/util.c src/core/json.c -lpthread -lm -o $(O)/ptz/ptz_test
	@cd $(O)/ptz && ./ptz_test 2> ptz.log || { tail -20 $(O)/ptz/ptz.log >&2; exit 1; }

# zones.c: whether a person falls into a zone by the NPU box.
check-zones:
	@mkdir -p $(O)/zones
	@gcc -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers -Iinclude -Isrc/core \
	    -DFEAT_PTZ=1 -DFEAT_NPU=1 -DFEAT_MOTION=1 -DFEAT_PHOTO=1 tests/zones_test.c src/core/util.c src/core/json.c \
	    -lpthread -lm -o $(O)/zones/zones_test
	@$(O)/zones/zones_test

# Camera scripts are executed by busybox ash, the closest to it on a PC is sh (dash).
SCRIPTS := $(wildcard $(addprefix $(ROOT)/,api.d/*.sh lib/*.sh runtime/*.sh runtime/app/*.sh tools/*.sh www/cgi-bin/api))
scripts:
	@for f in $(SCRIPTS); do sh -n $$f || exit 1; done; echo "ok  scripts ($(words $(SCRIPTS)))"

clean:
	rm -rf $(O)
