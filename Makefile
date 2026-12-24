# MOS top-level build. Run inside WSL:  make            (debug build, build/mos.img)
#                                         make run        (boot in QEMU with GUI window)
#                                         make test       (automated QEMU + host tests)
#                                         make BUILD=release

BUILD    ?= debug
VBE      ?= 1024x768
SMP      ?= 4
MEM      ?= 512M
IMG_MB   ?= 64

OUT      := build/$(BUILD)
CC       := gcc
CXX      := g++
LD       := ld
NASM     := nasm
OBJCOPY  := objcopy
PY       := python3

ifeq ($(BUILD),release)
  OPT := -O2 -DNDEBUG
else
  OPT := -O1 -g -DMOS_DEBUG
endif

KFLAGS_COMMON := -ffreestanding -fno-stack-protector -fno-pic -fno-pie -mno-red-zone \
                 -mcmodel=kernel -mgeneral-regs-only -fno-omit-frame-pointer \
                 -fno-builtin -fno-tree-loop-distribute-patterns \
                 -Wall -Wextra -Wno-unused-parameter $(OPT) \
                 -Ikernel -Iinclude -Icommon -DMOS_KERNEL
KCFLAGS   := -std=c11 $(KFLAGS_COMMON)
KCXXFLAGS := -std=c++20 $(KFLAGS_COMMON) -fno-exceptions -fno-rtti -fno-threadsafe-statics \
             -fno-use-cxa-atexit -Wno-missing-field-initializers

GCC_INC    := $(shell $(CC) -print-file-name=include)
LIBGCC     := $(shell $(CC) -print-libgcc-file-name)

KERNEL_CXX := $(shell find kernel -name '*.cpp' -not -path 'kernel/arch/aarch64/*' | sort)
KERNEL_ASM := $(shell find kernel -name '*.asm' | sort)
COMMON_C   := common/format.c common/string.c
FSX_C      := common/fsx.c common/fsx_fat.c common/fsx_ext.c common/fsx_ntfs.c
KCOMMON_C  := $(COMMON_C) common/mosfs_core.c $(FSX_C)
# Linux-derived drivers (GPL-2.0, see docs/DRIVERS.md): C sources under kernel/drivers/linux,
# built against the MOS compatibility layer (linuxcompat.h, force-included).
LINUX_C    := $(shell find kernel/drivers/linux -name '*.c' | sort)
LINUX_CFLAGS := -std=gnu11 $(KFLAGS_COMMON) -fno-strict-aliasing -Wno-sign-compare -Wno-unused-function \
             -Wno-implicit-fallthrough -Wno-missing-field-initializers -Wno-unused-but-set-variable \
             -Ikernel/drivers/linux/include -Ikernel/drivers/linux/e1000e/upstream -include linuxcompat.h
KERNEL_OBJ := $(KERNEL_ASM:%.asm=$(OUT)/%.asm.o) $(KERNEL_CXX:%.cpp=$(OUT)/%.o) \
              $(KCOMMON_C:common/%.c=$(OUT)/kernel/common/%.o) $(LINUX_C:%.c=$(OUT)/%.o)

.PHONY: all kernel boot image run run-virtio run-ahci run-uefi run-headless test clean debug libc sdk fsx-test
.SECONDARY:

all: image

# ---------------------------------------------------------------- user space (SDK)
UCFLAGS_COMMON := -nostdinc -isystem libc/include -isystem include -isystem libgui -isystem $(GCC_INC) -Icommon                   -fno-pic -fno-pie -fno-stack-protector -fno-omit-frame-pointer -O2 -g                   -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Wno-stringop-truncation -DMOS_FORMAT_FLOAT -D__MOS__
UCFLAGS   := -std=gnu11 $(UCFLAGS_COMMON)
ULDFLAGS  := -nostdlib -static -z max-page-size=0x1000 -T libc/mos.ld

LIBC_C   := $(wildcard libc/src/*.c) $(COMMON_C)
LIBC_ASM := libc/crt/setjmp.asm
LIBC_OBJ := $(patsubst %.c,$(OUT)/user/%.o,$(LIBC_C)) $(LIBC_ASM:%.asm=$(OUT)/user/%.asm.o)
LIBC_A   := $(OUT)/sdk/lib/libc.a
CRT0     := $(OUT)/sdk/lib/crt0.o

$(OUT)/user/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -MD -MP -c -o $@ $<

# libc itself must not let the compiler rewrite its own functions into calls to themselves
$(OUT)/user/libc/%.o: libc/%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns -MD -MP -c -o $@ $<

$(OUT)/user/common/%.o: common/%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns -MD -MP -c -o $@ $<

$(OUT)/user/%.asm.o: %.asm
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 -o $@ $<

$(LIBC_A): $(LIBC_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	ar rcs $@ $^

$(CRT0): libc/crt/crt0.asm
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 -o $@ $<

libc: $(LIBC_A) $(CRT0)

# link a C program: $(call link_user,out,objs)
define link_user
	$(LD) $(ULDFLAGS) -o $(1) $(CRT0) $(2) $(LIBC_A) $(LIBGCC)
endef

# ---- C++: own headers (libcpp/include) + MOS libc++ runtime + GCC libsupc++/libgcc_eh (EH, RTTI)
LIBSUPCXX  := $(shell $(CC) -print-file-name=libsupc++.a)
LIBGCC_EH  := $(shell $(CC) -print-file-name=libgcc_eh.a)
UCXXFLAGS  := -std=c++20 -nostdinc++ -isystem libcpp/include $(UCFLAGS_COMMON) -fno-threadsafe-statics
LIBCPP_SRC := $(wildcard libcpp/src/*.cpp)
LIBCPP_OBJ := $(patsubst %.cpp,$(OUT)/user/%.o,$(LIBCPP_SRC))
LIBCPP_A   := $(OUT)/sdk/lib/libc++.a

$(OUT)/user/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(UCXXFLAGS) -MD -MP -c -o $@ $<

$(LIBCPP_A): $(LIBCPP_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	ar rcs $@ $^

define link_user_cxx
	$(LD) $(ULDFLAGS) --eh-frame-hdr -o $(1) $(CRT0) $(2) --start-group $(LIBCPP_A) $(LIBSUPCXX) $(LIBC_A) \
	    $(LIBGCC_EH) $(LIBGCC) --end-group
endef

$(OUT)/user/cxxtest.elf: $(OUT)/user/user/tests/cxxtest.o $(LIBCPP_A) $(LIBC_A) $(CRT0)
	$(call link_user_cxx,$@,$<)

$(OUT)/user/utest.elf: $(OUT)/user/user/tests/utest.o $(LIBC_A) $(CRT0)
	$(call link_user,$@,$<)

$(OUT)/user/ptest.elf: $(OUT)/user/user/tests/ptest.o $(LIBC_A) $(CRT0)
	$(call link_user,$@,$<)

# ---------------------------------------------------------------- host tools and host unit tests
HOSTCC     := gcc
HOSTCFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -DMOS_HOST_TEST -DMOS_FORMAT_FLOAT \
              -Icommon -Iinclude
HOST_COMMON := common/mosfs_core.c common/format.c

$(OUT)/host/mosfs: tools/mosfs/mosfs.c $(HOST_COMMON) common/mosfs_core.h include/mos/mosfs.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/mosfs/mosfs.c $(HOST_COMMON)

$(OUT)/host/fsxtool: tools/fsx/fsxtool.c $(FSX_C) common/fsx.h common/mos_common.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/fsx/fsxtool.c $(FSX_C)

fsx-test: $(OUT)/host/fsxtool
	bash tests/fsx_test.sh $(OUT)/host/fsxtool all

$(OUT)/image-test: tests/image_test.c libgui/image.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tests/image_test.c libgui/image.c -lm

$(OUT)/host-tests: tests/host/host_tests.c $(HOST_COMMON) common/mosfs_core.h include/mos/mosfs.h libgui/ttf.c libc/src/crypt.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -Ilibgui -o $@ tests/host/host_tests.c $(HOST_COMMON) libgui/ttf.c libc/src/crypt.c -lm

# ---------------------------------------------------------------- kernel
$(OUT)/kernel/arch/x86_64/ap_trampoline.bin: kernel/arch/x86_64/ap_trampoline.s16
	@mkdir -p $(dir $@)
	$(NASM) -f bin -o $@ $<

$(OUT)/kernel/arch/x86_64/ap_blob.asm.o: kernel/arch/x86_64/ap_blob.asm $(OUT)/kernel/arch/x86_64/ap_trampoline.bin
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 -DAP_TRAMPOLINE_BIN='"$(OUT)/kernel/arch/x86_64/ap_trampoline.bin"' -o $@ $<

$(OUT)/boot/%.bin: boot/%.asm
	@mkdir -p $(dir $@)
	$(NASM) -f bin -o $@ $<

$(OUT)/%.asm.o: %.asm
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 -g -o $@ $<

$(OUT)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KCXXFLAGS) -MMD -MP -c -o $@ $<

$(OUT)/kernel/drivers/linux/%.o: kernel/drivers/linux/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LINUX_CFLAGS) -MMD -MP -c -o $@ $<

$(OUT)/kernel/common/%.o: common/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -MMD -MP -c -o $@ $<

$(OUT)/kernel.elf: $(KERNEL_OBJ) kernel/kernel.ld
	$(LD) -nostdlib -z max-page-size=0x1000 -T kernel/kernel.ld -o $@ $(KERNEL_OBJ)

$(OUT)/kernel.bin: $(OUT)/kernel.elf
	$(OBJCOPY) -O binary $< $@

kernel: $(OUT)/kernel.bin
boot: $(OUT)/boot/stage1.bin $(OUT)/boot/stage2.bin


# ---------------------------------------------------------------- SDK (sdk/bin wrappers use these)
MOSGUI_SRC := $(wildcard libgui/*.c)
MOSGUI_OBJ := $(patsubst %.c,$(OUT)/user/%.o,$(MOSGUI_SRC))
MOSGUI_A   := $(OUT)/sdk/lib/libmosgui.a

$(MOSGUI_A): $(MOSGUI_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	ar rcs $@ $^

# Defined before its first use: make expands prerequisite lists as it reads each rule.
MOSFS_TOOL := $(OUT)/host/mosfs
SDK_STAMP := sdk/lib/.stamp
$(SDK_STAMP): $(LIBC_A) $(CRT0) $(LIBCPP_A) $(MOSGUI_A) libc/mos.ld $(MOSFS_TOOL) \
              $(shell find libc/include libcpp/include include/mos libgui/mos -type f)
	mkdir -p sdk/lib sdk/include/c++ sdk/include/mos
	cp -r libc/include/. sdk/include/
	cp include/mos/*.h sdk/include/mos/
	cp libgui/mos/*.h sdk/include/mos/
	cp -r libcpp/include/. sdk/include/c++/
	cp $(LIBC_A) $(CRT0) $(LIBCPP_A) $(MOSGUI_A) libc/mos.ld sdk/lib/
	cp $(MOSFS_TOOL) sdk/bin/mosfs
	chmod +x sdk/bin/moscc sdk/bin/mosc++ sdk/bin/mosinstall
	touch $@

sdk: $(SDK_STAMP)

EXAMPLE_SRC  := $(wildcard sdk/examples/*.c sdk/examples/*.cpp)
EXAMPLE_PROGS := $(patsubst %.cpp,%.mos,$(patsubst %.c,%.mos,$(EXAMPLE_SRC)))
EXAMPLES_STAMP := $(OUT)/examples.stamp
$(EXAMPLES_STAMP): $(SDK_STAMP) $(EXAMPLE_SRC)
	$(MAKE) -C sdk/examples
	touch $@

# ---------------------------------------------------------------- root file system
# Directory tree sysroot/ plus every program in USER_PROGS (installed as /bin/<name>).
# Programs: user/bin/NAME.c -> /bin/NAME. Multi-call binaries are installed under several names.
USER_BIN_SRC := $(wildcard user/bin/*.c)
USER_BINS    := $(patsubst user/bin/%.c,$(OUT)/user/bin/%.elf,$(USER_BIN_SRC))
FILEUTILS    := cat cp mv rm mkdir rmdir touch echo wc head grep hexdump sleep cmp chmod chown
SYSUTILS     := ps kill free meminfo cpuinfo uname poweroff reboot env dmesg
NETUTILS     := ifconfig ping ping6 nslookup nc udpsend
ACCOUNTUTILS := login su passwd id whoami
# Default passwords of the built-in accounts (change them in MOS with passwd).
ROOT_PASSWORD ?= root
USER_PASSWORD ?= user
GUI_SRC      := $(wildcard user/gui/*.c)
GUI_BINS     := $(patsubst user/gui/%.c,$(OUT)/user/gui/%.elf,$(GUI_SRC))
USER_PROGS   := $(OUT)/user/utest.elf $(OUT)/user/ptest.elf $(OUT)/user/cxxtest.elf $(OUT)/user/gtest.elf $(USER_BINS) $(GUI_BINS)
FS_MB      := $(shell echo $$(( $(IMG_MB) - 8 )))

$(OUT)/user/bin/%.elf: $(OUT)/user/user/bin/%.o $(LIBC_A) $(CRT0)
	@mkdir -p $(dir $@)
	$(call link_user,$@,$<)

$(OUT)/user/gui/%.elf: $(OUT)/user/user/gui/%.o $(MOSGUI_A) $(LIBC_A) $(CRT0)
	@mkdir -p $(dir $@)
	$(call link_user,$@,$< $(MOSGUI_A))

$(OUT)/user/gtest.elf: $(OUT)/user/user/tests/gtest.o $(MOSGUI_A) $(LIBC_A) $(CRT0)
	$(call link_user,$@,$< $(MOSGUI_A))

# Every program lands in /bin: names must be unique (an SDK example once replaced /bin/files).
BIN_NAMES    := $(notdir $(basename $(USER_PROGS))) $(FILEUTILS) $(SYSUTILS) $(NETUTILS) $(ACCOUNTUTILS)
BIN_CLASH    := $(filter $(BIN_NAMES),$(notdir $(basename $(EXAMPLE_PROGS))))
$(if $(BIN_CLASH),$(error SDK examples clash with system programs in /bin: $(BIN_CLASH)))

$(OUT)/rootfs.img: $(USER_PROGS) $(EXAMPLES_STAMP) $(MOSFS_TOOL) $(shell find sysroot -type f 2>/dev/null)
	$(MOSFS_TOOL) mkfs $@ $(FS_MB) MOSROOT
	$(MOSFS_TOOL) import $@ sysroot /
	$(MOSFS_TOOL) mkdir $@ /bin
	for p in $(USER_PROGS); do $(MOSFS_TOOL) put $@ $$p /bin/$$(basename $$p .elf) || exit 1; done
	for t in $(FILEUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/fileutils.elf /bin/$$t || exit 1; done
	for t in $(SYSUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/sysutils.elf /bin/$$t || exit 1; done
	for t in $(NETUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/netutils.elf /bin/$$t || exit 1; done
	for p in $(EXAMPLE_PROGS); do $(MOSFS_TOOL) put $@ $$p /bin/$$(basename $$p .mos) || exit 1; done
	for t in $(ACCOUNTUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/accounts.elf /bin/$$t || exit 1; done
	# accounts, home directories and permissions
	$(PY) tools/mkshadow.py $(OUT)/shadow root=$(ROOT_PASSWORD) user=$(USER_PASSWORD)
	$(MOSFS_TOOL) put $@ $(OUT)/shadow /etc/shadow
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

# ---------------------------------------------------------------- UEFI loader and EFI system partition
# BOOTX64.EFI: clang emits COFF objects for the Microsoft x64 ABI that UEFI uses; GNU ld links
# them into a PE32+ EFI application (subsystem 10).
CLANG      := clang
EFI_CFLAGS := -target x86_64-unknown-windows -ffreestanding -fshort-wchar -mno-red-zone -mno-stack-arg-probe \
              -fno-stack-protector -fno-builtin -O2 -Wall -Wextra -Iinclude -I$(OUT)/boot/uefi
UEFI_DIR   := $(OUT)/boot/uefi

$(UEFI_DIR)/handoff.bin: boot/uefi/handoff.asm
	@mkdir -p $(dir $@)
	$(NASM) -f bin -o $@ $<

$(UEFI_DIR)/uefi_handoff.h: $(UEFI_DIR)/handoff.bin tools/bin2c.py
	$(PY) tools/bin2c.py mos_handoff $< $@

$(OUT)/host/mkfont: tools/mkfont.c libgui/ttf.c libgui/mos/mosgui.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -Ilibgui -o $@ tools/mkfont.c libgui/ttf.c -lm

$(UEFI_DIR)/font8x16.bin: $(OUT)/host/mkfont sysroot/usr/share/fonts/DejaVuSansMono.ttf
	@mkdir -p $(dir $@)
	$(OUT)/host/mkfont sysroot/usr/share/fonts/DejaVuSansMono.ttf $@

$(UEFI_DIR)/uefi_font.h: $(UEFI_DIR)/font8x16.bin tools/bin2c.py
	$(PY) tools/bin2c.py mos_font8x16 $< $@

$(UEFI_DIR)/loader.obj: boot/uefi/loader.c boot/uefi/efi.h include/mos/bootinfo.h $(UEFI_DIR)/uefi_handoff.h $(UEFI_DIR)/uefi_font.h
	$(CLANG) $(EFI_CFLAGS) -c -o $@ $<

$(UEFI_DIR)/BOOTX64.EFI: $(UEFI_DIR)/loader.obj
	$(LD) -m i386pep --subsystem 10 -e efi_main --image-base 0x10000000 -nostdlib -o $@ $<

# BOOT.CFG: flags=1 runs the kernel self-tests (like mkimage --flags 1 for BIOS); video=native keeps
# the firmware's mode (the panel resolution on real machines); ramdisk=1 makes the loader copy the
# MOSFS partition into memory for machines whose boot disk MOS cannot drive (e.g. NVMe).
$(OUT)/esp.img: $(UEFI_DIR)/BOOTX64.EFI $(OUT)/kernel.bin tools/mkfat.py
	printf 'flags=0\nvideo=native\nramdisk=1\n' > $(UEFI_DIR)/boot.cfg
	$(PY) tools/mkfat.py $@ 14336 2048 /EFI/BOOT/BOOTX64.EFI=$< /MOS/KERNEL.BIN=$(OUT)/kernel.bin /EFI/MOS/BOOT.CFG=$(UEFI_DIR)/boot.cfg

$(OUT)/esp-test.img: $(UEFI_DIR)/BOOTX64.EFI $(OUT)/kernel.bin tools/mkfat.py
	printf 'flags=1\nvideo=1024x768\nramdisk=1\n' > $(UEFI_DIR)/boot-test.cfg
	$(PY) tools/mkfat.py $@ 14336 2048 /EFI/BOOT/BOOTX64.EFI=$< /MOS/KERNEL.BIN=$(OUT)/kernel.bin /EFI/MOS/BOOT.CFG=$(UEFI_DIR)/boot-test.cfg

IMAGE_DEPS := $(OUT)/boot/stage1.bin $(OUT)/boot/stage2.bin $(OUT)/kernel.bin tools/mkimage.py $(OUT)/rootfs.img
MKIMAGE    = $(PY) tools/mkimage.py --stage1 $(OUT)/boot/stage1.bin --stage2 $(OUT)/boot/stage2.bin \
             --kernel $(OUT)/kernel.bin --vbe $(VBE) --size-mb $(IMG_MB) --mosfs $(OUT)/rootfs.img

# Both images boot with a BIOS and with UEFI (ESP on LBA 2048..16383).
$(OUT)/mos.img: $(IMAGE_DEPS) $(OUT)/esp.img
	$(MKIMAGE) --esp $(OUT)/esp.img --out $@

# Test image: same binaries and root fs, flag bit 0 set (kernel runs self-tests and exits QEMU).
$(OUT)/mos-test.img: $(IMAGE_DEPS) $(OUT)/esp-test.img
	$(MKIMAGE) --flags 1 --esp $(OUT)/esp-test.img --out $@

image: $(OUT)/mos.img

QEMU_BASE := qemu-system-x86_64 -machine pc -cpu qemu64,+apic,+smep,+smap,+rdrand -smp $(SMP) -m $(MEM) \
             -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot \
             -netdev user,id=n0,hostfwd=tcp::5555-:7 -device e1000,netdev=n0 \
             -device qemu-xhci,id=xhci -device usb-hub,bus=xhci.0,port=1 -device usb-kbd,bus=xhci.0,port=1.1              -device usb-tablet,bus=xhci.0,port=2

run: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio

# VirtIO disk and NIC (the virtio NIC becomes eth1 next to the e1000 eth0)
run-virtio: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=virtio -netdev user,id=n1 -device virtio-net-pci,netdev=n1 -serial stdio

# UEFI firmware (OVMF) instead of the BIOS: the image's ESP holds BOOTX64.EFI
OVMF_CODE ?= /usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS ?= /usr/share/OVMF/OVMF_VARS_4M.fd
run-uefi: $(OUT)/mos.img
	cp $(OVMF_VARS) $(OUT)/ovmf-vars.fd
	$(QEMU_BASE) -drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) -drive if=pflash,format=raw,file=$(OUT)/ovmf-vars.fd 	    -drive file=$<,format=raw,if=ide -serial stdio

# SATA disk on an AHCI controller
run-ahci: $(OUT)/mos.img
	$(QEMU_BASE) -device ahci,id=ahci -drive id=d0,file=$<,if=none,format=raw -device ide-hd,drive=d0,bus=ahci.0 -serial stdio

run-headless: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio -display none

debug: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio -s -S

test: $(OUT)/mos-test.img $(OUT)/mos.img
	$(PY) tests/run_tests.py --build $(OUT)

clean:
	rm -rf build

-include $(shell find $(OUT) -name '*.d' 2>/dev/null)

include mk/aarch64.mk
