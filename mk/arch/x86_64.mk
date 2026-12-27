# x86_64 architecture: toolchain and the architecture-specific parts of the kernel and user
# runtime. Included by the top-level Makefile; the machines are in mk/platform/x86_64-*.mk.
# Toolchain: host GCC, GNU binutils, NASM (see scripts/toolchain.sh).

MACHINES        := pc
DEFAULT_MACHINE := pc

CC      := gcc
CXX     := g++
LD      := ld
AR      := ar
NASM    := nasm
OBJCOPY := objcopy
CC_INC  := $(shell $(CC) -print-file-name=include)

# kernel: no red zone (interrupts use the same stack), kernel code model (-2 GiB), no SSE
KARCH_FLAGS   := -mno-red-zone -mcmodel=kernel -mgeneral-regs-only -fno-tree-loop-distribute-patterns
LINUX_ARCH_FLAGS := -Wno-unused-but-set-variable
# generic sources this architecture cannot build (none)
KERNEL_EXCLUDE :=
KERNEL_LD     := kernel/arch/x86_64/kernel.ld
KERNEL_IMG    := $(OUT)/kernel.bin

# user space
UARCH_FLAGS   := -Wno-format-truncation -Wno-stringop-truncation
NOBUILTIN     := -fno-builtin -fno-tree-loop-distribute-patterns
ULD_ARCH      :=
LIBGCC        := $(shell $(CC) -print-libgcc-file-name)
LIBGCC_EH     := $(shell $(CC) -print-file-name=libgcc_eh.a)
LIBSUPCXX     := $(shell $(CC) -print-file-name=libsupc++.a)

QEMU    ?= qemu-system-x86_64
BOOT_FILES = $(OUT)/boot/stage1.bin $(OUT)/boot/stage2.bin $(UEFI_DIR)/$(EFI_APP)

# AP start-up trampoline: 16-bit code assembled flat and embedded in the kernel
$(OUT)/kernel/arch/x86_64/ap_trampoline.bin: kernel/arch/x86_64/ap_trampoline.s16
	@mkdir -p $(dir $@)
	$(NASM) -f bin -o $@ $<

$(OUT)/kernel/arch/x86_64/ap_blob.asm.o: kernel/arch/x86_64/ap_blob.asm $(OUT)/kernel/arch/x86_64/ap_trampoline.bin
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 -DAP_TRAMPOLINE_BIN='"$(OUT)/kernel/arch/x86_64/ap_trampoline.bin"' -o $@ $<

# kernel link (rules in the Makefile): ELF for debugging, then a flat binary loaded at 1 MiB
# by the BIOS and UEFI loaders
# Two links: the first, with a 4 KiB .kaslr section, measures the KASLR table
# (kaslr_relocs.py --size); the second, over it, gives the section that size.
KERNEL_LD_CMD = $(LD) -nostdlib -z max-page-size=0x1000 --emit-relocs
kernel_link_elf = $(KERNEL_LD_CMD) -T $(KERNEL_LD) -o $@ $(1) && \
                  $(KERNEL_LD_CMD) --defsym=__kaslr_size=$$(python3 tools/kaslr_relocs.py --size $@) -T $(KERNEL_LD) -o $@ $(1)
KERNEL_LINK_ELF = $(call kernel_link_elf,$(KERNEL_OBJ))
KERNEL_IMG_DEPS = $(OUT)/kernel.elf tools/kaslr_relocs.py
# the flat image gets the KASLR relocation table (kernel.elf keeps --emit-relocs for it)
KERNEL_LINK_IMG = $(OBJCOPY) -O binary $(OUT)/kernel.elf $@ && python3 tools/kaslr_relocs.py $(OUT)/kernel.elf $@

# ---------------------------------------------------------------- boot loaders
# BIOS: stage 1 (MBR) and stage 2 (real mode -> long mode)
$(OUT)/boot/%.bin: boot/x86_64/bios/%.asm
	@mkdir -p $(dir $@)
	$(NASM) -f bin -o $@ $<

# UEFI: BOOTX64.EFI. clang emits COFF objects for the Microsoft x64 ABI that UEFI uses; GNU ld
# links them into a PE32+ EFI application (subsystem 10).
EFI_ARCH   := x64
EFI_APP    := BOOTX64.EFI
EFI_CFLAGS := -target x86_64-unknown-windows -ffreestanding -fshort-wchar -mno-red-zone -mno-stack-arg-probe \
              -fno-stack-protector -fno-builtin -O2 -Wall -Wextra -Iinclude -Iboot/uefi -I$(UEFI_DIR)

$(UEFI_DIR)/handoff.bin: boot/uefi/x86_64/handoff.asm
	@mkdir -p $(dir $@)
	$(NASM) -f bin -o $@ $<

$(UEFI_DIR)/uefi_handoff.h: $(UEFI_DIR)/handoff.bin tools/bin2c.py
	$(PY) tools/bin2c.py mos_handoff $< $@

$(UEFI_DIR)/loader.obj: boot/uefi/x86_64/loader.c boot/uefi/efi.h boot/uefi/efilib.h include/mos/bootinfo.h $(UEFI_DIR)/uefi_handoff.h $(UEFI_DIR)/uefi_font.h
	clang $(EFI_CFLAGS) -c -o $@ $<

$(UEFI_DIR)/$(EFI_APP): $(UEFI_DIR)/loader.obj
	$(LD) -m i386pep --subsystem 10 -e efi_main --image-base 0x10000000 -nostdlib -o $@ $<
