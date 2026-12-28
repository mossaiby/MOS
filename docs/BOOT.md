# MOS Boot Design

## Disk layout (raw image, 512-byte sectors)

| LBA | Size | Contents |
|---|---|---|
| 0 | 1 | Stage 1 (MBR boot sector) + partition table |
| 1 – 63 | 63 sectors (31.5 KiB) | Stage 2 |
| 64 – 6143 | ≈3 MiB | Kernel flat binary (`kernel.bin`) for the BIOS path |
| 6144 – 16383 | 5 MiB | EFI system partition: FAT16 (MBR entry 1, type `0xEF`) with `\EFI\BOOT\BOOTX64.EFI`, `\MOS\KERNEL.BIN`, `\EFI\MOS\BOOT.CFG` |
| 16384 – end | rest | MOSFS partition (MBR partition entry 0, type `0x4D`) |

Every image is **hybrid**: a BIOS runs the MBR code (stage 1 → stage 2 → kernel at
LBA 64), UEFI firmware runs `BOOTX64.EFI` from the ESP. Both hand the kernel the same
machine state and `BootInfo`.

The image builder (`tools/mkimage.py`) writes the kernel location into the
stage 2 *locator* block, so stage 2 needs no file system.

The kernel image may be up to 6080 sectors (about 3 MiB): `mkimage` refuses a larger one.
Stage 2 counts sectors in 32 bits, and the UEFI loader reads `KERNEL.BIN` from the 5 MiB
ESP. Under OVMF the image and its bss must also end below 8 MiB (ACPI NVS starts there).
`make pad-image` builds `mos-pad.img` with a padded kernel of about 2 MiB (the normal
objects plus `tests/kernel_pad.asm`); the test runner boots it with both firmware types.

## Stage 1 (`boot/x86_64/bios/stage1.asm`)

Runs at 0x7C00 in real mode. Normalises segments, keeps the BIOS boot drive
(DL), checks INT 13h extensions, reads LBA 1–63 to 0x7E00, verifies the
`MOS2` signature, and jumps to it. All messages go to both the BIOS console
and COM1, so failures are visible in headless QEMU runs.

## Stage 2 (`boot/x86_64/bios/stage2.asm`)

1. Enable A20 (BIOS INT 15h/2401, then port 0x92), verified by a wrap-around test.
2. Collect the E820 memory map.
3. Load the kernel in 32 KiB chunks through a bounce buffer at 0x10000 and
   copy it to 1 MiB using unreal mode (re-entered after every BIOS call,
   because SeaBIOS resets segment caches).
4. Verify the kernel header magic `MOSK`.
5. Optionally set a VBE 32-bpp linear-framebuffer mode requested in the
   locator (width/height); falls back to text mode if not available.
6. Build initial page tables at 0x20000 (2 MiB pages):
   - identity map 0–4 GiB (needed by the jump and early framebuffer access),
   - direct map 0–4 GiB at `0xFFFF800000000000`,
   - kernel map 0–1 GiB at `0xFFFFFFFF80000000`.
7. Protected mode → PAE → EFER.LME|NXE → paging → 64-bit code segment.
8. Jump to the kernel entry `0xFFFFFFFF80100000` with `RDI` = physical
   address of `BootInfo`.

Failures print `MOS boot error: <reason>` and halt.

### Locator block (stage 2 offset 8, patched by mkimage)

| Offset | Type | Field |
|---|---|---|
| 0 | u32 | kernel LBA |
| 4 | u32 | kernel sectors |
| 8 | u16 | requested VBE width (0 = text mode) |
| 10 | u16 | requested VBE height |
| 12 | u16 | requested bpp (32) |
| 14 | u16 | flags (bit 0: self-test image; bit 1: show the kernel log instead of the splash screen) |

## Low memory map during boot

| Physical | Use |
|---|---|
| 0x0500 – 0x4FFF | stage 1/2 stack area (stack top 0x7C00 grows down) |
| 0x5000 – 0x5FFF | `BootInfo` + E820 table (at 0x5100, ≤ 128 entries) |
| 0x6000 – 0x63FF | VBE controller / mode info buffers |
| 0x7C00 | stage 1 |
| 0x7E00 – 0xFBFF | stage 2 |
| 0x10000 – 0x17FFF | disk bounce buffer |
| 0x20000 – 0x26FFF | initial page tables |
| 0x100000 – | kernel image, then BSS |

## Boot protocol (`include/mos/bootinfo.h`)

`BootInfo` (magic `MOSB`) contains the kernel physical range, the E820 map
pointer/count, framebuffer descriptor (address, width, height, pitch, bpp), the
boot drive, flags and the 8×16 font address. Version 2 (UEFI loader) adds the ACPI
RSDP address and the firmware type; version 3 adds the AP start-up page and the RAM disk
(address, size); the kernel accepts versions 1 to 3. The
kernel copies everything it needs before reclaiming low memory.

Kernel image header (`kernel/arch/x86_64/entry.asm`): `jmp`, `MOSK` at offset 8,
header version (2) at 12, and at 16 the image's memory size including bss
(`__kernel_size`, from the linker script), so a loader can reserve exactly that.

Machine state at the kernel entry (both loaders): long mode, interrupts off, page
tables identity-mapping 0–4 GiB in 2 MiB pages plus the same tables at
`0xFFFF800000000000` and the first GiB at `0xFFFFFFFF80000000`, GDT with code64 0x18
and data 0x20, RDI = physical address of the `BootInfo`.

## UEFI loader (`boot/uefi/loader.c`)

A PE32+ EFI application built with clang (`-target x86_64-unknown-windows`, Microsoft
x64 calling convention) and linked by GNU ld (`-m i386pep --subsystem 10`); own minimal
UEFI definitions (`boot/uefi/efi.h`), no EDK2 or gnu-efi.

1. `LoadedImage` → `SimpleFileSystem` of the boot partition; read `\EFI\MOS\BOOT.CFG` and
   `\MOS\KERNEL.BIN`. BOOT.CFG lines: `flags=N` (1 = self-test image), `video=native|WxH`,
   `ramdisk=0|1`, `splash=0|1` (0: show the kernel log at boot instead of the splash
   screen), `stage=1` (debugging: force the staged kernel copy).
2. Allocate exactly the kernel's memory size (header field) at physical 1 MiB
   (`AllocateAddress`) and copy the image there. If the firmware still uses that memory
   (OVMF keeps ACPI NVS at 8 MiB, real firmware may keep boot-services data at 1 MiB), the
   image is staged below 4 GiB instead; just before `ExitBootServices` the final memory map
   must show the 1 MiB range as loader/boot-services/free memory, and the handoff stub moves
   the kernel there (memmove) and clears its bss.
3. GOP: `video=native` keeps the firmware's mode (the panel resolution on laptops), `WxH`
   picks that mode or the largest smaller one; BGRX or an equivalent bit-mask format.
4. RSDP from the configuration table (ACPI 2.0 GUID, else 1.0).
5. `ramdisk=1`: the whole-disk Block I/O handle whose device path is the parent of the boot
   partition's is read for the MBR; the MOSFS partition (type 0x4D) is copied into memory of
   an OS-defined type (below 3 GiB), reported to the kernel as reserved, in `BootInfo.ramdisk_*`.
   The kernel mounts it only when no driver of its own finds a MOSFS partition.
6. Below 1 MiB (kept reserved by the kernel), preferring the BIOS loader's addresses: 8×16
   font (0x1000; generated at build time from DejaVu Sans Mono by `tools/mkfont.c` — there is
   no VGA BIOS font under UEFI), `BootInfo` (0x5000), memory map (0x6000), AP start-up page
   (0x8000, `BootInfo.ap_trampoline`), GDT + handoff parameters + stub (0x9000), a 16 KiB stack,
   page tables (0x20000; same layout as stage 2). Any of them moves elsewhere below 1 MiB if
   the firmware holds the preferred page.
7. `GetMemoryMap`, conversion to E820 entries (loader/boot-services/conventional memory
   become usable, ACPI reclaim/NVS keep their types, runtime services, MMIO and the RAM disk
   are reserved), `ExitBootServices` (retried if the map changed).
8. The position-independent handoff stub (`boot/uefi/handoff.asm`) loads CR3, switches to its
   own stack, loads the GDT, reloads the segments, moves a staged kernel, and jumps to
   `0xFFFFFFFF80100000` with RDI = `BootInfo`.

The kernel side needed two changes: ACPI uses `BootInfo.rsdp` when present, and the
PMM places its bitmap in the first usable E820 range after the kernel instead of
assuming the memory right after the image is free.

The ESP is built by `tools/mkfat.py` (FAT16, 8.3 names, 1 KiB clusters). Run with
`make run-uefi` (OVMF from the `ovmf` package).
