# x86_64-pc: a PC (QEMU pc/q35, real machines) with a BIOS or UEFI.
# mos.img is a hybrid disk: MBR boot code (stage 1/2) and an EFI system partition with
# BOOTX64.EFI, both loading the same kernel; the MOSFS root partition follows.

# BOOT.CFG: flags=1 runs the kernel self-tests (like mkimage --flags 1 for BIOS); video=native keeps
# the firmware's mode (the panel resolution on real machines); ramdisk=1 makes the loader copy the
# MOSFS partition into memory for machines whose boot disk MOS cannot drive (e.g. NVMe); splash=0
# shows the kernel log instead of the splash screen (mkimage --flags 2 for BIOS).
$(POUT)/esp.img: $(UEFI_DIR)/$(EFI_APP) $(KERNEL_IMG) tools/mkfat.py $(SPLASH_OPT)
	@mkdir -p $(dir $@)
	printf 'flags=0\nvideo=native\nramdisk=1\n$(if $(NOSPLASH),splash=0\n)' > $(POUT)/boot.cfg
	$(PY) tools/mkfat.py $@ 10240 6144 /EFI/BOOT/$(EFI_APP)=$< /MOS/KERNEL.BIN=$(KERNEL_IMG) /EFI/MOS/BOOT.CFG=$(POUT)/boot.cfg

$(POUT)/esp-test.img: $(UEFI_DIR)/$(EFI_APP) $(KERNEL_IMG) tools/mkfat.py
	@mkdir -p $(dir $@)
	printf 'flags=1\nvideo=1024x768\nramdisk=1\n' > $(POUT)/boot-test.cfg
	$(PY) tools/mkfat.py $@ 10240 6144 /EFI/BOOT/$(EFI_APP)=$< /MOS/KERNEL.BIN=$(KERNEL_IMG) /EFI/MOS/BOOT.CFG=$(POUT)/boot-test.cfg

IMAGE_DEPS := $(OUT)/boot/stage1.bin $(OUT)/boot/stage2.bin $(KERNEL_IMG) tools/mkimage.py $(ROOTFS)
MKIMAGE    = $(PY) tools/mkimage.py --stage1 $(OUT)/boot/stage1.bin --stage2 $(OUT)/boot/stage2.bin \
             --kernel $(KERNEL_IMG) --vbe $(VBE) --size-mb $(IMG_MB) --swap-mb $(SWAP_MB) --mosfs $(ROOTFS)

$(IMAGE): $(IMAGE_DEPS) $(POUT)/esp.img $(SPLASH_OPT)
	$(MKIMAGE) --flags $(if $(NOSPLASH),2,0) --esp $(POUT)/esp.img --out $@

# test image: same binaries and root fs, flag bit 0 set (the kernel runs its self-tests and exits QEMU)
$(TEST_IMAGE): $(IMAGE_DEPS) $(POUT)/esp-test.img
	$(MKIMAGE) --flags 1 --esp $(POUT)/esp-test.img --out $@

# large-kernel test image (tests/run_tests.py boots it with the BIOS and with UEFI): the kernel
# objects plus tests/kernel_pad.asm, about 2 MiB of flat image, which checks itself at boot
PAD_IMAGE := $(POUT)/mos-pad.img
.PHONY: pad-image
pad-image: $(PAD_IMAGE)

$(OUT)/kernel_pad.o: tests/kernel_pad.asm $(KERNEL_IMG)
	p=$$(( 2048 - $$(stat -c %s $(KERNEL_IMG)) / 1024 )); if [ $$p -lt 256 ]; then p=256; fi; \
	$(NASM) -f elf64 -DNWORDS=16384 -DPAD_KB=$$p -o $@ $<

$(OUT)/kernel-pad.elf: $(KERNEL_OBJ) $(OUT)/kernel_pad.o $(KERNEL_LD)
	$(call kernel_link_elf,$(KERNEL_OBJ) $(OUT)/kernel_pad.o)

$(OUT)/kernel-pad.bin: $(OUT)/kernel-pad.elf tools/kaslr_relocs.py
	$(OBJCOPY) -O binary $< $@ && python3 tools/kaslr_relocs.py $< $@

$(POUT)/esp-pad.img: $(UEFI_DIR)/$(EFI_APP) $(OUT)/kernel-pad.bin tools/mkfat.py
	@mkdir -p $(dir $@)
	printf 'flags=0\nvideo=1024x768\nramdisk=0\n' > $(POUT)/boot-pad.cfg
	$(PY) tools/mkfat.py $@ 10240 6144 /EFI/BOOT/$(EFI_APP)=$< /MOS/KERNEL.BIN=$(OUT)/kernel-pad.bin /EFI/MOS/BOOT.CFG=$(POUT)/boot-pad.cfg

$(PAD_IMAGE): $(IMAGE_DEPS) $(OUT)/kernel-pad.bin $(POUT)/esp-pad.img
	$(MKIMAGE) --kernel $(OUT)/kernel-pad.bin --esp $(POUT)/esp-pad.img --out $@

QEMU_BASE := -machine pc -cpu qemu64,+apic,+smep,+smap,+rdrand -smp $(SMP) -m $(MEM) \
             -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot \
             -netdev user,id=n0,hostfwd=tcp::5555-:7 -device e1000,netdev=n0 \
             -device qemu-xhci,id=xhci -device usb-hub,bus=xhci.0,port=1 -device usb-kbd,bus=xhci.0,port=1.1 \
             -device usb-tablet,bus=xhci.0,port=2
QEMU_ARGS   := $(QEMU_BASE) -drive file=$(IMAGE),format=raw,if=ide
QEMU_SERIAL := -serial mon:stdio
RUN_DEPS    := $(IMAGE)

# machine variants
.PHONY: run-virtio run-ahci run-uefi
# VirtIO disk and NIC (the virtio NIC becomes eth1 next to the e1000 eth0)
run-virtio: $(IMAGE)
	$(QEMU_RUN) $(QEMU_BASE) -drive file=$<,format=raw,if=virtio -netdev user,id=n1 -device virtio-net-pci,netdev=n1 $(QEMU_WINDOW) $(QEMU_SERIAL)
# SATA disk on an AHCI controller
run-ahci: $(IMAGE)
	$(QEMU_RUN) $(QEMU_BASE) -device ahci,id=ahci -drive id=d0,file=$<,if=none,format=raw -device ide-hd,drive=d0,bus=ahci.0 $(QEMU_WINDOW) $(QEMU_SERIAL)
# UEFI firmware (OVMF) instead of the BIOS: the image's ESP holds BOOTX64.EFI
UEFI_CODE ?= /usr/share/OVMF/OVMF_CODE_4M.fd
UEFI_VARS ?= /usr/share/OVMF/OVMF_VARS_4M.fd
run-uefi: $(IMAGE)
	cp $(UEFI_VARS) $(POUT)/uefi-vars.fd
	$(QEMU_RUN) $(QEMU_BASE) -drive if=pflash,format=raw,readonly=on,file=$(UEFI_CODE) -drive if=pflash,format=raw,file=$(POUT)/uefi-vars.fd \
	    -drive file=$<,format=raw,if=ide $(QEMU_WINDOW) $(QEMU_SERIAL)
