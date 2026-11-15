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

KERNEL_CXX := $(shell find kernel -name '*.cpp' | sort)
KERNEL_ASM := $(shell find kernel -name '*.asm' | sort)
COMMON_C   := common/format.c common/string.c
KCOMMON_C  := $(COMMON_C) common/mosfs_core.c
KERNEL_OBJ := $(KERNEL_ASM:%.asm=$(OUT)/%.asm.o) $(KERNEL_CXX:%.cpp=$(OUT)/%.o) \
              $(KCOMMON_C:common/%.c=$(OUT)/kernel/common/%.o)

.PHONY: all kernel boot image run run-headless test clean debug libc
.SECONDARY:

all: image

# ---------------------------------------------------------------- user space (SDK)
UCFLAGS_COMMON := -nostdinc -isystem libc/include -isystem include -isystem $(GCC_INC) -Icommon                   -fno-pic -fno-pie -fno-stack-protector -fno-omit-frame-pointer -O2 -g                   -Wall -Wextra -Wno-unused-parameter -DMOS_FORMAT_FLOAT -D__MOS__
UCFLAGS   := -std=gnu11 $(UCFLAGS_COMMON)
ULDFLAGS  := -nostdlib -static -z max-page-size=0x1000 -T libc/mos.ld

LIBC_C   := $(wildcard libc/src/*.c) $(COMMON_C)
LIBC_ASM := libc/crt/setjmp.asm
LIBC_OBJ := $(patsubst %.c,$(OUT)/user/%.o,$(LIBC_C)) $(LIBC_ASM:%.asm=$(OUT)/user/%.asm.o)
LIBC_A   := $(OUT)/sdk/lib/libc.a
CRT0     := $(OUT)/sdk/lib/crt0.o

$(OUT)/user/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -MMD -MP -c -o $@ $<

# libc itself must not let the compiler rewrite its own functions into calls to themselves
$(OUT)/user/libc/%.o: libc/%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns -MMD -MP -c -o $@ $<

$(OUT)/user/common/%.o: common/%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns -MMD -MP -c -o $@ $<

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

# link a C program: $(call link_c,out,objs)
define link_user
	$(LD) $(ULDFLAGS) -o $(1) $(CRT0) $(2) $(LIBC_A) $(LIBGCC)
endef

$(OUT)/user/utest.elf: $(OUT)/user/user/tests/utest.o $(LIBC_A) $(CRT0)
	$(call link_user,$@,$<)

# ---------------------------------------------------------------- host tools and host unit tests
HOSTCC     := gcc
HOSTCFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -DMOS_HOST_TEST -DMOS_FORMAT_FLOAT \
              -Icommon -Iinclude
HOST_COMMON := common/mosfs_core.c common/format.c

$(OUT)/host/mosfs: tools/mosfs/mosfs.c $(HOST_COMMON) common/mosfs_core.h include/mos/mosfs.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/mosfs/mosfs.c $(HOST_COMMON)

$(OUT)/host-tests: tests/host/host_tests.c $(HOST_COMMON) common/mosfs_core.h include/mos/mosfs.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tests/host/host_tests.c $(HOST_COMMON)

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

$(OUT)/kernel/common/%.o: common/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -MMD -MP -c -o $@ $<

$(OUT)/kernel.elf: $(KERNEL_OBJ) kernel/kernel.ld
	$(LD) -nostdlib -z max-page-size=0x1000 -T kernel/kernel.ld -o $@ $(KERNEL_OBJ)

$(OUT)/kernel.bin: $(OUT)/kernel.elf
	$(OBJCOPY) -O binary $< $@

kernel: $(OUT)/kernel.bin
boot: $(OUT)/boot/stage1.bin $(OUT)/boot/stage2.bin

# ---------------------------------------------------------------- root file system
# Directory tree sysroot/ plus every program in USER_PROGS (installed as /bin/<name>).
# Programs: user/bin/NAME.c -> /bin/NAME. Multi-call binaries are installed under several names.
USER_BIN_SRC := $(wildcard user/bin/*.c)
USER_BINS    := $(patsubst user/bin/%.c,$(OUT)/user/bin/%.elf,$(USER_BIN_SRC))
FILEUTILS    := cat cp mv rm mkdir rmdir touch echo wc head grep hexdump sleep
SYSUTILS     := ps kill free meminfo cpuinfo uname poweroff env
USER_PROGS   := $(OUT)/user/utest.elf $(USER_BINS)
FS_MB      := $(shell echo $$(( $(IMG_MB) - 8 )))
MOSFS_TOOL := $(OUT)/host/mosfs

$(OUT)/user/bin/%.elf: $(OUT)/user/user/bin/%.o $(LIBC_A) $(CRT0)
	@mkdir -p $(dir $@)
	$(call link_user,$@,$<)

$(OUT)/rootfs.img: $(USER_PROGS) $(MOSFS_TOOL) $(shell find sysroot -type f 2>/dev/null)
	$(MOSFS_TOOL) mkfs $@ $(FS_MB) MOSROOT
	$(MOSFS_TOOL) import $@ sysroot /
	$(MOSFS_TOOL) mkdir $@ /bin
	for p in $(USER_PROGS); do $(MOSFS_TOOL) put $@ $$p /bin/$$(basename $$p .elf) || exit 1; done
	for t in $(FILEUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/fileutils.elf /bin/$$t || exit 1; done
	for t in $(SYSUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/sysutils.elf /bin/$$t || exit 1; done
	$(MOSFS_TOOL) check $@

IMAGE_DEPS := $(OUT)/boot/stage1.bin $(OUT)/boot/stage2.bin $(OUT)/kernel.bin tools/mkimage.py $(OUT)/rootfs.img
MKIMAGE    = $(PY) tools/mkimage.py --stage1 $(OUT)/boot/stage1.bin --stage2 $(OUT)/boot/stage2.bin \
             --kernel $(OUT)/kernel.bin --vbe $(VBE) --size-mb $(IMG_MB) --mosfs $(OUT)/rootfs.img

$(OUT)/mos.img: $(IMAGE_DEPS)
	$(MKIMAGE) --out $@

# Test image: same binaries and root fs, flag bit 0 set (kernel runs self-tests and exits QEMU).
$(OUT)/mos-test.img: $(IMAGE_DEPS)
	$(MKIMAGE) --flags 1 --out $@

image: $(OUT)/mos.img

QEMU_BASE := qemu-system-x86_64 -machine pc -cpu qemu64,+apic -smp $(SMP) -m $(MEM) \
             -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot

run: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio

run-headless: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio -display none

debug: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio -s -S

test: $(OUT)/mos-test.img $(OUT)/mos.img
	$(PY) tests/run_tests.py --build $(OUT)

clean:
	rm -rf build

-include $(shell find $(OUT) -name '*.d' 2>/dev/null)
