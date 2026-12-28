# aarch64-rpi3: Raspberry Pi 3 Model B (BCM2837, Cortex-A53) and QEMU raspi3b.
# mos.img is the SD card: a FAT16 boot partition with the Pi firmware, config.txt and
# kernel8.img, then the MOSFS root. QEMU raspi3b cannot run the firmware, so it loads the
# kernel directly and uses the same card.
#
# The firmware is not part of MOS: download bootcode.bin, start.elf and fixup.dat from
# https://github.com/raspberrypi/firmware/tree/master/boot into $(RPI_FW). Without them the
# card still boots in QEMU, but not on a real Pi. No .dtb is needed (the kernel carries its
# own Pi 3 device tree), but a firmware-provided one is used.

RPI_FW       ?= firmware/rpi3
RPI_FW_FILES := $(addprefix $(RPI_FW)/,bootcode.bin start.elf fixup.dat)
RPI_FW_HAVE  := $(wildcard $(RPI_FW_FILES))
# the card: the smallest power of two (QEMU needs one), at least 128 MiB, that holds the
# 32 MiB boot partition, the root file system and swap (IMG_MB) with room to spare
RPI_SD_MB    := $(shell n=128; while [ $$n -lt $$(( $(IMG_MB) + 48 )) ]; do n=$$((n * 2)); done; echo $$n)

RPI_BOOT_FILES = /KERNEL8.IMG=$(KERNEL_IMG) /CONFIG.TXT=boot/aarch64/rpi3/config.txt \
    $(foreach f,$(RPI_FW_HAVE),/$(shell basename $(f) | tr a-z A-Z)=$(f))

# SPLASH=0: cmdline.txt asks for the kernel log instead of the splash screen
$(POUT)/boot.img: $(KERNEL_IMG) boot/aarch64/rpi3/config.txt tools/mkfat.py $(RPI_FW_HAVE) $(SPLASH_OPT)
	@mkdir -p $(dir $@)
	$(if $(filter-out $(RPI_FW_HAVE),$(RPI_FW_FILES)),@echo "warning: $(filter-out $(RPI_FW_HAVE),$(RPI_FW_FILES)) missing: the card boots in QEMU only (see mk/platform/aarch64-rpi3.mk)" >&2)
	$(if $(NOSPLASH),echo splash=0 > $(POUT)/cmdline.txt)
	$(PY) tools/mkfat.py $@ 65536 2048 $(RPI_BOOT_FILES) $(if $(NOSPLASH),/CMDLINE.TXT=$(POUT)/cmdline.txt)

# test card: the firmware passes cmdline.txt to the kernel ('test': run the self-tests)
$(POUT)/cmdline-test.txt:
	@mkdir -p $(dir $@)
	echo test > $@

$(POUT)/boot-test.img: $(KERNEL_IMG) boot/aarch64/rpi3/config.txt tools/mkfat.py $(RPI_FW_HAVE) $(POUT)/cmdline-test.txt
	$(PY) tools/mkfat.py $@ 65536 2048 $(RPI_BOOT_FILES) /CMDLINE.TXT=$(POUT)/cmdline-test.txt

# the SD card size must be a power of two for QEMU
$(IMAGE): $(POUT)/boot.img $(ROOTFS) tools/mkdisk.py
	$(PY) tools/mkdisk.py --out $@ --size-mb $(RPI_SD_MB) --part 0e:$(POUT)/boot.img:65536 --part 4d:$(ROOTFS) --part 82:swap:$(SWAP_SECTORS)

$(TEST_IMAGE): $(POUT)/boot-test.img $(ROOTFS) tools/mkdisk.py
	$(PY) tools/mkdisk.py --out $@ --size-mb $(RPI_SD_MB) --part 0e:$(POUT)/boot-test.img:65536 --part 4d:$(ROOTFS) --part 82:swap:$(SWAP_SECTORS)

# The mini UART (the console the Pi's serial0 alias names) is QEMU's second serial port.
# USB hub with keyboard and tablet on the DWC2 controller. QEMU cannot read cmdline.txt: the
# device tree it passes (-dtb, the kernel's own Pi 3 tree) carries the command line instead.
# -semihosting: poweroff ends QEMU, as on the other platforms.
QEMU_ARGS   := -M raspi3b -nodefaults -no-reboot -semihosting -kernel $(KERNEL_IMG) -dtb $(OUT)/rpi3.dtb $(if $(NOSPLASH),-append splash=0) -drive file=$(IMAGE),if=sd,format=raw \
    -device usb-hub,bus=usb-bus.0,port=1 -device usb-kbd,port=1.1 -device usb-tablet,port=1.2
QEMU_SERIAL := -serial null -serial mon:stdio
RUN_DEPS    := $(KERNEL_IMG) $(OUT)/rpi3.dtb $(IMAGE)

# QEMU passes the kernel's own device tree (with the command line)
image test-image: $(OUT)/rpi3.dtb
