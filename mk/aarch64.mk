# AArch64 build (included by the top-level Makefile). Run inside WSL:
#   make arm64            kernel Image + root file system for QEMU virt
#   make run-arm64        boot it in qemu-system-aarch64 -M virt (serial console)
#   make run-arm64-gui    the same in a window (screen, keyboard, mouse)
#   make run-rpi3         boot it in qemu-system-aarch64 -M raspi3b (SD card root)
# Toolchain: host clang (--target=aarch64-none-elf) and ld.lld; see scripts/arm64-tools.sh.

A64_OUT     := build/aarch64-$(BUILD)
A64_TOOLS   ?= $(HOME)/mos-tools/root
A64_CLANG   := clang --target=aarch64-none-elf
A64_LD      := $(firstword $(wildcard $(A64_TOOLS)/usr/lib/llvm-22/bin/ld.lld) $(shell command -v ld.lld))
A64_QEMU    := $(firstword $(wildcard $(A64_TOOLS)/usr/bin/qemu-system-aarch64) $(shell command -v qemu-system-aarch64))
# Display modules (GTK, SDL) unpacked next to that QEMU must come from the same build.
ifneq ($(wildcard $(A64_TOOLS)/usr/lib/x86_64-linux-gnu/qemu/ui-gtk.so),)
A64_QEMU    := QEMU_MODULE_DIR=$(A64_TOOLS)/usr/lib/x86_64-linux-gnu/qemu $(A64_QEMU)
endif
A64_RES_INC := $(shell clang -print-resource-dir)/include

A64_KFLAGS_COMMON := -ffreestanding -fno-stack-protector -fno-pic -fno-pie -mgeneral-regs-only \
              -mno-outline-atomics -fno-omit-frame-pointer -fno-builtin -mstrict-align \
              -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers $(OPT) \
              -Ikernel -Iinclude -Icommon -DMOS_KERNEL
A64_KCFLAGS   := -std=c11 $(A64_KFLAGS_COMMON)
A64_KCXXFLAGS := -std=c++20 $(A64_KFLAGS_COMMON) -fno-exceptions -fno-rtti -fno-threadsafe-statics \
                 -fno-use-cxa-atexit

# x86-only code: the arch directory, port-I/O and PCI drivers, the Linux driver bridge.
A64_KEXCLUDE := kernel/arch/x86_64/% kernel/drivers/usb/uhci.cpp kernel/drivers/usb/xhci.cpp \
    $(addprefix kernel/drivers/,ahci.cpp ata.cpp disk_tests.cpp e1000.cpp linux_bridge.cpp \
        linux_e1000e_tests.cpp nvme.cpp pci.cpp ps2.cpp rtc.cpp serial.cpp usb_tests.cpp)
A64_KCXX := $(filter-out $(A64_KEXCLUDE),$(shell find kernel -name '*.cpp' | sort))
A64_KASM := $(sort $(wildcard kernel/arch/aarch64/*.S))
A64_KOBJ := $(A64_KASM:%.S=$(A64_OUT)/%.S.o) $(A64_KCXX:%.cpp=$(A64_OUT)/%.o) \
            $(KCOMMON_C:common/%.c=$(A64_OUT)/kernel/common/%.o)

$(A64_OUT)/kernel/%.S.o: kernel/%.S
	@mkdir -p $(dir $@)
	$(A64_CLANG) -Ikernel -Iinclude -MD -MP -c -o $@ $<

$(A64_OUT)/kernel/common/%.o: common/%.c
	@mkdir -p $(dir $@)
	$(A64_CLANG) $(A64_KCFLAGS) -MD -MP -c -o $@ $<

$(A64_OUT)/kernel/%.o: kernel/%.cpp
	@mkdir -p $(dir $@)
	$(A64_CLANG) $(A64_KCXXFLAGS) -MD -MP -c -o $@ $<

# built-in Raspberry Pi 3 device tree
$(A64_OUT)/rpi3.dtb: tools/mkdtb.py
	@mkdir -p $(dir $@)
	$(PY) tools/mkdtb.py rpi3 $@
$(A64_OUT)/kernel/arch/aarch64/rpi3_dtb.S.o: kernel/arch/aarch64/rpi3_dtb.S $(A64_OUT)/rpi3.dtb
	@mkdir -p $(dir $@)
	$(A64_CLANG) -DRPI3_DTB='"$(A64_OUT)/rpi3.dtb"' -c -o $@ $<

# the console font is generated for the UEFI loader and shared
$(A64_OUT)/kernel/arch/aarch64/platform.o: $(UEFI_DIR)/uefi_font.h
$(A64_OUT)/kernel/arch/aarch64/platform.o: A64_KCXXFLAGS += -I$(UEFI_DIR)

A64_KLD := kernel/arch/aarch64/kernel.ld
$(A64_OUT)/kernel.elf: $(A64_KOBJ) $(A64_KLD)
	$(A64_LD) -nostdlib -static -T $(A64_KLD) -o $@ $(A64_KOBJ)

# Linux arm64 Image format (header in boot.S): what QEMU -kernel and the Pi firmware load.
$(A64_OUT)/Image: $(A64_KOBJ) $(A64_KLD)
	$(A64_LD) -nostdlib -static -T $(A64_KLD) --oformat binary -o $@ $(A64_KOBJ)

# ---------------------------------------------------------------- user space
A64_UCFLAGS := --target=aarch64-none-elf -nostdinc -isystem libc/include -isystem include -isystem libgui \
    -isystem $(A64_RES_INC) -Icommon -fno-pic -fno-pie -fno-stack-protector -fno-omit-frame-pointer \
    -mno-outline-atomics -ffunction-sections -fdata-sections -O2 -g -Wall -Wextra -Wno-unused-parameter \
    -DMOS_FORMAT_FLOAT -D__MOS__ -std=gnu11
A64_ULD := $(A64_LD) -nostdlib -static -z max-page-size=0x1000 --gc-sections -T libc/mos-aarch64.ld

A64_LIBC_OBJ := $(patsubst %.c,$(A64_OUT)/user/%.o,$(LIBC_C)) $(A64_OUT)/user/libc/crt/aarch64.S.o
A64_CRT0     := $(A64_OUT)/user/libc/crt/crt0-aarch64.S.o
A64_GUI_OBJ  := $(patsubst %.c,$(A64_OUT)/user/%.o,$(MOSGUI_SRC))

$(A64_OUT)/user/libc/%.o: libc/%.c
	@mkdir -p $(dir $@)
	$(A64_CLANG) $(A64_UCFLAGS) -fno-builtin -MD -MP -c -o $@ $<
$(A64_OUT)/user/common/%.o: common/%.c
	@mkdir -p $(dir $@)
	$(A64_CLANG) $(A64_UCFLAGS) -fno-builtin -MD -MP -c -o $@ $<
$(A64_OUT)/user/%.o: %.c
	@mkdir -p $(dir $@)
	$(A64_CLANG) $(A64_UCFLAGS) -MD -MP -c -o $@ $<
$(A64_OUT)/user/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(A64_CLANG) --target=aarch64-none-elf -MD -MP -c -o $@ $<

# $(call a64_link,out,objs)
define a64_link
	@mkdir -p $(dir $(1))
	$(A64_ULD) -o $(1) $(A64_CRT0) $(2) $(A64_LIBC_OBJ)
endef

A64_BIN_SRC  := $(USER_BIN_SRC)
A64_BINS     := $(patsubst user/bin/%.c,$(A64_OUT)/user/bin/%.elf,$(A64_BIN_SRC))
A64_GUI_BINS := $(patsubst user/gui/%.c,$(A64_OUT)/user/gui/%.elf,$(GUI_SRC))
A64_EXAMPLES := $(patsubst sdk/examples/%.c,$(A64_OUT)/user/examples/%.elf,$(wildcard sdk/examples/*.c))
A64_PROGS    := $(A64_OUT)/user/utest.elf $(A64_OUT)/user/ptest.elf $(A64_OUT)/user/gtest.elf \
                $(A64_BINS) $(A64_GUI_BINS)

$(A64_OUT)/user/bin/%.elf: $(A64_OUT)/user/user/bin/%.o $(A64_LIBC_OBJ) $(A64_CRT0)
	$(call a64_link,$@,$<)
$(A64_OUT)/user/gui/%.elf: $(A64_OUT)/user/user/gui/%.o $(A64_GUI_OBJ) $(A64_LIBC_OBJ) $(A64_CRT0)
	$(call a64_link,$@,$< $(A64_GUI_OBJ))
$(A64_OUT)/user/examples/%.elf: $(A64_OUT)/user/sdk/examples/%.o $(A64_LIBC_OBJ) $(A64_CRT0)
	@mkdir -p $(dir $@)
	$(call a64_link,$@,$<)
$(A64_OUT)/user/%test.elf: $(A64_OUT)/user/user/tests/%test.o $(A64_GUI_OBJ) $(A64_LIBC_OBJ) $(A64_CRT0)
	$(call a64_link,$@,$< $(A64_GUI_OBJ))

# Root file system, loaded by QEMU (-initrd) or the Pi firmware as a RAM disk.
A64_FS_MB := 48
$(A64_OUT)/rootfs.img: $(A64_PROGS) $(A64_EXAMPLES) $(MOSFS_TOOL) $(shell find sysroot -type f 2>/dev/null)
	$(MOSFS_TOOL) mkfs $@ $(A64_FS_MB) MOSROOT
	$(MOSFS_TOOL) import $@ sysroot /
	$(MOSFS_TOOL) mkdir $@ /bin
	for p in $(A64_PROGS) $(A64_EXAMPLES); do $(MOSFS_TOOL) put $@ $$p /bin/$$(basename $$p .elf) || exit 1; done
	for t in $(FILEUTILS); do $(MOSFS_TOOL) put $@ $(A64_OUT)/user/bin/fileutils.elf /bin/$$t || exit 1; done
	for t in $(SYSUTILS); do $(MOSFS_TOOL) put $@ $(A64_OUT)/user/bin/sysutils.elf /bin/$$t || exit 1; done
	for t in $(NETUTILS); do $(MOSFS_TOOL) put $@ $(A64_OUT)/user/bin/netutils.elf /bin/$$t || exit 1; done
	for t in $(ACCOUNTUTILS); do $(MOSFS_TOOL) put $@ $(A64_OUT)/user/bin/accounts.elf /bin/$$t || exit 1; done
	$(PY) tools/mkshadow.py $(A64_OUT)/shadow root=$(ROOT_PASSWORD) user=$(USER_PASSWORD)
	$(MOSFS_TOOL) put $@ $(A64_OUT)/shadow /etc/shadow
	$(MOSFS_TOOL) chmod $@ 0600 /etc/shadow
	$(MOSFS_TOOL) mkdir $@ /root
	$(MOSFS_TOOL) chmod $@ 0700 /root
	$(MOSFS_TOOL) mkdir $@ /home/user
	$(MOSFS_TOOL) chown $@ 1000:100 /home/user
	$(MOSFS_TOOL) chmod $@ 0750 /home/user
	$(MOSFS_TOOL) chmod $@ 1777 /tmp
	$(MOSFS_TOOL) chmod $@ 4755 /bin/su
	$(MOSFS_TOOL) chmod $@ 4755 /bin/passwd
	$(MOSFS_TOOL) check $@

.PHONY: arm64 arm64-kernel run-arm64
arm64-kernel: $(A64_OUT)/Image $(A64_OUT)/kernel.elf
arm64: arm64-kernel $(A64_OUT)/rootfs.img

# -nodefaults: QEMU's default devices are not needed (and some distro builds crash loading
# their modules). The root file system is a virtio-blk disk (changes persist in disk.img).
A64_QEMU_ARGS := -M virt -cpu cortex-a53 -smp $(SMP) -m $(MEM) -nodefaults -display none \
    -serial mon:stdio -semihosting -kernel $(A64_OUT)/Image \
    -global virtio-mmio.force-legacy=false \
    -drive file=$(A64_OUT)/disk.img,format=raw,if=none,id=d0 -device virtio-blk-device,drive=d0 \
    -netdev user,id=n0 -device virtio-net-device,netdev=n0 -device ramfb -device virtio-keyboard-device -device virtio-tablet-device
# QEMU virt disk: MBR with the MOSFS root partition (type 0x4D), found like on a PC.
$(A64_OUT)/disk.img: $(A64_OUT)/rootfs.img tools/mkdisk.py
	$(PY) tools/mkdisk.py --out $@ --part 4d:$<
run-arm64: arm64 $(A64_OUT)/disk.img
	$(A64_QEMU) $(A64_QEMU_ARGS)
# The same machine in a window (WSLg or an X/Wayland desktop): screen, keyboard and mouse.
# GTK goes through X11 (XWayland), the most dependable path under WSLg.
.PHONY: run-arm64-gui
run-arm64-gui: arm64 $(A64_OUT)/disk.img
	GDK_BACKEND=x11 $(A64_QEMU) $(filter-out none,$(A64_QEMU_ARGS:-display=)) -display gtk

# Raspberry Pi 3 on QEMU raspi3b: the SD card image needs a power-of-two size. The mini UART
# (the console the Pi's serial0 alias names) is QEMU's second serial port.
$(A64_OUT)/sd-qemu.img: $(A64_OUT)/rootfs.img tools/mkdisk.py
	$(PY) tools/mkdisk.py --out $@ --size-mb 64 --part 4d:$<
.PHONY: run-rpi3
run-rpi3: arm64 $(A64_OUT)/sd-qemu.img
	$(A64_QEMU) -M raspi3b -nodefaults -display none -kernel $(A64_OUT)/Image \
	    -serial null -serial mon:stdio -drive file=$(A64_OUT)/sd-qemu.img,if=sd,format=raw

# Raspberry Pi 3 SD card: a FAT16 boot partition with the Pi firmware and kernel8.img, then the
# MOSFS root. The firmware is not part of MOS: download bootcode.bin, start.elf and fixup.dat
# from https://github.com/raspberrypi/firmware/tree/master/boot into $(RPI_FW). No .dtb is
# needed (the kernel carries its own Pi 3 device tree), but one placed there is used.
RPI_FW ?= firmware/rpi3
RPI_FW_FILES := bootcode.bin start.elf fixup.dat
$(A64_OUT)/rpi-config.txt: mk/aarch64.mk
	@mkdir -p $(dir $@)
	printf 'arm_64bit=1\nkernel=kernel8.img\nenable_uart=1\ngpu_mem=64\ndisable_overscan=1\n' > $@
$(A64_OUT)/rpi-boot.img: $(A64_OUT)/Image $(A64_OUT)/rpi-config.txt tools/mkfat.py $(addprefix $(RPI_FW)/,$(RPI_FW_FILES))
	$(PY) tools/mkfat.py $@ 65536 2048 /KERNEL8.IMG=$(A64_OUT)/Image /CONFIG.TXT=$(A64_OUT)/rpi-config.txt \
	    $(foreach f,$(RPI_FW_FILES),/$(shell echo $(f) | tr a-z A-Z)=$(RPI_FW)/$(f))
$(addprefix $(RPI_FW)/,$(RPI_FW_FILES)):
	@echo "missing $@: download it from https://github.com/raspberrypi/firmware/tree/master/boot" >&2; exit 1
$(A64_OUT)/rpi3-sd.img: $(A64_OUT)/rpi-boot.img $(A64_OUT)/rootfs.img tools/mkdisk.py
	$(PY) tools/mkdisk.py --out $@ --size-mb 128 --part 0e:$(A64_OUT)/rpi-boot.img:65536 --part 4d:$(A64_OUT)/rootfs.img
.PHONY: rpi3-sd
rpi3-sd: $(A64_OUT)/rpi3-sd.img

-include $(shell find $(A64_OUT) -name '*.d' 2>/dev/null)
