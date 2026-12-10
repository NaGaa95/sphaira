# hbl32 -- the 32-bit homebrew loader in forwarders of 32-bit NROs (main +
# main.npdm). It needs devkitARM, libnx32 (the AArch32 build of libnx) and an
# elf2nso that takes ARM ELFs (README.md), which are not part of sphaira's
# devkitA64 build: sphaira embeds the prebuilt ../assets/embed/hbl32/main and
# main.npdm, and `make install` refreshes them.
#
# make LIBNX32=<libnx32 prefix>   (default: $(DEVKITPRO)/libnx32)
.SUFFIXES:
.DEFAULT_GOAL := all
ifeq ($(strip $(DEVKITPRO)),)
$(error "DEVKITPRO is not set")
endif
include $(DEVKITPRO)/devkitARM/base_rules

TARGET  := hbl32
VERSION := 0.5.0
LIBNX32 ?= $(DEVKITPRO)/libnx32
BUILD   := build
SOURCES := source
COMMON  := $(CURDIR)/common
EMBED   := $(CURDIR)/../assets/embed/hbl32

# common/: the relocator libnx32 programs need here (devkitARM's libraries are
# not PIC, so the link has text relocations): see common/crt0_reloc.c.
# TRACE=1: a step trace in sdmc:/switch/hbl32/hbl32_trace.txt (diagnostics).
ifeq ($(TRACE),1)
TRACE_FLAGS := -DHBL32_TRACE
endif

ARCH    := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mfloat-abi=softfp \
           -mfpu=neon-fp-armv8 -mtp=soft -marm -fPIE
CFLAGS  := -g -O2 -Wall -Wextra -ffunction-sections -fdata-sections $(ARCH) -D__SWITCH__ \
           -DVERSION='"$(VERSION)"' $(TRACE_FLAGS) -I$(LIBNX32)/include -I$(SOURCES) \
           -Werror=implicit-function-declaration -Werror=incompatible-pointer-types -Werror=int-conversion
ASFLAGS := -g $(ARCH)
LDFLAGS := -specs=$(COMMON)/dcr32.specs -T $(COMMON)/dcr32.ld $(ARCH) -g \
           -Wl,-Map,$(BUILD)/$(TARGET).map -Wl,--no-enum-size-warning -Wl,--wrap,exit
LIBS    := -L$(LIBNX32)/lib -lnx -lm

CFILES := $(notdir $(wildcard $(SOURCES)/*.c))
SFILES := $(notdir $(wildcard $(SOURCES)/*.s))
OFILES := $(BUILD)/crt0_reloc.o $(addprefix $(BUILD)/,$(CFILES:.c=.o) $(SFILES:.s=.o))

.PHONY: all install clean
all: $(BUILD)/exefs/main $(BUILD)/exefs/main.npdm

install: all
	@mkdir -p $(EMBED)
	@cp $(BUILD)/exefs/main $(BUILD)/exefs/main.npdm $(EMBED)/
	@echo installed ... $(EMBED)

$(BUILD) $(BUILD)/exefs:
	@mkdir -p $@

$(BUILD)/%.o: $(SOURCES)/%.c | $(BUILD)
	@echo $(notdir $<)
	@$(CC) -MMD -MP $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: $(SOURCES)/%.s | $(BUILD)
	@echo $(notdir $<)
	@$(CC) -MMD -MP $(ASFLAGS) -c $< -o $@

# Runs before its own relocations and BSS: no builtins (see crt0_reloc.c).
$(BUILD)/crt0_reloc.o: $(COMMON)/crt0_reloc.c | $(BUILD)
	@echo crt0_reloc.c
	@$(CC) -MMD -MP $(CFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns -c $< -o $@

$(BUILD)/$(TARGET).elf: $(OFILES)
	@echo linking $(notdir $@)
	@$(CC) $(LDFLAGS) $(OFILES) $(LIBS) -o $@

$(BUILD)/exefs/main: $(BUILD)/$(TARGET).elf | $(BUILD)/exefs
	@elf2nso $< $@ >/dev/null

$(BUILD)/exefs/main.npdm: $(TARGET).json | $(BUILD)/exefs
	@npdmtool $< $@ 2>&1 | grep -v "Failed to get" || true

clean:
	@rm -rf $(BUILD)

-include $(OFILES:.o=.d)
