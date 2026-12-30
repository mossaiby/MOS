# ARMv7-A (32-bit, LPAE) architecture: toolchain and the architecture-specific parts of the
# kernel and user runtime. Included by the top-level Makefile; the machines are in
# mk/platform/armv7-*.mk. The code shared with AArch64 is in kernel/arch/arm.
# Toolchain: host clang (--target=armv7a-none-eabi), ld.lld, the GCC armhf runtime archives
# (libgcc, libgcc_eh, libsupc++) and qemu-system-arm (all under $(TOOLS), see scripts/toolchain.sh).

MACHINES        := virt
DEFAULT_MACHINE := virt

TOOLS   ?= $(HOME)/mos-tools/root
TRIPLE  := armv7a-none-eabi
CC      := clang --target=$(TRIPLE) -mcpu=cortex-a15 -marm
CXX     := clang++ --target=$(TRIPLE) -mcpu=cortex-a15 -marm
LD      := $(firstword $(wildcard $(TOOLS)/usr/lib/llvm-*/bin/ld.lld) $(shell command -v ld.lld) ld.lld)
AR      := $(firstword $(shell command -v llvm-ar llvm-ar-22) ar)
CC_INC  := $(shell clang -print-resource-dir)/include

# the kernel uses no floating point; device memory must not see unaligned accesses
KARCH_FLAGS   := -mfloat-abi=soft -mfpu=none -mno-unaligned-access -Wno-format   # %lx is uint64_t (common/format.c)
LINUX_ARCH_FLAGS := -Wno-unknown-warning-option
KERNEL_EXCLUDE := kernel/acpi/aml.cpp   # the device tree describes these machines
KERNEL_LD     := kernel/arch/armv7/kernel.ld
KERNEL_IMG    := $(OUT)/zImage
BOOT_FILES     =

# user space: the hard-float procedure call standard (VFPv4 + NEON, as on the Cortex-A15 and the
# phone's Krait), int-sized enums and wchar_t like arm-linux-gnueabihf, whose GCC runtime archives
# MOS programs link with; the thread pointer is TPIDRURO
UARCH_FLAGS   := -mfloat-abi=hard -mfpu=neon-vfpv4 -mtp=cp15 -fno-short-enums \
                 -ffunction-sections -fdata-sections -Wno-unknown-warning-option
UASFLAGS      := -mfloat-abi=hard -mfpu=neon-vfpv4
NOBUILTIN     := -fno-builtin
ULD_ARCH      := --gc-sections -z norelro
# GCC's armhf runtime archives (Ubuntu libgcc-N-dev-armhf-cross, libstdc++-N-dev-armhf-cross)
GCC_CROSS     := $(lastword $(sort $(wildcard $(TOOLS)/usr/lib/gcc-cross/arm-linux-gnueabihf/* /usr/lib/gcc-cross/arm-linux-gnueabihf/*)))
LIBGCC        := $(GCC_CROSS)/libgcc.a
LIBGCC_EH     := $(GCC_CROSS)/libgcc_eh.a
LIBSUPCXX     := $(GCC_CROSS)/libsupc++.a

QEMU    ?= $(firstword $(wildcard $(TOOLS)/usr/bin/qemu-system-arm) $(shell command -v qemu-system-arm) qemu-system-arm)
ifneq ($(wildcard $(TOOLS)/usr/lib/x86_64-linux-gnu/qemu/ui-gtk.so),)
QEMU_ENV := QEMU_MODULE_DIR=$(TOOLS)/usr/lib/x86_64-linux-gnu/qemu
endif

# the console font is generated for the UEFI loaders and shared with the early console
$(OUT)/kernel/arch/arm/platform.o: $(UEFI_DIR)/uefi_font.h
$(OUT)/kernel/arch/arm/platform.o: KCXXFLAGS += -I$(UEFI_DIR)

# built-in LT29i device tree: its bootloader passes ATAGs (kernel/arch/armv7/start.cpp)
$(OUT)/lt29i.dtb: tools/mkdtb.py
	@mkdir -p $(dir $@)
	$(PY) tools/mkdtb.py lt29i $@
$(OUT)/kernel/arch/armv7/lt29i_dtb.S.o: kernel/arch/armv7/lt29i_dtb.S $(OUT)/lt29i.dtb
	@mkdir -p $(dir $@)
	$(CC) -DLT29I_DTB='"$(OUT)/lt29i.dtb"' -c -o $@ $<

# kernel link: ELF for debugging, and a flat image in the Linux zImage format (header in
# boot.S) that QEMU -kernel and Android boot images load. No KASLR on ARMv7 yet.
KERNEL_LD_CMD    = $(LD) -nostdlib -static
KERNEL_LINK_ELF  = $(KERNEL_LD_CMD) -T $(KERNEL_LD) -o $@ $(KERNEL_OBJ)
KERNEL_IMG_DEPS  = $(KERNEL_OBJ) $(KERNEL_LD) $(OUT)/kernel.elf
KERNEL_LINK_IMG  = $(LD) -nostdlib -static --oformat binary -T $(KERNEL_LD) -o $@ $(KERNEL_OBJ)

# SHORT_PT=1: boot.S picks the short-descriptor page tables, as on a CPU without LPAE (the LT29i's
# Krait), so QEMU's Cortex-A15 tests them. The last value is kept in $(OUT)/short_pt.
SHORT_PT ?= 0
$(shell mkdir -p $(OUT); [ "`cat $(OUT)/short_pt 2>/dev/null`" = "$(SHORT_PT)" ] || echo $(SHORT_PT) > $(OUT)/short_pt)
$(OUT)/kernel/arch/armv7/boot.S.o: $(OUT)/short_pt
ifeq ($(SHORT_PT),1)
$(OUT)/kernel/arch/armv7/boot.S.o: CC += -DARMV7_FORCE_SHORT_PT
endif

# LT29i first-light probe (boot/lt29i, docs/ARMV7.md stage 5): a bare program in the Sony ELF
# format for `fastboot boot`, and an Android boot image of it in case the bootloader takes only
# that. The ELF's RPM firmware segment is copied from the phone's own Kernel partition
# (LT29I_KERNEL, read with adb; it is Qualcomm's and stays out of the repository).
LT29I_KERNEL ?= build/lt29i/kernel-partition.elf
LT29I_CFLAGS := -march=armv7-a -mfloat-abi=soft -mfpu=none -mno-unaligned-access -ffreestanding \
                -fno-builtin -nostdlib -O2 -Wall -I$(UEFI_DIR)
.PHONY: lt29i-probe
lt29i-probe: $(OUT)/lt29i/probe.elf $(OUT)/lt29i/probe-boot.img
$(OUT)/lt29i/probe.bin: boot/lt29i/start.S boot/lt29i/probe.c boot/lt29i/probe.ld $(UEFI_DIR)/uefi_font.h
	@mkdir -p $(@D)
	clang --target=$(TRIPLE) -marm $(LT29I_CFLAGS) -c -o $(@D)/start.o boot/lt29i/start.S
	clang --target=$(TRIPLE) -marm $(LT29I_CFLAGS) -c -o $(@D)/probe.o boot/lt29i/probe.c
	$(LD) -nostdlib -static -T boot/lt29i/probe.ld -o $(@D)/probe.out $(@D)/start.o $(@D)/probe.o
	$(LD) -nostdlib -static --oformat binary -T boot/lt29i/probe.ld -o $@ $(@D)/start.o $(@D)/probe.o
$(OUT)/lt29i/probe.elf: $(OUT)/lt29i/probe.bin tools/mksonyelf.py
	@test -f $(LT29I_KERNEL) || { echo "$(LT29I_KERNEL) missing: copy the phone's Kernel partition (docs/ARMV7.md)"; exit 1; }
	$(PY) tools/mksonyelf.py -o $@ --kernel $< --rpm-from $(LT29I_KERNEL) --cmdline "mos-probe"
$(OUT)/lt29i/probe-boot.img: $(OUT)/lt29i/probe.bin tools/mksonyelf.py
	$(PY) tools/mksonyelf.py -o $@ --format android --kernel $< --cmdline "mos-probe"

# MOS on the LT29i: an Android boot image of the kernel for `fastboot boot` (it runs from RAM and
# writes nothing to the phone; kernel/arch/armv7/lt29i.cpp). LT29I_CMDLINE=test runs the kernel
# tests instead; LT29I_CMDLINE=install-sd copies the root file system to the microSD card
# (erasing it) and runs from it.
LT29I_CMDLINE ?= mos
# LT29I_ROOT=1 (the default) packs the root file system in as the RAM disk: MOS mounts it as /
# (changes are lost at restart) and starts /bin/init; LT29I_ROOT=0 boots the kernel alone.
LT29I_ROOT ?= 1
.PHONY: lt29i $(OUT)/lt29i/mos-boot.img   # always remade: the command line may change
lt29i: $(OUT)/lt29i/mos-boot.img
$(OUT)/lt29i/mos-boot.img: $(KERNEL_IMG) tools/mksonyelf.py $(if $(filter 1,$(LT29I_ROOT)),$(OUT)/rootfs.img)
	@mkdir -p $(@D)
	$(PY) tools/mksonyelf.py -o $@ --format android --kernel $(KERNEL_IMG) --cmdline "$(LT29I_CMDLINE)" \
	    $(if $(filter 1,$(LT29I_ROOT)),--ramdisk $(ROOTFS))
