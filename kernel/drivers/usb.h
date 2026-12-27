// USB host support (UHCI, EHCI, xHCI, DWC2): HID keyboards, mice and tablets, hubs, mass storage,
// CDC Ethernet network adapters, audio output.
#pragma once
#include <stddef.h>
#include <stdint.h>
namespace usb {
void init();
int device_count();
int hid_count();
void ecm_register_boot();   // network adapters found at boot become interfaces (after the built-in NICs)

// USB audio output (/dev/dsp): 48 kHz 16-bit stereo PCM, converted to the device's format.
bool audio_present();
int audio_open();                                  // 0, -ENODEV (no device) or -EBUSY (open elsewhere)
int64_t audio_write(const void* pcm, size_t n);    // whole frames (4 bytes); blocks while the buffer is full
void audio_drain();                                // waits until the written sound has been sent
void audio_close();                                // drains, then allows the next open
struct AudioStats {
    uint32_t rate;
    uint8_t channels;
    bool present;
    uint64_t packets, bytes, underruns;
};
bool audio_stats(AudioStats* s);                   // false: no audio device was ever found
} // namespace usb
