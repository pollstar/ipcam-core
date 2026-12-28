# Проверка общего кода на ПК, без камеры, тулчейна и SDK. Приложение здесь не собирается: это делает
# проект платы через mk/common.mk.
#
#   make check                      все наборы FEAT_*, статус и синтаксис скриптов
#   make check BOARD=<путь>/board.mk   ещё и настоящий board.mk проекта платы
#   make check NET=0                без rtsp.cpp и webrtc.c, если нет архивов live555 и mbedTLS
#   make check-<набор>              один набор: st426, v851se, none, only_PTZ, no_PTZ, ...
#   make clean
#
# Что ловится и что нет — tests/README.md.

ROOT := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
O    := $(ROOT)/out/check
NET  ?= 1
# Архивы исходников live555, mbedTLS и libsrtp: ссылки — в шапках tools/build_live555.sh и build_webrtc.sh.
DL   ?= $(HOME)/openipc_v851se/sdk/dl
# Префикс нужен скриптам сборки библиотек: пустой они не принимают.
HOST_CROSS ?= $(shell gcc -dumpmachine)-

# Наборы собираются параллельно; свой -j у вызывающего важнее.
ifeq ($(filter -j% --jobserver%,$(MAKEFLAGS)),)
MAKEFLAGS += -j$(shell nproc)
endif
MAKEFLAGS += --no-print-directory

# Функции, у которых есть код в src/core. По каждой — набор «только она» и набор «всё, кроме неё»:
# так видно поле или вызов, забытые вне #if FEAT_*. Сетевые собираются в наборах плат.
FEATS := PTZ ZOOM GUN NPU MOTION AUDIO SPEAKER LIGHT PHOTO OSD
SETS  := none st426 v851se $(FEATS:%=only_%) $(FEATS:%=no_%) $(if $(BOARD),board)

.PHONY: check clean scripts $(SETS:%=check-%)
check: $(SETS:%=check-%) scripts
	@echo "make check: наборов $(words $(SETS)), всё в порядке$(if $(filter 0,$(NET)), (БЕЗ rtsp и webrtc: NET=0))"

SUB = @+$(MAKE) -f $(ROOT)/tests/check.mk CORE=$(ROOT) O=$(O) SET=$(@:check-%=%)
NONET := FEAT_RTSP=0 FEAT_WEBRTC=0

ifneq ($(NET),0)
NETLIBS := $(O)/live555/cppflags $(O)/webrtc/cppflags
endif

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

# Библиотеки для ПК собираются один раз теми же скриптами, что и для плат, и пересобираются после правки
# скрипта или патчей. MAKEFLAGS убран: у скриптов свой make -j.
LIB_ENV = env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL CROSS=$(HOST_CROSS) DL="$(DL)" OPT=-O1 CXXWARN=-w
$(O)/live555/cppflags: $(ROOT)/tools/build_live555.sh $(wildcard $(ROOT)/tools/live555-patches/*)
$(O)/webrtc/cppflags: $(ROOT)/tools/build_webrtc.sh $(wildcard $(ROOT)/tools/webrtc/*)
$(O)/live555/cppflags $(O)/webrtc/cppflags:
	@mkdir -p $(@D); echo "сборка $(notdir $(@D)) для ПК (один раз)"
	@$(LIB_ENV) DEST=$(@D) sh $< > $(@D).log 2>&1 \
	    || { rm -f $@; tail -15 $(@D).log >&2; \
	         echo "$(notdir $(@D)) не собран, журнал: $(@D).log. Нет архивов — DL=<каталог> или NET=0" >&2; exit 1; }
	@touch $@

# Скрипты камеры исполняет busybox ash, на ПК ближайший к нему — sh (dash).
SCRIPTS := $(wildcard $(addprefix $(ROOT)/,api.d/*.sh lib/*.sh runtime/*.sh runtime/app/*.sh tools/*.sh www/cgi-bin/api))
scripts:
	@for f in $(SCRIPTS); do sh -n $$f || exit 1; done; echo "ok  скрипты ($(words $(SCRIPTS)))"

clean:
	rm -rf $(O)
