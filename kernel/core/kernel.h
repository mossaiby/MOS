// Global kernel state shared across subsystems.
#pragma once
#include <mos/bootinfo.h>

namespace kern {
extern mos_bootinfo g_bootinfo;
extern mos_e820_entry g_mmap[128];
extern uint8_t g_font[4096];       // 8x16 glyphs from the VGA BIOS (zero if unavailable)
inline bool test_mode() { return g_bootinfo.flags & MOS_BOOT_FLAG_TEST; }
} // namespace kern
