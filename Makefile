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

KERNEL_CXX := $(shell find kernel -name '*.cpp' | sort)
KERNEL_ASM := $(shell find kernel -name '*.asm' | sort)
COMMON_C   := common/format.c common/string.c
KERNEL_OBJ := $(KERNEL_ASM:%.asm=$(OUT)/%.asm.o) $(KERNEL_CXX:%.cpp=$(OUT)/%.o) \
              $(COMMON_C:common/%.c=$(OUT)/kernel/common/%.o)

.PHONY: all kernel boot image run run-headless test clean debug

all: image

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

IMAGE_DEPS := $(OUT)/boot/stage1.bin $(OUT)/boot/stage2.bin $(OUT)/kernel.bin tools/mkimage.py

$(OUT)/mos.img: $(IMAGE_DEPS)
	$(PY) tools/mkimage.py --stage1 $(OUT)/boot/stage1.bin --stage2 $(OUT)/boot/stage2.bin \
	    --kernel $(OUT)/kernel.bin --vbe $(VBE) --size-mb $(IMG_MB) --out $@

# Test image: same binaries, flag bit 0 set (kernel runs self-tests and exits QEMU).
$(OUT)/mos-test.img: $(IMAGE_DEPS)
	$(PY) tools/mkimage.py --stage1 $(OUT)/boot/stage1.bin --stage2 $(OUT)/boot/stage2.bin \
	    --kernel $(OUT)/kernel.bin --vbe $(VBE) --size-mb $(IMG_MB) --flags 1 --out $@

image: $(OUT)/mos.img

QEMU_BASE := qemu-system-x86_64 -machine pc -cpu qemu64,+apic -smp $(SMP) -m $(MEM) \
             -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot

run: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio

run-headless: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio -display none

debug: $(OUT)/mos.img
	$(QEMU_BASE) -drive file=$<,format=raw,if=ide -serial stdio -s -S

test: $(OUT)/mos-test.img
	$(PY) tests/run_tests.py --build $(OUT)

clean:
	rm -rf build

-include $(shell find $(OUT) -name '*.d' 2>/dev/null)
