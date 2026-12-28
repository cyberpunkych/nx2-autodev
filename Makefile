#---------------------------------------------------------------------------------
# nx2-caps-hid-probe — kaiHEN plugin NSO (libounce + libkaihen via ounce-devkit)
#---------------------------------------------------------------------------------
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TARGET   := nx2-caps-hid-probe
BUILD    := build
PREFIX   := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-

include $(DEVKITPRO)/libounce/switch2_cpu.mk

ARCH    := $(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS  := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
           -D__SWITCH__ -D__SWITCH2__ \
           -I$(DEVKITPRO)/portlibs/switch2/include -I$(DEVKITPRO)/libounce/include -Isrc
LDFLAGS := $(ARCH) -specs=$(DEVKITPRO)/libounce/switch.specs -Wl,--gc-sections
LIBS    := -L$(DEVKITPRO)/portlibs/switch2/lib -L$(DEVKITPRO)/libounce/lib \
           -lkaihen_plugin -lounce_core

.PHONY: all dist clean

all: $(TARGET).nso

$(BUILD):
	mkdir -p $@

$(BUILD)/main.o: src/main.c src/hold_input.h src/album.h src/file_transfer.h src/direct_capture.h src/mtp_handoff.h src/third_party/poc_tipc.h src/third_party/nv12_jpeg.h | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(BUILD)/$(TARGET).elf: $(BUILD)/main.o
	$(PREFIX)gcc $(LDFLAGS) $< $(LIBS) -o $@

$(TARGET).nso: $(BUILD)/$(TARGET).elf
	$(DEVKITPRO)/tools/bin/elf2nso $< $@

dist: all
	mkdir -p dist/sdcard/kaihen/plugins/$(TARGET)
	cp -f $(TARGET).nso dist/$(TARGET).nso
	cp -f $(TARGET).nso dist/sdcard/kaihen/plugins/$(TARGET).nso
	cp -f $(TARGET).nso dist/sdcard/kaihen/plugins/$(TARGET)/$(TARGET).nso
	cp -f toolbox.json dist/sdcard/kaihen/plugins/$(TARGET)/toolbox.json
	@echo "Installed dist/$(TARGET).nso"
	@echo "SD layout 20261201.1: dist/sdcard/kaihen/plugins/$(TARGET).nso"
	@echo "SD layout current docs: dist/sdcard/kaihen/plugins/$(TARGET)/$(TARGET).nso"

clean:
	rm -rf $(BUILD) $(TARGET).nso $(TARGET).elf dist/$(TARGET).nso dist/sdcard
