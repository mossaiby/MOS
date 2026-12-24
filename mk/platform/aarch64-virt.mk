# aarch64-virt: QEMU's generic ARM machine (Cortex-A53, GICv2, PL011, virtio-mmio, ramfb).
# mos.img is an MBR disk with the MOSFS root partition, found like on a PC; QEMU loads the
# kernel Image directly (-kernel).

$(IMAGE): $(ROOTFS) tools/mkdisk.py
	@mkdir -p $(dir $@)
	$(PY) tools/mkdisk.py --out $@ --size-mb $(IMG_MB) --part 4d:$(ROOTFS)

# test image: the same disk; the kernel command line 'test' runs the self-tests (QEMU_TEST_ARGS)
$(TEST_IMAGE): $(IMAGE)
	cp $< $@

# -nodefaults: QEMU's default devices are not needed (and some distro builds crash loading
# their modules).
QEMU_ARGS   := -M virt -cpu cortex-a53 -smp $(SMP) -m $(MEM) -nodefaults -no-reboot -semihosting \
    -kernel $(KERNEL_IMG) -global virtio-mmio.force-legacy=false \
    -drive file=$(IMAGE),format=raw,if=none,id=d0 -device virtio-blk-device,drive=d0 \
    -netdev user,id=n0,hostfwd=tcp::5555-:7 -device virtio-net-device,netdev=n0 \
    -device ramfb -device virtio-keyboard-device -device virtio-tablet-device
QEMU_SERIAL := -serial mon:stdio
RUN_DEPS    := $(KERNEL_IMG) $(IMAGE)

# QEMU loads the kernel itself: an image is only runnable with it
image test-image: $(KERNEL_IMG)
