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

# kernel link: ELF for debugging, and a flat image in the Linux zImage format (header in
# boot.S) that QEMU -kernel and Android boot images load. No KASLR on ARMv7 yet.
KERNEL_LD_CMD    = $(LD) -nostdlib -static
KERNEL_LINK_ELF  = $(KERNEL_LD_CMD) -T $(KERNEL_LD) -o $@ $(KERNEL_OBJ)
KERNEL_IMG_DEPS  = $(KERNEL_OBJ) $(KERNEL_LD) $(OUT)/kernel.elf
KERNEL_LINK_IMG  = $(LD) -nostdlib -static --oformat binary -T $(KERNEL_LD) -o $@ $(KERNEL_OBJ)
