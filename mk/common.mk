# common.mk — common application build rules. Included from the Makefile of the board project:
#
#   CORE  := $(abspath ../ipcam-core)        # where this repository is (submodule)
#   include $(CORE)/mk/common.mk             # after board.mk and the toolchain flags
#
# The board project must set before the include:
#   BOARD_MK   path to its board.mk (the FEAT_* list and BOARD_NAME)
#   CROSS      toolchain prefix
#   HAL_SRC    own HAL files (src/hal/*.c) — the implementation of include/hal/*.h
#   PLAT_SRC   own platform modules of the pipeline (vi, venc, photo, osd backend, ...)
#   BUILD, OUT build directory and ready binary directory
#   CPPFLAGS   -I for the platform SDK headers
#   LDLIBS     platform libraries
#
# The common code knows nothing about the toolchain or the SDK: it is built with the same flags
# as the platform code, and sees only the include/ of this repository.

ifndef BOARD_MK
$(error BOARD_MK is not set: specify the board configuration file)
endif
include $(BOARD_MK)

# The default goal is always the board project's "all", even if it declares it AFTER the include:
# otherwise the first rule from here would become it (the $(BUILD) directory), and "make" without arguments
# would create a directory instead of building, silently and looking like success.
.DEFAULT_GOAL := all

CORE_INC := $(CORE)/include
CORE_SRC := $(CORE)/src/core

# ---------- from board.mk into -D ----------
# Every FEAT_* goes to the compiler; a disabled one (0) too, so that #if sees an explicit 0
# and not "undefined" — this way a typo in a name does not silently enable a feature.
FEATURES := PTZ ZOOM GUN NPU MOTION AUDIO SPEAKER LIGHT WIFI PHOTO RTSP WEBRTC OSD
BOARD_DEFS := $(foreach f,$(FEATURES),-DFEAT_$(f)=$(or $(FEAT_$(f)),0)) \
              -DBOARD_NAME='"$(BOARD_NAME)"'
ifdef VREC_CONF
BOARD_DEFS += -DVREC_CONF='"$(VREC_CONF)"'
endif
ifdef VREC_CONF
# PTZ files live next to the settings: cgi-bin/api puts them there too.
BOARD_DEFS += -DPTZ_PRESETS='"$(dir $(VREC_CONF))ptz.conf"' -DPTZ_LAST='"$(dir $(VREC_CONF))ptz.last"'
endif
ifdef ZONES_CONF
BOARD_DEFS += -DZONES_CONF='"$(ZONES_CONF)"'
endif

# Speaker: where own sounds and the board's stock prompts are (raw A-law, <name>.g711a). If not set —
# speaker.c takes the default and does not look for stock ones.
ifdef SPK_SOUNDS
BOARD_DEFS += -DSPK_SOUNDS='"$(strip $(SPK_SOUNDS))"'
endif
ifneq ($(strip $(SPK_VOICE_DIRS)),)
BOARD_DEFS += -DSPK_VOICE_TRIES='$(foreach d,$(SPK_VOICE_DIRS),{"$(d)",".g711a"},)'
endif

CPPFLAGS += -I$(CORE_INC) $(BOARD_DEFS)

# ---------- common modules ----------
# Only what already lives in src/core and builds. Modules not yet separated from MPP
# (zoom) live in the V851SE board project for now and
# are moved here one by one; see src/plat-pending/README.md.
#
# conf is always built: the board gives it the defaults and the size table (board_defaults,
# board_frame_sizes), so it keeps no constants of its own — see include/core/defaults.h.
CORE_MODS := vrec pipe record status util json mux ring store event conf
# Per board feature: the module is built only if the feature exists. Stubs are in ipcam.h.
CORE_MODS += $(if $(filter 1,$(FEAT_PTZ)),ptz)
CORE_MODS += $(if $(filter 1,$(FEAT_OSD)),osd)
CORE_MODS += $(if $(filter 1,$(FEAT_NPU)),npu coco)
# The board HAL calls the YOLO output parser. NPU_YOLO := 1 — in the board.mk of a board with YOLO networks.
CORE_MODS += $(if $(filter 1,$(FEAT_NPU)),$(if $(filter 1,$(NPU_YOLO)),yolo))
CORE_MODS += $(if $(filter 1,$(FEAT_SPEAKER)),speaker)
# The AAC encoder is vo-aacenc (tools/build_aacenc.sh). Its cppflags and .a are wired in by the board Makefile, as for live555.
CORE_MODS += $(if $(filter 1,$(FEAT_AUDIO)),audio)
CORE_MODS += $(if $(filter 1,$(FEAT_MOTION)),zones)
CORE_MODS += $(if $(filter 1,$(FEAT_LIGHT)),light)
CORE_MODS += $(if $(filter 1,$(FEAT_PHOTO)),photo)

# Network modules are separate switches: their presence does not depend on the hardware,
# but not every build has live555 and mbedTLS.
CORE_MODS += $(if $(filter 1,$(FEAT_WEBRTC)),webrtc)
CORE_CXX_MODS := $(if $(filter 1,$(FEAT_RTSP)),rtsp)

CORE_OBJ := $(addprefix $(BUILD)/core_,$(addsuffix .o,$(CORE_MODS))) \
            $(addprefix $(BUILD)/core_,$(addsuffix .o,$(CORE_CXX_MODS)))
HAL_OBJ  := $(addprefix $(BUILD)/,$(notdir $(HAL_SRC:.c=.o)))
PLAT_OBJ := $(addprefix $(BUILD)/,$(notdir $(PLAT_SRC:.c=.o)))

DEPFLAGS = -MMD -MP

# FEAT_* change the code of all modules (stubs in the headers), and make does not track flags: without this dependency
# after enabling a feature the other objects would stay built with its stubs, and linking would succeed silently.
$(CORE_OBJ) $(HAL_OBJ) $(PLAT_OBJ): $(BOARD_MK)

$(BUILD)/core_%.o: $(CORE_SRC)/%.c | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(DEPFLAGS) -c $< -o $@
$(BUILD)/core_%.o: $(CORE_SRC)/%.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(DEPFLAGS) -c $< -o $@

# ---------- common code version ----------
# The commit of this repository goes into "core_version" of /tmp/vrec.json; "-dirty" — built with uncommitted
# changes. Without git or outside a repository — "unknown": --show-prefix is empty only at the repository root, otherwise
# for a copy of the core without .git the version would be the commit of the board project.
CORE_VERSION := $(shell cd '$(CORE)' && p=$$(git rev-parse --show-prefix 2>/dev/null) && [ -z "$$p" ] && \
                        git describe --always --dirty --tags 2>/dev/null || echo unknown)
# make does not track the version: the file is rewritten only when it changes, and pulls in just status.o.
$(BUILD)/core_version: FORCE | $(BUILD)
	@echo '$(CORE_VERSION)' | cmp -s - $@ || echo '$(CORE_VERSION)' > $@
$(BUILD)/core_status.o: $(BUILD)/core_version
$(BUILD)/core_status.o: CPPFLAGS += -DCORE_VERSION='"$(CORE_VERSION)"'
.PHONY: FORCE
FORCE:

$(BUILD) $(OUT):
	mkdir -p $@

-include $(wildcard $(BUILD)/*.d)

# What got built, in one line, so that the board configuration is visible in the build log.
.PHONY: core-info
core-info:
	@echo "board:     $(BOARD_NAME)"
	@echo "core:      $(CORE_VERSION)"
	@echo "features:  $(foreach f,$(FEATURES),$(if $(filter 1,$(FEAT_$(f))),$(f)))"
	@echo "common:    $(CORE_MODS) $(CORE_CXX_MODS)"
	@echo "platform:  $(notdir $(HAL_SRC:.c=)) $(notdir $(PLAT_SRC:.c=))"
