# armv7-virt: QEMU's generic ARM machine with a Cortex-A15 (LPAE, GICv2, generic timer, PL011,
# virtio-mmio, ramfb). QEMU loads the kernel (-kernel) and passes its device tree; mos.img is an
# MBR disk with the MOSFS root partition.

$(IMAGE): $(ROOTFS) tools/mkdisk.py
	$(PY) tools/mkdisk.py --out $@ --size-mb $(IMG_MB) --part 4d:$(ROOTFS) --part 82:swap:$(SWAP_SECTORS)

$(TEST_IMAGE): $(IMAGE)
	cp $< $@

# highmem=off: QEMU keeps every device below 4 GiB (MOS maps 32-bit physical MMIO first)
QEMU_CPU    := -cpu cortex-a15 -smp $(SMP) -m $(MEM) -nodefaults -no-reboot -semihosting
QEMU_DEVS   := -global virtio-mmio.force-legacy=false \
    -drive file=$(IMAGE),format=raw,if=none,id=d0 -device virtio-blk-device,drive=d0 \
    -netdev user,id=n0,hostfwd=tcp::5555-:7 -device virtio-net-device,netdev=n0 \
    -device ramfb -device virtio-keyboard-device -device virtio-tablet-device
QEMU_ARGS   := -M virt,highmem=off $(QEMU_CPU) -kernel $(KERNEL_IMG) $(if $(NOSPLASH),-append splash=0) $(QEMU_DEVS)
QEMU_SERIAL := -serial mon:stdio
RUN_DEPS    := $(KERNEL_IMG) $(IMAGE)

image test-image: $(KERNEL_IMG)
