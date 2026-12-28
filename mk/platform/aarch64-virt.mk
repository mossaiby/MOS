# aarch64-virt: QEMU's generic ARM machine (Cortex-A53, GICv2, PL011, virtio-mmio, PCIe, ramfb).
# mos.img is an MBR disk like the PC's: an EFI system partition with BOOTAA64.EFI and the kernel,
# then the MOSFS root partition. QEMU boots it either way: loading the kernel Image directly
# (-kernel, the default) or through UEFI firmware (AAVMF, make run-uefi).

# BOOT.CFG: bootargs is the kernel command line ('test' runs the self-tests, 'splash=0' shows the
# kernel log instead of the splash screen)
$(POUT)/esp.img: $(UEFI_DIR)/$(EFI_APP) $(KERNEL_IMG) tools/mkfat.py $(SPLASH_OPT)
	@mkdir -p $(dir $@)
	printf 'bootargs=$(if $(NOSPLASH),splash=0)\n' > $(POUT)/boot.cfg
	$(PY) tools/mkfat.py $@ 14336 2048 /EFI/BOOT/$(EFI_APP)=$< /MOS/KERNEL.BIN=$(KERNEL_IMG) /EFI/MOS/BOOT.CFG=$(POUT)/boot.cfg

$(POUT)/esp-test.img: $(UEFI_DIR)/$(EFI_APP) $(KERNEL_IMG) tools/mkfat.py
	@mkdir -p $(dir $@)
	printf 'bootargs=test\n' > $(POUT)/boot-test.cfg
	$(PY) tools/mkfat.py $@ 14336 2048 /EFI/BOOT/$(EFI_APP)=$< /MOS/KERNEL.BIN=$(KERNEL_IMG) /EFI/MOS/BOOT.CFG=$(POUT)/boot-test.cfg

$(IMAGE): $(POUT)/esp.img $(ROOTFS) tools/mkdisk.py
	$(PY) tools/mkdisk.py --out $@ --size-mb $(IMG_MB) --part ef:$(POUT)/esp.img:14336 --part 4d:$(ROOTFS) --part 82:swap:$(SWAP_SECTORS)

# test image: the ESP asks for the self-tests; with -kernel, QEMU_TEST_ARGS passes 'test'
$(TEST_IMAGE): $(POUT)/esp-test.img $(ROOTFS) tools/mkdisk.py
	$(PY) tools/mkdisk.py --out $@ --size-mb $(IMG_MB) --part ef:$(POUT)/esp-test.img:14336 --part 4d:$(ROOTFS) --part 82:swap:$(SWAP_SECTORS)

# -nodefaults: QEMU's default devices are not needed (and some distro builds crash loading
# their modules).
QEMU_CPU    := -cpu cortex-a53 -smp $(SMP) -m $(MEM) -nodefaults -no-reboot -semihosting
QEMU_DEVS   := -global virtio-mmio.force-legacy=false \
    -drive file=$(IMAGE),format=raw,if=none,id=d0 -device virtio-blk-device,drive=d0 \
    -netdev user,id=n0,hostfwd=tcp::5555-:7 -device virtio-net-device,netdev=n0 \
    -device ramfb -device virtio-keyboard-device -device virtio-tablet-device
QEMU_ARGS   := -M virt $(QEMU_CPU) -kernel $(KERNEL_IMG) $(if $(NOSPLASH),-append splash=0) $(QEMU_DEVS)
QEMU_SERIAL := -serial mon:stdio
RUN_DEPS    := $(KERNEL_IMG) $(IMAGE)

# -kernel boots need the Image next to the disk
image test-image: $(KERNEL_IMG)

# UEFI firmware (AAVMF) instead of -kernel: the image's ESP holds BOOTAA64.EFI. acpi=off makes
# the firmware hand over QEMU's device tree (MOS does not read ACPI tables on AArch64).
.PHONY: run-uefi
UEFI_CODE ?= $(firstword $(wildcard $(TOOLS)/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd /usr/share/AAVMF/AAVMF_CODE.no-secboot.fd /usr/share/AAVMF/AAVMF_CODE.fd))
UEFI_VARS ?= $(firstword $(wildcard $(TOOLS)/usr/share/AAVMF/AAVMF_VARS.fd /usr/share/AAVMF/AAVMF_VARS.fd))
run-uefi: $(IMAGE)
	cp $(UEFI_VARS) $(POUT)/uefi-vars.fd
	$(QEMU_RUN) -M virt,acpi=off $(QEMU_CPU) $(QEMU_DEVS) \
	    -drive if=pflash,format=raw,readonly=on,file=$(UEFI_CODE) -drive if=pflash,format=raw,file=$(POUT)/uefi-vars.fd \
	    $(QEMU_WINDOW) $(QEMU_SERIAL)
