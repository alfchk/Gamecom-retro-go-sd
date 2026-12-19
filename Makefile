# Tiger Game.com core for Retro-Go SD (Game & Watch)
#
#   make            build and pack gamecom.bin  (SD: /cores/)
#
# Games: /roms/gamecom/, .tgc or .bin files. Firmware: /bios/gamecom/internal.bin and
# external.bin. The machine is the nugget-tgc core (BSD-3-Clause, see LICENSE) in src/core,
# optimised for the Game & Watch; the console's side is src/main_gamecom.c. The SDK in sdk/
# comes from Retro-Go SD's external cores branch (see SDK_VERSION).

PROJECT_KIND ?= core

CORE_NAME   := gamecom
CORE_ENTRY  := app_main_gamecom
ROM_DIRNAME := gamecom

# tgc_core.c includes gamecom.c and sm8500.c (one translation unit: the CPU calls the bus directly)
CORE_C_SOURCES := \
src/main_gamecom.c \
src/gc_autostart.c \
src/gc_video.c \
src/core/tgc_core.c

CORE_C_INCLUDES := -Isrc -Isrc/core

GNW_CORE_SDK ?= sdk
BUILD_DIR ?= build/$(PROJECT_KIND)
OPT := -O2

CORE_C_DEFS := \
-DPROJECT_KIND_CORE=1 \
-DTGC_NO_FILEIO \
-DTGC_NO_FRAMEBUF \
-DGC_AUDIO_RING=2048 \
-DGC_SERIAL_RX_RING=64

# The emulated CPU, blitter and sound run from ITCM (gamecom.ld)
CORE_LDSCRIPT := gamecom.ld

PACKED_BIN  := $(CORE_NAME).bin
PAD_LOGO    := src/assets/pad.png
HEADER_LOGO := src/assets/header.png

include $(GNW_CORE_SDK)/Makefile

PACK_CORE := $(GNW_CORE_SDK)/tools/pack_core.py
CORE_VERSION ?= $(shell git describe --tags --dirty 2>/dev/null || echo v0.1.0)

.PHONY: pack
pack: $(TARGET_BIN) $(PAD_LOGO) $(HEADER_LOGO)
	$(V)$(ECHO) [ PACK CORE ] $(PACKED_BIN) version=$(CORE_VERSION)
	$(V)python3 $(PACK_CORE) \
		--elf $(TARGET_ELF) --bin $(TARGET_BIN) \
		--system-name "Tiger game.com" --dirname $(ROM_DIRNAME) \
		--extensions "tgc bin" \
		--core-name "game.com" \
		--version "$(CORE_VERSION)" \
		--pad-logo $(PAD_LOGO) \
		--header-logo $(HEADER_LOGO) \
		--logo-invert \
		--nm $(if $(GCC_PATH),$(GCC_PATH)/)arm-none-eabi-nm \
		--objcopy $(if $(GCC_PATH),$(GCC_PATH)/)arm-none-eabi-objcopy \
		--out $(PACKED_BIN)

all: pack

clean::
	$(V)rm -f $(PACKED_BIN)
