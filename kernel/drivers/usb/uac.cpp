// USB audio output: USB Audio Class 1.0 (USB Device Class Definition for Audio Devices 1.0
// and its Audio Data Formats document). Written from the specifications; no Linux code.
//
// An audio function has an AudioControl interface (class 1, subclass 1) and AudioStreaming
// interfaces (subclass 2). Alternate setting 0 of a streaming interface has no endpoint; another
// alternate setting carries a format (AS_GENERAL with the PCM tag, a Type I format descriptor:
// channels, bytes per sample, sample rates) and an isochronous OUT endpoint. Selecting that
// setting starts the stream: every service interval (1 ms at full speed) one packet carries
// the samples for that interval.
//
// The first output device found becomes /dev/dsp. Programs write 48 kHz 16-bit stereo PCM;
// the driver converts it to the device's rate (linear interpolation) and channel count, and a
// thread keeps a few milliseconds of packets queued on the controller (Hcd::iso_queue). When
// the written data runs out the stream pauses; the last part of a packet is padded with
// silence once the writer stops.
#include "drivers/usb/core.h"
#include "drivers/usb.h"
#include "sched/sync.h"
#include "sched/sched.h"
#include "core/log.h"
#include "core/time.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace usb {

namespace {

constexpr uint8_t CS_INTERFACE = 0x24, CS_ENDPOINT = 0x25, AS_GENERAL = 1, FORMAT_TYPE = 2;
constexpr uint32_t SRC_RATE = 48000;            // /dev/dsp's format: 48 kHz, 16-bit, stereo
constexpr uint32_t FIFO_FRAMES = 16384;         // about 340 ms of written sound
constexpr int QUEUE_TARGET = 24;                // packets kept queued on the controller

struct Uac {
    Device* dev = nullptr;
    Pipe* out = nullptr;
    uint16_t maxp = 0;
    uint8_t iface = 0, alt = 0, ep = 0, channels = 2;
    uint32_t rate = SRC_RATE;
    uint32_t period_us = 1000;                  // service interval
    volatile bool gone = false, running = false;
    // written frames (L, R), a ring of FIFO_FRAMES
    int16_t* fifo = nullptr;
    volatile uint32_t head = 0, tail = 0;       // tail: next frame to send
    uint32_t pos_frac = 0;                      // 16.16 position between fifo[tail] and the next frame
    uint64_t acc = 0;                           // device frames owed (in units of 1/1000000)
    uint64_t last_write = 0;
    volatile bool draining = false, open = false;
    uint8_t* packet = nullptr;
    uint64_t packets = 0, bytes = 0, underruns = 0;
    bool streaming = false;
    sched::Mutex lock;                          // fifo indices against the writer
};

Uac* g_uac;                                     // the first output device: /dev/dsp
sched::Mutex g_uac_lock;

int ctrl(Device* d, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len) {
    uint8_t s[8] = {type, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8),
                    (uint8_t)len, (uint8_t)(len >> 8)};
    return d->hc->control(d->hc, d, s, data, len);
}

uint32_t fifo_count(const Uac* u) { return u->head - u->tail; }

// One packet's worth of device frames from the fifo: false while too few were written (unless
// the writer is done, then the rest is padded with silence).
bool build_packet(Uac* u, int* out_len) {
    u->acc += (uint64_t)u->rate * u->period_us;
    uint32_t n = (uint32_t)(u->acc / 1000000);
    uint32_t frame_bytes = 2u * u->channels;
    if (n * frame_bytes > u->maxp) n = u->maxp / frame_bytes;
    // source frames this packet consumes: (pos_frac + n * step) >> 16, plus one for interpolation
    uint32_t step = (uint32_t)(((uint64_t)SRC_RATE << 16) / u->rate);
    uint32_t need = (uint32_t)(((uint64_t)u->pos_frac + (uint64_t)n * step) >> 16) + 1;
    uint32_t have;
    bool idle;
    {
        sched::MutexGuard g(u->lock);
        have = fifo_count(u);
        idle = u->draining || kern::uptime_ms() - u->last_write > 30;
    }
    if (have < need && !(idle && have)) {
        u->acc -= (uint64_t)u->rate * u->period_us;   // nothing sent: this interval's frames are not owed
        return false;
    }
    u->acc -= (uint64_t)n * 1000000;
    auto* o = (int16_t*)u->packet;
    uint32_t t = u->tail, frac = u->pos_frac;
    for (uint32_t i = 0; i < n; i++) {
        int32_t l = 0, r = 0;
        if (t - u->tail < have) {
            const int16_t* a = &u->fifo[(t % FIFO_FRAMES) * 2];
            const int16_t* b = t + 1 - u->tail < have ? &u->fifo[((t + 1) % FIFO_FRAMES) * 2] : a;
            l = a[0] + (((b[0] - a[0]) * (int32_t)frac) >> 16);
            r = a[1] + (((b[1] - a[1]) * (int32_t)frac) >> 16);
        }
        if (u->channels == 1) {
            o[i] = (int16_t)((l + r) / 2);
        } else {
            o[i * u->channels] = (int16_t)l;
            o[i * u->channels + 1] = (int16_t)r;
            for (int c = 2; c < u->channels; c++) o[i * u->channels + c] = 0;
        }
        frac += step;
        t += frac >> 16;
        frac &= 0xFFFF;
    }
    {
        sched::MutexGuard g(u->lock);
        uint32_t used = t - u->tail;
        u->tail = used > have ? u->head : t;
        u->pos_frac = used > have ? 0 : frac;
    }
    *out_len = (int)(n * frame_bytes);
    return true;
}

void stream_thread(void* arg) {
    auto* u = (Uac*)arg;
    Hcd* hc = u->dev->hc;
    while (!u->gone) {
        int pending = hc->iso_pending(hc, u->out);
        int len;
        if (pending < QUEUE_TARGET && build_packet(u, &len)) {
            if (hc->iso_queue(hc, u->out, u->packet, (uint16_t)len) == 0) {
                u->streaming = true;
                u->packets++;
                u->bytes += (uint64_t)len;
            }
            continue;
        }
        if (u->streaming && pending == 0) {   // the queue ran dry: the stream pauses
            u->streaming = false;
            if (fifo_count(u)) u->underruns++;
            u->acc = 0;
        }
        sched::sleep_ms(pending > QUEUE_TARGET / 2 ? 4 : 1);
    }
    u->running = false;
}

} // namespace

bool uac_probe(Device* d, const uint8_t* cfg, int len) {
    int iface = -1, alt = -1, cls = -1, sub = -1, proto = -1;
    bool pcm = false, have_format = false, found = false;
    uint8_t channels = 0, subframe = 0, best_iface = 0, best_alt = 0, ep = 0, interval = 1;
    uint16_t maxp = 0;
    uint32_t rate = 0, ep_attrs = 0;
    uint32_t rates[8];
    int nrates = 0;
    bool continuous = false;
    uint32_t lo = 0, hi = 0;
    bool audio = false;
    for (int o = 0; o + 1 < len && cfg[o] && !found; o += cfg[o]) {
        const uint8_t* x = cfg + o;
        if (x[1] == 4 && x[0] >= 9) {   // interface: a new alternate setting starts over
            iface = x[2], alt = x[3], cls = x[5], sub = x[6], proto = x[7];
            pcm = have_format = false;
            if (cls == 1) audio = true;
        } else if (cls == 1 && sub == 2 && proto == 0 && alt > 0) {
            if (x[1] == CS_INTERFACE && x[2] == AS_GENERAL && x[0] >= 7) {
                pcm = (x[5] | x[6] << 8) == 1;   // wFormatTag PCM
            } else if (x[1] == CS_INTERFACE && x[2] == FORMAT_TYPE && x[0] >= 8 && x[3] == 1) {
                channels = x[4], subframe = x[5];
                nrates = 0, continuous = x[7] == 0;
                if (continuous && x[0] >= 14) {
                    lo = x[8] | x[9] << 8 | x[10] << 16, hi = x[11] | x[12] << 8 | x[13] << 16;
                } else {
                    for (int k = 0; k < x[7] && k < 8 && 8 + 3 * k + 2 < x[0]; k++)
                        rates[nrates++] = x[8 + 3 * k] | x[9 + 3 * k] << 8 | x[10 + 3 * k] << 16;
                }
                have_format = true;
            } else if (x[1] == 5 && x[0] >= 7 && (x[3] & 3) == 1 && !(x[2] & 0x80) && pcm && have_format &&
                       subframe == 2 && channels >= 1 && channels <= 8) {
                best_iface = (uint8_t)iface, best_alt = (uint8_t)alt, ep = x[2];
                maxp = (uint16_t)((x[4] | x[5] << 8) & 0x7FF), interval = x[6];
                rate = 0;
                if (continuous) rate = SRC_RATE >= lo && SRC_RATE <= hi ? SRC_RATE : hi;
                for (int k = 0; k < nrates; k++)
                    if (!rate || rates[k] == SRC_RATE) rate = rates[k];
                found = rate != 0;
                // the class-specific endpoint descriptor that follows says whether the rate is settable
                int n = o + x[0];
                if (n + 3 < len && cfg[n + 1] == CS_ENDPOINT && cfg[n + 2] == 1) ep_attrs = cfg[n + 3];
            }
        }
    }
    if (!found) {   // not ours (a headset's buttons may still be a HID interface)
        if (audio) LOG("usb", "%s: device %u: audio device without a 16-bit PCM output (not supported)",
                       d->hc->name, d->address);
        return false;
    }
    Hcd* hc = d->hc;
    if (!hc->open_iso) {
        LOG("usb", "%s: device %u: USB audio needs isochronous transfers (not on this controller)", hc->name, d->address);
        return true;
    }
    if (ctrl(d, 0x01, 11, best_alt, best_iface, nullptr, 0) < 0) {   // SET_INTERFACE
        LOG("usb", "%s: device %u: cannot select the audio stream", hc->name, d->address);
        return true;
    }
    if (ep_attrs & 1) {   // SET_CUR(SAMPLING_FREQ_CONTROL) on the endpoint; a stall is fine
        uint8_t f[3] = {(uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)(rate >> 16)};
        ctrl(d, 0x22, 0x01, 0x0100, ep, f, 3);
    }
    Pipe* p = hc->open_iso(hc, d, ep, maxp, interval);
    if (!p) {
        LOG("usb", "%s: device %u: cannot open the audio endpoint", hc->name, d->address);
        return true;
    }
    sched::MutexGuard g(g_uac_lock);
    if (g_uac && !g_uac->gone) {
        LOG("usb", "%s: device %u: a second audio output (only one is used)", hc->name, d->address);
        return true;
    }
    Uac* u = g_uac;   // plugged in again: keep the old fifo
    if (!u) {
        if (!(u = new Uac()) || !(u->fifo = (int16_t*)mm::kmalloc(FIFO_FRAMES * 4)) ||
            !(u->packet = (uint8_t*)mm::kmalloc(1024))) {
            LOG("usb", "%s: device %u: out of memory for audio", hc->name, d->address);
            return true;
        }
        g_uac = u;
    }
    u->dev = d, u->out = p, u->maxp = maxp, u->iface = best_iface, u->alt = best_alt, u->ep = ep;
    u->channels = channels, u->rate = rate;
    uint32_t b = interval < 1 ? 1 : interval > 16 ? 16 : interval;
    u->period_us = (d->speed <= SPEED_FULL ? 1000u : 125u) << (b - 1);
    u->acc = 0;
    u->streaming = false;
    u->gone = false;
    u->running = true;
    LOG("usb", "%s: device %u: audio output, %u Hz, %u channel(s), 16-bit, endpoint %02x (%u bytes every %u us)",
        hc->name, d->address, rate, channels, ep, maxp, u->period_us);
    sched::start(sched::create_kernel_thread("usb-audio", stream_thread, u, sched::PRIO_HIGH));
    return true;
}

void uac_detach(Device* d) {
    Uac* u;
    {
        sched::MutexGuard g(g_uac_lock);
        u = g_uac && g_uac->dev == d && !g_uac->gone ? g_uac : nullptr;
        if (u) u->gone = true;
    }
    if (!u) return;
    for (int i = 0; i < 2000 && u->running; i++) sched::sleep_ms(1);   // its pipe is freed next
    LOG("usb", "audio output removed");
}

// ---------------------------------------------------------------- /dev/dsp
bool audio_present() { return g_uac && !g_uac->gone; }

int audio_open() {
    sched::MutexGuard g(g_uac_lock);
    if (!g_uac || g_uac->gone) return -MOS_ENODEV;
    if (g_uac->open) return -MOS_EBUSY;
    g_uac->open = true;
    g_uac->draining = false;
    return 0;
}

int64_t audio_write(const void* data, size_t n) {
    Uac* u = g_uac;
    if (!u) return -MOS_ENODEV;
    auto* src = (const int16_t*)data;
    size_t frames = n / 4, done = 0;
    while (done < frames) {
        if (u->gone) return done ? (int64_t)(done * 4) : -MOS_EIO;
        uint32_t room;
        {
            sched::MutexGuard g(u->lock);
            room = FIFO_FRAMES - fifo_count(u);
            uint32_t k = (uint32_t)(frames - done < room ? frames - done : room);
            for (uint32_t i = 0; i < k; i++) {
                uint32_t at = ((u->head + i) % FIFO_FRAMES) * 2;
                u->fifo[at] = src[(done + i) * 2];
                u->fifo[at + 1] = src[(done + i) * 2 + 1];
            }
            u->head += k;
            u->last_write = kern::uptime_ms();
            u->draining = false;
            done += k;
            room -= k;
        }
        if (done < frames) sched::sleep_ms(5);   // full: wait for the stream to take some
    }
    return (int64_t)(frames * 4);
}

void audio_drain() {
    Uac* u = g_uac;
    if (!u) return;
    u->draining = true;
    Hcd* hc = u->dev->hc;
    for (int i = 0; i < 5000; i++) {   // at most 5 s
        {
            sched::MutexGuard g(g_uac_lock);   // the pipe stays while this is held (uac_detach)
            if (u->gone || (!fifo_count(u) && hc->iso_pending(hc, u->out) == 0)) break;
        }
        sched::sleep_ms(2);
    }
}

void audio_close() {
    audio_drain();
    sched::MutexGuard g(g_uac_lock);
    if (g_uac) g_uac->open = false;
}

bool audio_stats(AudioStats* s) {
    Uac* u = g_uac;
    if (!u) return false;
    s->rate = u->rate;
    s->channels = u->channels;
    s->packets = u->packets;
    s->bytes = u->bytes;
    s->underruns = u->underruns;
    s->present = !u->gone;
    return true;
}

} // namespace usb
