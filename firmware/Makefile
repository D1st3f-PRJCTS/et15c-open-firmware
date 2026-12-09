# Build Stage A (FEL SRAM DRAM/clock init) and m2 (DRAM thermal firmware) for Tooltop ET15C (F1C100s).
TC      ?= /home/d1st3f/et15c/dev/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin/arm-none-eabi-
CC       = $(TC)gcc
OBJCOPY  = $(TC)objcopy
OBJDUMP  = $(TC)objdump

CFLAGS_COMMON = -mcpu=arm926ej-s -marm -mfloat-abi=soft -ffreestanding -fno-builtin \
                -nostdlib -fno-pic -fno-common -ffunction-sections -fdata-sections \
                -Wall -Wextra -Werror -Wno-unused-parameter -std=gnu11
LDFLAGS_COMMON = -nostdlib -Wl,--gc-sections -Wl,--no-warn-rwx-segments

OUT = out

FW_SRCS = src/clk.c src/gpio.c src/timer.c src/wdt.c src/irq.c \
          src/uart.c src/at32.c src/twi.c src/dma.c src/spi1.c \
          src/defe.c src/sensor.c src/lcd.c src/font.c src/fb.c \
          src/mmu.c src/fault.c src/main.c

FW_SRCS_M3 = src/clk.c src/gpio.c src/timer.c src/wdt.c src/irq.c src/uart.c src/at32.c src/dma.c src/spi1.c \
             src/defe.c src/lcd.c src/font.c src/fb.c src/mmu.c src/i2cbb.c src/cam.c src/ui.c src/strings.c src/gfx.c src/msc.c src/musb.c src/snd.c src/palette_lut.c src/font_data.c src/ui_scr.c \
             src/settings.c src/jpeg.c src/rjpg.c src/mjpeg.c src/rec.c src/mjdec.c src/vplay.c src/fault.c src/store.c src/sd.c src/diskio_sd.c src/app.c src/libc.c \
             third_party/fatfs/ff.c third_party/fatfs/ffunicode.c

DBG_SRCS = dbg/start.S dbg/dbg_main.c dbg/dbg_at32.c dbg/dbg_pins.c dbg/dbg_i2c.c dbg/dbg_unplug.c dbg/dbg_spi.c

.PHONY: all stage_a m2 m3 dbg sdw spl app loader clean

all: stage_a m2 m3 dbg sdw spl app loader

stage_a: $(OUT)/dram_init.bin

$(OUT)/dram_init.elf: stage_a/start.S stage_a/dram_init.c stage_a/stage_a.lds
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) -Os $(LDFLAGS_COMMON) -T stage_a/stage_a.lds \
		stage_a/start.S stage_a/dram_init.c -lgcc -o $@

$(OUT)/dram_init.bin: $(OUT)/dram_init.elf
	$(OBJCOPY) -O binary $< $@
	$(OBJDUMP) -d $< > $(OUT)/dram_init.lst
	@ls -l $@

m2: $(OUT)/m2.bin

$(OUT)/m2.elf: src/start.S $(FW_SRCS) src/*.h src/m1.lds
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) -O2 $(LDFLAGS_COMMON) -DENABLE_UART1_CONSOLE -T src/m1.lds \
		src/start.S $(FW_SRCS) -lgcc -o $@

$(OUT)/m2.bin: $(OUT)/m2.elf
	$(OBJCOPY) -O binary $< $@
	$(OBJDUMP) -d $< > $(OUT)/m2.lst
	@ls -l $@

m3: $(OUT)/m3.bin

$(OUT)/m3.elf: src/start.S $(FW_SRCS_M3) src/*.h src/m1.lds
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) -O2 $(LDFLAGS_COMMON) -DENABLE_UART1_CONSOLE -DM3 -Ithird_party/fatfs -Isrc -T src/m1.lds \
		src/start.S $(FW_SRCS_M3) -lgcc -o $@

$(OUT)/m3.bin: $(OUT)/m3.elf
	$(OBJCOPY) -O binary $< $@
	$(OBJDUMP) -d $< > $(OUT)/m3.lst
	@ls -l $@

# FEL SD writer (DRAM 0x80100000, returns to FEL; see sdw/sdw.c)
sdw: $(OUT)/sdw.bin

$(OUT)/sdw.elf: sdw/start.S sdw/sdw.c sdw/sdw.h sdw/sdw.lds
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) -Os $(LDFLAGS_COMMON) -T sdw/sdw.lds sdw/start.S sdw/sdw.c -lgcc -o $@

$(OUT)/sdw.bin: $(OUT)/sdw.elf
	$(OBJCOPY) -O binary $< $@
	$(OBJDUMP) -d $< > $(OUT)/sdw.lst
	@ls -l $@

# SD-card SPL (eGON.BT0 at byte 8192 of the card): clocks + DRAM + AT32 handshake + app loader
spl: $(OUT)/spl.sunxi

SPL_CFLAGS = -mcpu=arm926ej-s -marm -mfloat-abi=soft -Os -ffreestanding -fno-builtin -nostdlib -fno-pic \
             -fno-common -ffunction-sections -fdata-sections -fno-stack-protector \
             -fno-tree-loop-distribute-patterns -fno-unwind-tables -fno-asynchronous-unwind-tables \
             -Wall -Wextra -Werror -Wno-unused-parameter -std=gnu11

$(OUT)/spl.elf: spl/start.S spl/spl.c spl/spl.lds stage_a/dram_init.c
	@mkdir -p $(OUT)
	$(CC) $(SPL_CFLAGS) -nostartfiles -Wl,--gc-sections -Wl,--no-warn-rwx-segments -T spl/spl.lds \
		spl/start.S spl/spl.c -lgcc -o $@

$(OUT)/spl.bin: $(OUT)/spl.elf
	$(OBJCOPY) -O binary $< $@
	$(OBJDUMP) -d $< > $(OUT)/spl.lst

$(OUT)/spl.sunxi: $(OUT)/spl.bin spl/mkspl.py
	python3 -I spl/mkspl.py $< $@

# application image for the SPL: header (LBA 64) + m3.bin payload (LBA 65..); m3 detects the SPL hand-over
# at run time (results block in SRAM) and otherwise does its own AT32 handshake, so one binary serves both.
app: $(OUT)/m3.app

$(OUT)/m3.app: $(OUT)/m3.bin spl/mkapp.py
	python3 -I spl/mkapp.py $< $@

# permanent loader (raw area LBA 64 of the user image): mounts the FAT partition, loads 0:/ET15C/OS.BIN, falls back to the raw OS copy at LBA 256
loader: $(OUT)/loader.app

$(OUT)/loader.elf: loader/start.S loader/loader.c loader/diskio.c loader/loader.lds src/sd.c src/timer.c src/libc.c third_party/fatfs/ff.c src/*.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) -Os -DET15C_LOADER $(LDFLAGS_COMMON) -Ithird_party/fatfs -Isrc -T loader/loader.lds \
		loader/start.S loader/loader.c loader/diskio.c src/sd.c src/timer.c src/libc.c third_party/fatfs/ff.c -lgcc -o $@

$(OUT)/loader.bin: $(OUT)/loader.elf
	$(OBJCOPY) -O binary $< $@
	$(OBJDUMP) -d $< > $(OUT)/loader.lst
	@ls -l $@

$(OUT)/loader.app: $(OUT)/loader.bin spl/mkapp.py
	python3 -I spl/mkapp.py $< $@ --load 0x80010000

DBG_LCD_SRCS = dbg/start_lcd.S dbg/dbg_lcd.c dbg/dbg_main.c dbg/dbg_at32.c dbg/dbg_pins.c \
               dbg/dbg_i2c.c dbg/dbg_unplug.c dbg/dbg_spi.c src/lcd.c src/fb.c src/font.c src/gpio.c src/clk.c

# FEL-resident debug monitor (DRAM 0x80100000, returns to FEL; see dbg/README.md)
# + its standalone LCD variant (DRAM 0x80600000, does not return; USB-unplug experiment)
dbg: $(OUT)/dbg.bin $(OUT)/dbg_lcd.bin

$(OUT)/dbg.elf: $(DBG_SRCS) dbg/dbg.h dbg/mon.h dbg/dbg.lds
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) -Os $(LDFLAGS_COMMON) -T dbg/dbg.lds $(DBG_SRCS) -lgcc -o $@

$(OUT)/dbg.bin: $(OUT)/dbg.elf
	$(OBJCOPY) -O binary $< $@
	$(OBJDUMP) -d $< > $(OUT)/dbg.lst
	@ls -l $@

$(OUT)/dbg_lcd.elf: $(DBG_LCD_SRCS) dbg/dbg.h dbg/mon.h dbg/dbg_lcd.lds src/*.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) -Os -DDBG_LCD_BUILD $(LDFLAGS_COMMON) -T dbg/dbg_lcd.lds \
		$(DBG_LCD_SRCS) -lgcc -o $@

$(OUT)/dbg_lcd.bin: $(OUT)/dbg_lcd.elf
	$(OBJCOPY) -O binary $< $@
	$(OBJDUMP) -d $< > $(OUT)/dbg_lcd.lst
	@ls -l $@

clean:
	rm -f $(OUT)/*.elf $(OUT)/*.bin $(OUT)/*.lst $(OUT)/*.png
