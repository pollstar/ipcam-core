# common.mk — общие правила сборки приложения. Подключается из Makefile проекта платы:
#
#   CORE  := $(abspath ../ipcam-core)        # где лежит этот репозиторий (submodule)
#   include $(CORE)/mk/common.mk             # после board.mk и флагов тулчейна
#
# Проект платы обязан задать до include:
#   BOARD_MK   путь к своему board.mk (список FEAT_* и BOARD_NAME)
#   CROSS      префикс тулчейна
#   HAL_SRC    свои файлы HAL (src/hal/*.c) — реализация include/hal/*.h
#   PLAT_SRC   свои платформенные модули конвейера (vi, venc, photo, osd-бэкенд, ...)
#   BUILD, OUT каталоги сборки и готового бинарника
#   CPPFLAGS   -I на заголовки SDK платформы
#   LDLIBS     библиотеки платформы
#
# Общий код ничего не знает ни о тулчейне, ни об SDK: он собирается теми же флагами,
# что и платформенный, и видит только include/ этого репозитория.

ifndef BOARD_MK
$(error не задан BOARD_MK: укажите файл конфигурации платы)
endif
include $(BOARD_MK)

# Цель по умолчанию — всегда "all" проекта платы, даже если он объявляет её ПОСЛЕ include:
# иначе ею станет первое правило отсюда (каталог $(BUILD)), и "make" без аргументов
# создаст каталог вместо сборки, молча и с видом успеха.
.DEFAULT_GOAL := all

CORE_INC := $(CORE)/include
CORE_SRC := $(CORE)/src/core

# ---------- из board.mk в -D ----------
# Каждая FEAT_* попадает в компилятор; выключенная (0) тоже, чтобы #if видел явный 0,
# а не «не определено» — так опечатка в имени не включит функцию молча.
FEATURES := PTZ ZOOM GUN NPU MOTION AUDIO SPEAKER LIGHT WIFI PHOTO RTSP WEBRTC OSD
BOARD_DEFS := $(foreach f,$(FEATURES),-DFEAT_$(f)=$(or $(FEAT_$(f)),0)) \
              -DBOARD_NAME='"$(BOARD_NAME)"'
ifdef VREC_CONF
BOARD_DEFS += -DVREC_CONF='"$(VREC_CONF)"'
endif
ifdef VREC_CONF
# Файлы PTZ лежат рядом с настройками: туда же их кладёт cgi-bin/api.
BOARD_DEFS += -DPTZ_PRESETS='"$(dir $(VREC_CONF))ptz.conf"' -DPTZ_LAST='"$(dir $(VREC_CONF))ptz.last"'
endif
ifdef ZONES_CONF
BOARD_DEFS += -DZONES_CONF='"$(ZONES_CONF)"'
endif

# Динамик: где лежат свои звуки и стоковые подсказки платы (сырой A-law, <имя>.g711a). Не задано —
# speaker.c берёт умолчание и стоковых не ищет.
ifdef SPK_SOUNDS
BOARD_DEFS += -DSPK_SOUNDS='"$(strip $(SPK_SOUNDS))"'
endif
ifneq ($(strip $(SPK_VOICE_DIRS)),)
BOARD_DEFS += -DSPK_VOICE_TRIES='$(foreach d,$(SPK_VOICE_DIRS),{"$(d)",".g711a"},)'
endif

CPPFLAGS += -I$(CORE_INC) $(BOARD_DEFS)

# ---------- общие модули ----------
# Только то, что уже лежит в src/core и собирается. Модули, ещё не отделённые от MPP
# (zoom), пока живут в проекте платы V851SE и
# переносятся сюда по одному; см. src/plat-pending/README.md.
#
# conf собирается всегда: умолчания и таблицу размеров ему даёт плата (board_defaults,
# board_frame_sizes), поэтому своих констант он не держит — см. include/core/defaults.h.
CORE_MODS := vrec pipe record status util json mux ring store event conf
# Под функцию платы: модуль собирается, только если она есть. Заглушки — в ipcam.h.
CORE_MODS += $(if $(filter 1,$(FEAT_PTZ)),ptz)
CORE_MODS += $(if $(filter 1,$(FEAT_OSD)),osd)
CORE_MODS += $(if $(filter 1,$(FEAT_NPU)),npu coco)
# Разбор выхода YOLO зовёт HAL платы. NPU_YOLO := 1 — в board.mk той, у которой сети YOLO.
CORE_MODS += $(if $(filter 1,$(FEAT_NPU)),$(if $(filter 1,$(NPU_YOLO)),yolo))
CORE_MODS += $(if $(filter 1,$(FEAT_SPEAKER)),speaker)
# Кодер AAC — vo-aacenc (tools/build_aacenc.sh). Его cppflags и .a подключает Makefile платы, как у live555.
CORE_MODS += $(if $(filter 1,$(FEAT_AUDIO)),audio)
CORE_MODS += $(if $(filter 1,$(FEAT_MOTION)),zones)
CORE_MODS += $(if $(filter 1,$(FEAT_LIGHT)),light)
CORE_MODS += $(if $(filter 1,$(FEAT_PHOTO)),photo)

# Сетевые модули — отдельными переключателями: их наличие от железа не зависит,
# но live555 и mbedTLS есть не в каждой сборке.
CORE_MODS += $(if $(filter 1,$(FEAT_WEBRTC)),webrtc)
CORE_CXX_MODS := $(if $(filter 1,$(FEAT_RTSP)),rtsp)

CORE_OBJ := $(addprefix $(BUILD)/core_,$(addsuffix .o,$(CORE_MODS))) \
            $(addprefix $(BUILD)/core_,$(addsuffix .o,$(CORE_CXX_MODS)))
HAL_OBJ  := $(addprefix $(BUILD)/,$(notdir $(HAL_SRC:.c=.o)))
PLAT_OBJ := $(addprefix $(BUILD)/,$(notdir $(PLAT_SRC:.c=.o)))

DEPFLAGS = -MMD -MP

# FEAT_* меняют код всех модулей (заглушки в заголовках), а make за флагами не следит: без этой зависимости
# после включения функции остальные объекты остались бы собранными с её заглушками, и линковка прошла бы молча.
$(CORE_OBJ) $(HAL_OBJ) $(PLAT_OBJ): $(BOARD_MK)

$(BUILD)/core_%.o: $(CORE_SRC)/%.c | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(DEPFLAGS) -c $< -o $@
$(BUILD)/core_%.o: $(CORE_SRC)/%.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(DEPFLAGS) -c $< -o $@

# ---------- версия общего кода ----------
# Коммит этого репозитория — в "core_version" файла /tmp/vrec.json; "-dirty" — собрано с незакоммиченными
# правками. Без git или вне репозитория — "unknown": --show-prefix пуст только в корне репозитория, иначе
# у копии ядра без .git версией стал бы коммит проекта платы.
CORE_VERSION := $(shell cd '$(CORE)' && p=$$(git rev-parse --show-prefix 2>/dev/null) && [ -z "$$p" ] && \
                        git describe --always --dirty --tags 2>/dev/null || echo unknown)
# make за версией не следит: файл переписывается, только когда она сменилась, и тянет за собой один status.o.
$(BUILD)/core_version: FORCE | $(BUILD)
	@echo '$(CORE_VERSION)' | cmp -s - $@ || echo '$(CORE_VERSION)' > $@
$(BUILD)/core_status.o: $(BUILD)/core_version
$(BUILD)/core_status.o: CPPFLAGS += -DCORE_VERSION='"$(CORE_VERSION)"'
.PHONY: FORCE
FORCE:

$(BUILD) $(OUT):
	mkdir -p $@

-include $(wildcard $(BUILD)/*.d)

# Что собрано — одной строкой, чтобы в логе сборки было видно конфигурацию платы.
.PHONY: core-info
core-info:
	@echo "плата:     $(BOARD_NAME)"
	@echo "ядро:      $(CORE_VERSION)"
	@echo "функции:   $(foreach f,$(FEATURES),$(if $(filter 1,$(FEAT_$(f))),$(f)))"
	@echo "общие:     $(CORE_MODS) $(CORE_CXX_MODS)"
	@echo "платформа: $(notdir $(HAL_SRC:.c=)) $(notdir $(PLAT_SRC:.c=))"
