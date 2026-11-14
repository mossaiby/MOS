# MOS Boot Design

## Disk layout (raw image, 512-byte sectors)

| LBA | Size | Contents |
|---|---|---|
| 0 | 1 | Stage 1 (MBR boot sector) + partition table |
| 1 – 63 | 63 sectors (31.5 KiB) | Stage 2 |
| 64 – 16383 | ≈8 MiB | Kernel flat binary (`kernel.bin`) |
| 16384 – end | rest | MOSFS partition (MBR partition entry 0, type `0x4D`) |

The image builder (`tools/mkimage.py`) writes the kernel location into the
stage 2 *locator* block, so stage 2 needs no file system.

## Stage 1 (`boot/stage1.asm`)

Runs at 0x7C00 in real mode. Normalises segments, keeps the BIOS boot drive
(DL), checks INT 13h extensions, reads LBA 1–63 to 0x7E00, verifies the
`MOS2` signature, and jumps to it. All messages go to both the BIOS console
and COM1, so failures are visible in headless QEMU runs.

## Stage 2 (`boot/stage2.asm`)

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
| 14 | u16 | flags (reserved) |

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

`BootInfo` (magic `MOSB`, version 1) contains the kernel physical range, the
E820 map pointer/count, framebuffer descriptor (address, width, height,
pitch, bpp) and the boot drive. The kernel copies everything it needs before
reclaiming low memory.

## Future: UEFI

A UEFI loader would produce the same `BootInfo` (memory map translated from
the UEFI map, framebuffer from GOP) and jump to the same entry point, so the
kernel does not change.
