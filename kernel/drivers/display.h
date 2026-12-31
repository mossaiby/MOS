// Display drivers. One driver owns the screen: a mode-setting driver when the machine has a
// display device MOS can program (virtio-gpu, the Bochs/QEMU VGA "dispi" interface), else the
// framebuffer the firmware left behind (UEFI GOP, VBE, QEMU ramfb, the Raspberry Pi mailbox),
// which on AArch64 can also be set to another size. The current mode is a linear 32 bpp
// framebuffer (0x00RRGGBB words) that the kernel console and the compositor draw into; some
// drivers also need a flush to show changed pixels, and some draw a hardware mouse pointer.
#pragma once
#include <stdint.h>
#include <mos/ipc.h>

namespace dev::display {

struct Mode {
    uint64_t phys;          // framebuffer, physical
    uint32_t width, height, pitch;
    uint64_t cache_bits;    // PTE cache bits for mappings of it
    uint32_t* kernel;       // kernel mapping
    // The outputs that show it (two monitors on virtio-gpu): each one's part of the
    // framebuffer. Drivers with one output leave nscreens 0; it then becomes the whole mode.
    uint32_t nscreens;
    struct { uint32_t x, y, w, h; } screens[MOS_MAX_SCREENS];
};

struct Driver {
    const char* name;
    uint32_t max_w, max_h;                                       // largest mode
    bool (*set_mode)(uint32_t w, uint32_t h, Mode* out);         // null: fixed mode
    void (*flush)(uint32_t x, uint32_t y, uint32_t w, uint32_t h); // null: scanned out directly
    bool (*cursor_image)(const uint32_t* argb, int hot_x, int hot_y); // null: no hardware cursor
    void (*cursor_move)(int x, int y, bool visible);
    void (*poll)();         // null: nothing to check; else may call request_mode (process context)
};

void init_firmware();       // early: the firmware framebuffer from the boot info, if any
bool probe();               // after PCI enumeration: true if a driver took the screen over

bool present();
const Mode& mode();
const char* driver_name();
uint32_t flags();           // MOS_DISPLAY_*
void set_touch();           // the screen has a touch panel (MOS_DISPLAY_TOUCH)
int modes(mos_display_mode* out, int max);
void preferred(uint32_t* w, uint32_t* h);
void info(mos_display_info* out);
// Kernel side of a mode change (the owner's mapping is ipc's business). 0 or -errno.
int set_mode(uint32_t w, uint32_t h);
// The driver's framebuffer for the current size changed (the LT29i turned upside down): the
// next set_mode of the same size asks the driver again.
void mode_stale();
// Whether set_mode(w, h) would be accepted (0 or -errno), without changing anything.
int check_mode(uint32_t w, uint32_t h);
void flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
// Display events (the host window was resized). Process context, no locks held: not from the
// console's flush, which runs under the log lock.
void poll();
bool cursor_image(const uint32_t* argb, int hot_x, int hot_y);
void cursor_move(int x, int y, bool visible);

// Called by drivers.
void register_driver(const Driver* d, const Mode& m);   // takes over the screen in mode m
void set_preferred(uint32_t w, uint32_t h);             // e.g. the host window was resized
void parse_video_arg(const char* args, uint32_t* w, uint32_t* h);   // "video=WxH", 0 if absent
const char* kernel_args();                              // the kernel command line ("" if none)
void request_mode(uint32_t w, uint32_t h);              // ask the screen's owner for a new mode
// Who hears about request_mode (ipc: a message to the compositor). Unset: the mode is set.
void set_request_hook(void (*fn)(uint32_t w, uint32_t h));

// The drivers
bool bochs_probe(bool foreign);   // foreign: also when the firmware framebuffer is elsewhere
bool virtio_gpu_probe();

} // namespace dev::display

namespace arch {
// Firmware framebuffer that can be set to another size (QEMU ramfb, Raspberry Pi mailbox).
// Null name: the firmware framebuffer keeps the size it booted with.
const char* firmware_display_name();
bool firmware_set_mode(uint32_t w, uint32_t h, dev::display::Mode* out);
using firmware_flush_fn = void (*)(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
firmware_flush_fn firmware_flush();   // null: the firmware framebuffer is scanned out directly
void firmware_cursor(dev::display::Driver* d);   // sets d's cursor hooks if there is a hardware pointer
}
