# One FEAT_* set: build the common code via mk/common.mk, link with stubs, check the status.
# Called from the root Makefile: CORE, O, SET, BOARD_MK, FEAT_* come from there.

CC      := gcc
CXX     := g++
BUILD   := $(O)/$(SET)
OUT     := $(BUILD)/out
HAL_SRC := $(CORE)/tests/stubs/hal.c $(CORE)/tests/stubs/modules.c
PLAT_SRC := $(CORE)/tests/stubs/defaults.c $(CORE)/tests/stubs/main.c

# -Wundef: otherwise a typo in a FEAT_* name inside #if silently reads as 0.
# -Wsign-compare is off: on 64 bit it fires where the types match on the boards.
# -Wformat-truncation too: the common code deliberately lets snprintf truncate long names and paths.
WARN     := -Werror -Wall -Wextra -Wundef -Wno-unused-parameter -Wno-missing-field-initializers -Wno-sign-compare \
            -Wno-format-truncation
CFLAGS   := -O0 -pipe $(WARN)
CXXFLAGS := -O0 -pipe -Werror -Wall -Wno-unused-parameter

include $(CORE)/mk/common.mk

ALL_OBJ := $(CORE_OBJ) $(HAL_OBJ) $(PLAT_OBJ)
$(ALL_OBJ): $(CORE)/tests/check.mk $(CORE)/mk/common.mk

# the application's main is renamed: our own one is in tests/stubs/main.c.
$(BUILD)/core_vrec.o: CPPFLAGS += -Dmain=vrec_main

LINK := $(CC)
ifneq ($(filter 1,$(FEAT_RTSP)),)
$(BUILD)/core_rtsp.o: CPPFLAGS += @$(O)/live555/cppflags
$(BUILD)/core_rtsp.o: $(O)/live555/cppflags
NET_LIBS += $(addprefix $(O)/live555/lib/lib,liveMedia.a groupsock.a BasicUsageEnvironment.a UsageEnvironment.a)
LINK := $(CXX)
endif
ifneq ($(filter 1,$(FEAT_WEBRTC)),)
$(BUILD)/core_webrtc.o: CPPFLAGS += @$(O)/webrtc/cppflags
$(BUILD)/core_webrtc.o: $(O)/webrtc/cppflags
NET_LIBS += $(addprefix $(O)/webrtc/lib/lib,mbedtls.a mbedx509.a mbedcrypto.a srtp2.a)
endif

ifneq ($(filter 1,$(FEAT_AUDIO)),)
$(BUILD)/core_audio.o: CPPFLAGS += @$(O)/aacenc/cppflags
$(BUILD)/core_audio.o: $(O)/aacenc/cppflags
NET_LIBS += $(O)/aacenc/lib/libvo-aacenc.a
endif

$(BUILD)/%.o: $(CORE)/tests/stubs/%.c | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD)/vrec: $(ALL_OBJ)
	$(LINK) $^ $(NET_LIBS) -lpthread -lm -o $@

.PHONY: all
.SILENT:
all: $(BUILD)/vrec
	$(BUILD)/vrec $(BUILD)/vrec.json > $(BUILD)/config.json 2> $(BUILD)/run.log \
	    || { echo "$(SET): vrec rejected the settings" >&2; cat $(BUILD)/run.log >&2; exit 1; }
	grep -qF '"core_version":"$(CORE_VERSION)"' $(BUILD)/vrec.json || { echo "$(SET): no core_version in the status" >&2; exit 1; }
	python3 -I $(CORE)/tests/json_check.py $(BUILD)/config.json $(BUILD)/vrec.json
	echo "ok  $(SET): $(or $(strip $(foreach f,$(FEATURES),$(if $(filter 1,$(FEAT_$(f))),$(f)))),no features)"
