# AArch64 (ARMv8-A, 64-bit) architecture: toolchain and the architecture-specific parts of the
# kernel and user runtime. Included by the top-level Makefile; the machines are in
# mk/platform/aarch64-*.mk.
# Toolchain: host clang (--target=aarch64-none-elf), ld.lld, the GCC AArch64 runtime archives
# (libgcc, libgcc_eh, libsupc++) and qemu-system-aarch64; scripts/toolchain.sh installs the
# missing ones under $(TOOLS) without root.

MACHINES        := virt rpi3
DEFAULT_MACHINE := virt

TOOLS   ?= $(HOME)/mos-tools/root
TRIPLE  := aarch64-none-elf
CC      := clang --target=$(TRIPLE)
CXX     := clang++ --target=$(TRIPLE)
LD      := $(firstword $(wildcard $(TOOLS)/usr/lib/llvm-*/bin/ld.lld) $(shell command -v ld.lld) ld.lld)
AR      := $(firstword $(shell command -v llvm-ar llvm-ar-22) ar)
CC_INC  := $(shell clang -print-resource-dir)/include

KARCH_FLAGS   := -mgeneral-regs-only -mno-outline-atomics -mstrict-align
LINUX_ARCH_FLAGS := -Wno-unknown-warning-option
# generic sources this architecture cannot build (none: every driver is portable)
KERNEL_EXCLUDE := kernel/acpi/aml.cpp   # the device tree describes these machines
KERNEL_LD     := kernel/arch/aarch64/kernel.ld
KERNEL_IMG    := $(OUT)/Image
BOOT_FILES     = $(UEFI_DIR)/$(EFI_APP)

# user space
UARCH_FLAGS   := -mno-outline-atomics -ffunction-sections -fdata-sections -Wno-unknown-warning-option
NOBUILTIN     := -fno-builtin
ULD_ARCH      := --gc-sections -z norelro
# GCC's AArch64 runtime archives (Ubuntu libgcc-N-dev-arm64-cross, libstdc++-N-dev-arm64-cross)
GCC_CROSS     := $(lastword $(sort $(wildcard $(TOOLS)/usr/lib/gcc-cross/aarch64-linux-gnu/* /usr/lib/gcc-cross/aarch64-linux-gnu/*)))
LIBGCC        := $(GCC_CROSS)/libgcc.a
LIBGCC_EH     := $(GCC_CROSS)/libgcc_eh.a
LIBSUPCXX     := $(GCC_CROSS)/libsupc++.a

QEMU    ?= $(firstword $(wildcard $(TOOLS)/usr/bin/qemu-system-aarch64) $(shell command -v qemu-system-aarch64) qemu-system-aarch64)
# display modules (GTK, SDL) unpacked next to that QEMU must come from the same build
ifneq ($(wildcard $(TOOLS)/usr/lib/x86_64-linux-gnu/qemu/ui-gtk.so),)
QEMU_ENV := QEMU_MODULE_DIR=$(TOOLS)/usr/lib/x86_64-linux-gnu/qemu
endif

# built-in Raspberry Pi 3 device tree (used when the firmware passes none)
$(OUT)/rpi3.dtb: tools/mkdtb.py
	@mkdir -p $(dir $@)
	$(PY) tools/mkdtb.py rpi3 $@
$(OUT)/kernel/arch/aarch64/rpi3_dtb.S.o: kernel/arch/aarch64/rpi3_dtb.S $(OUT)/rpi3.dtb
	@mkdir -p $(dir $@)
	$(CC) -DRPI3_DTB='"$(OUT)/rpi3.dtb"' -c -o $@ $<

# the console font is generated for the UEFI loader and shared with the early console
$(OUT)/kernel/arch/aarch64/platform.o: $(UEFI_DIR)/uefi_font.h
$(OUT)/kernel/arch/aarch64/platform.o: KCXXFLAGS += -I$(UEFI_DIR)

# kernel link (rules in the Makefile): ELF for debugging, and the Linux arm64 Image format
# (header in boot.S) that UEFI, QEMU -kernel and the Pi firmware load
# KASLR: the relocations kept in kernel.elf give the table boot.S uses to move the image. Two
# links: the first, with a 4 KiB .kaslr section, measures the table (kaslr_relocs.py --size);
# the second, over it, gives the section that size, and the Image link uses the same size.
KERNEL_LD_CMD = $(LD) -nostdlib -static --emit-relocs
KERNEL_LINK_ELF = $(KERNEL_LD_CMD) -T $(KERNEL_LD) -o $@ $(KERNEL_OBJ) && \
                  $(KERNEL_LD_CMD) --defsym=__kaslr_size=$$(python3 tools/kaslr_relocs.py --size $@) -T $(KERNEL_LD) -o $@ $(KERNEL_OBJ)
KERNEL_IMG_DEPS = $(KERNEL_OBJ) $(KERNEL_LD) $(OUT)/kernel.elf tools/kaslr_relocs.py
KERNEL_LINK_IMG = $(LD) -nostdlib -static --oformat binary \
                  --defsym=__kaslr_size=$$(python3 tools/kaslr_relocs.py --size $(OUT)/kernel.elf) -T $(KERNEL_LD) -o $@ $(KERNEL_OBJ) && \
                  python3 tools/kaslr_relocs.py $(OUT)/kernel.elf $@

# ---------------------------------------------------------------- boot loader
# UEFI: BOOTAA64.EFI. clang emits COFF objects for aarch64-unknown-windows (AAPCS64, as UEFI
# uses on AArch64); lld-link links them into a PE32+ EFI application.
LLD_LINK   := $(firstword $(wildcard $(TOOLS)/usr/lib/llvm-*/bin/lld-link) $(shell command -v lld-link) lld-link)
EFI_ARCH   := aa64
EFI_APP    := BOOTAA64.EFI
EFI_CFLAGS := -target aarch64-unknown-windows -ffreestanding -fshort-wchar -mgeneral-regs-only -mstrict-align \
              -fno-stack-protector -fno-builtin -O2 -Wall -Wextra -Iinclude -Iboot/uefi

$(UEFI_DIR)/loader.obj: boot/uefi/aarch64/loader.c boot/uefi/efi.h boot/uefi/efilib.h
	@mkdir -p $(dir $@)
	clang $(EFI_CFLAGS) -c -o $@ $<

$(UEFI_DIR)/$(EFI_APP): $(UEFI_DIR)/loader.obj
	$(LLD_LINK) /subsystem:efi_application /entry:efi_main /nodefaultlib /machine:arm64 /out:$@ $<
