# ET15C SD-boot image "FEL + AT32 handshake". No root, no device access; only builds files.
TC      ?= /home/d1st3f/et15c/dev/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin/arm-none-eabi-
CC       = $(TC)gcc
OBJCOPY  = $(TC)objcopy
OBJDUMP  = $(TC)objdump
PY       = python3 -I
CFLAGS   = -mcpu=arm926ej-s -marm -mfloat-abi=soft -Os -ffreestanding -fno-builtin -nostdlib \
           -fno-pic -fno-common -ffunction-sections -fdata-sections -fno-stack-protector \
           -fno-tree-loop-distribute-patterns -fno-unwind-tables -fno-asynchronous-unwind-tables \
           -Wall -Wextra -Werror -std=gnu11
LDFLAGS  = -nostdlib -nostartfiles -Wl,--gc-sections -Wl,--no-warn-rwx-segments -T src/sdboot.lds
OUT      = out
REF      = /home/d1st3f/et15c/fel-sdboot.sunxi

# name:VARIANT:REASON_POLICY:TIMING_PM
IMAGES = fel-at32:4:1:1000 fel-at32-no21:3:1:1000 fel-at32-rec:0:1:1000 \
         fel-at32-pe4:1:1:1000 fel-at32-queries:2:1:1000 \
         fel-at32-strict:4:0:1000 fel-at32-avs:4:1:147

.PHONY: all check clean test
all: $(foreach i,$(IMAGES),$(OUT)/$(word 1,$(subst :, ,$(i))).sunxi)

define IMG
$(OUT)/$(1).elf: src/start.S src/sdboot.c src/sdboot.lds
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DVARIANT=$(2) -DREASON_POLICY=$(3) -DTIMING_PM=$(4) $(LDFLAGS) src/start.S src/sdboot.c -o $$@
$(OUT)/$(1).bin: $(OUT)/$(1).elf
	$(OBJCOPY) -O binary $$< $$@
	$(OBJDUMP) -d -r $$< > $(OUT)/$(1).lst
$(OUT)/$(1).sunxi: $(OUT)/$(1).bin tools/mkegon.py
	$(PY) tools/mkegon.py $$< $$@
endef
$(foreach i,$(IMAGES),$(eval $(call IMG,$(word 1,$(subst :, ,$(i))),$(word 2,$(subst :, ,$(i))),$(word 3,$(subst :, ,$(i))),$(word 4,$(subst :, ,$(i))))))

check: all
	$(PY) tools/check_image.py --ref $(REF) $(foreach i,$(IMAGES),$(OUT)/$(word 1,$(subst :, ,$(i))).sunxi)

test: check
	/home/d1st3f/et15c/analysis/perf/venv/bin/python -I tests/emu_sdboot.py
	$(PY) tests/test_decode.py

clean:
	rm -f $(OUT)/*.elf $(OUT)/*.bin $(OUT)/*.lst $(OUT)/*.sunxi $(OUT)/SHA256SUMS
