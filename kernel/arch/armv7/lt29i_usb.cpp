// The LT29i's USB port as a device: a CDC-ACM serial port that carries the kernel log to the
// PC (inbox drivers on Windows, Linux and macOS) and types what the PC sends into the console.
// It also answers a screenshot request (tools/mos-screenshot.ps1), as adb's screencap would,
// and copies files to and from the PC (tools/mos-file.ps1), as adb pull and push would.
//
// The controller is MSM8960's USB1_HS, a ChipIdea core with an EHCI-style device interface and
// a ULPI PHY. Sony's boot loader runs fastboot on it, so its clocks are on when MOS starts;
// MOS resets the core and runs it in device mode, polled from a kernel thread. Register
// layout and start-up order as LK's hsusb.c (platform/msm_shared) and Linux's ci13xxx_udc.c.
#include "arch/arch.h"
#include "core/kernel.h"
#include "core/log.h"
#include "drivers/console.h"
#include "drivers/display.h"
#include "drivers/input.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "core/time.h"
#include "mm/mm.h"
#include "sched/sched.h"

using namespace arch;

void touch_inject(bool down, uint32_t x, uint32_t y);   // lt29i.cpp
namespace arch { void lt29i_pointer(uint32_t x, uint32_t y, uint32_t buttons); }   // lt29i.cpp

namespace {

constexpr uint64_t USB_PHYS = 0x12500000, GCC_PHYS = 0x00900000;
constexpr uint32_t USBCMD = 0x140, USBSTS = 0x144, USBINTR = 0x148, DEVICEADDR = 0x154,
                   EPLISTADDR = 0x158, PORTSC = 0x184, OTGSC = 0x1A4, USBMODE = 0x1A8,
                   SETUPSTAT = 0x1AC, PRIME = 0x1B0, FLUSH = 0x1B4,
                   COMPLETE = 0x1BC, SBUSCFG = 0x090, AHBMODE = 0x098;
constexpr uint32_t EPCTRL(int n) { return 0x1C0 + 4u * n; }
constexpr uint32_t STS_URI = 1u << 6, STS_PCI = 1u << 2;
constexpr uint32_t TXE = 1u << 23, TXR = 1u << 22, TXS = 1u << 16, RXE = 1u << 7,
                   RXR = 1u << 6, RXS = 1u << 0, TXT_BULK = 2u << 18, TXT_INT = 3u << 18,
                   RXT_BULK = 2u << 2;
constexpr uint32_t CFG_ZLT = 1u << 29, CFG_IOS = 1u << 15;
constexpr uint32_t TD_IOC = 1u << 15, TD_ACTIVE = 1u << 7, TD_HALTED = 1u << 6;

volatile uint8_t* g_usb;
uint32_t ur(uint32_t o) { return mmio_read32(g_usb + o); }
void uw(uint32_t o, uint32_t v) { mmio_write32(g_usb + o, v); }

// The endpoint queue heads (64 bytes each, out then in per endpoint), the transfer descriptors
// and the buffers, in one uncached 16 KiB block: [0, 2K) heads, [2K, 3K) descriptors,
// [4K, 8K) the log's IN buffer, [8K, 9K) ep0, [9K, 16K) the OUT buffer.
struct Qh {
    uint32_t cfg, cur, next, info, page[5], rsv, setup[2];
    uint32_t pad[4];
};
struct Td {
    uint32_t next, info, page[5], rsv;
};
volatile uint8_t* g_mem;
uint64_t g_mem_phys;
volatile Qh* qh(int ep, bool in) { return (volatile Qh*)g_mem + ep * 2 + (in ? 1 : 0); }
volatile Td* td(int i) { return (volatile Td*)(g_mem + 2048) + i;  }   // 0 ep0, 1 IN, 2 OUT
constexpr uint32_t TX_OFF = 4096, EP0_OFF = 8192, RX_OFF = 9216, TX_MAX = 4096;
constexpr uint32_t RX_MAX = 6144;             // 12 high-speed packets
uint32_t bit(int ep, bool in) { return 1u << (ep + (in ? 16 : 0)); }

void prime(int ep, bool in, int t, uint32_t buf_off, uint32_t len) {
    auto d = td(t);
    uint64_t p = g_mem_phys + buf_off;
    d->next = 1;
    d->info = (len << 16) | TD_IOC | TD_ACTIVE;
    for (int i = 0; i < 5; i++) d->page[i] = (uint32_t)((p & ~0xFFFull) + 0x1000ull * i);
    d->page[0] = (uint32_t)p;
    auto q = qh(ep, in);
    q->next = (uint32_t)(g_mem_phys + 2048 + 32u * t);
    q->info = 0;
    dsb_sy();
    uw(PRIME, bit(ep, in));
}
bool busy(int t) { return td(t)->info & TD_ACTIVE; }
uint32_t left(int t) { return (td(t)->info >> 16) & 0x7FFF; }

bool g_configured, g_hs, g_host_seen;
uint8_t g_line[7] = {0x00, 0xC2, 0x01, 0x00, 0, 0, 8};   // 115200 8N1 (only remembered)
// The PC's DTR line (SET_CONTROL_LINE_STATE), which usbser raises when a program opens the port
// and drops when it closes it. While closed nothing is sent, and a reopening starts at the log's
// end, so the PC does not get what piled up in between (the first opening gets the boot log).
// A host that never touches DTR is treated as open.
bool g_port_closed, g_port_opened, g_port_event;

// ep0: wait for the transfer in descriptor 0; false when the host moved on (a new SETUP or a
// bus reset) or gave up.
bool ep0_wait() {
    for (int ms = 0; ms < 1000; ms++) {
        if (!busy(0)) return !(td(0)->info & TD_HALTED);
        if (ur(SETUPSTAT) & 1 || ur(USBSTS) & STS_URI) break;
        sched::sleep_ms(1);
    }
    uw(FLUSH, bit(0, false) | bit(0, true));
    return false;
}
void ep0_stall() { uw(EPCTRL(0), ur(EPCTRL(0)) | TXS | RXS); }
void ep0_status(bool in) { prime(0, in, 0, EP0_OFF, 0); ep0_wait(); }
void ep0_send(const uint8_t* p, uint32_t n, uint32_t want) {
    if (n > want) n = want;
    for (uint32_t i = 0; i < n; i++) g_mem[EP0_OFF + i] = p[i];
    prime(0, true, 0, EP0_OFF, n);
    if (ep0_wait()) ep0_status(false);
}

// Descriptors: one CDC-ACM function behind an interface association (Windows binds usbser.sys
// to it). pid.codes' test IDs; no serial number string.
const uint8_t k_dev[18] = {18, 1, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 0x09, 0x12, 0x01, 0x00,
                           0x00, 0x01, 1, 2, 0, 1};
const uint8_t k_qual[10] = {10, 6, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 1, 0};
uint8_t g_cfg[75] = {
    9, 2, 75, 0, 2, 1, 0, 0x80, 250,             // configuration: 2 interfaces, 500 mA
    8, 11, 0, 2, 2, 2, 1, 0,                     // interface association: ACM
    9, 4, 0, 0, 1, 2, 2, 1, 0,                   // interface 0: communications, 1 endpoint
    5, 0x24, 0x00, 0x10, 0x01,                   // CDC header 1.10
    5, 0x24, 0x01, 0x00, 1,                      // call management: data on interface 1
    4, 0x24, 0x02, 0x02,                         // ACM: line coding and line state
    5, 0x24, 0x06, 0, 1,                         // union: 0 controls 1
    7, 5, 0x83, 3, 16, 0, 9,                     // EP3 IN interrupt (notifications, unused)
    9, 4, 1, 0, 2, 0x0A, 0, 0, 0,                // interface 1: data, 2 endpoints
    7, 5, 0x81, 2, 0, 2, 0,                      // EP1 IN bulk (the log)
    7, 5, 0x01, 2, 0, 2, 0,                      // EP1 OUT bulk
};
void string_desc(const char* s, uint32_t want) {
    uint8_t b[64];
    uint32_t n = 2;
    for (; *s && n < sizeof b; s++) { b[n++] = (uint8_t)*s; b[n++] = 0; }
    b[0] = (uint8_t)n;
    b[1] = 3;
    ep0_send(b, n, want);
}

void configure_eps() {
    uint32_t mps = g_hs ? 512 : 64;
    auto set = [](int ep, bool in, uint32_t cfg) {
        auto q = qh(ep, in);
        q->cfg = cfg;
        q->next = 1;
        q->info = 0;
    };
    set(1, true, (mps << 16) | CFG_ZLT);
    set(1, false, (mps << 16) | CFG_ZLT);
    set(3, true, (16u << 16) | CFG_ZLT);
    dsb_sy();
    uw(EPCTRL(1), TXE | TXR | TXT_BULK | RXE | RXR | RXT_BULK);
    uw(EPCTRL(3), TXE | TXR | TXT_INT | RXT_BULK);
}

void setup() {
    uint32_t s0, s1;
    do {                                         // the setup tripwire (USBCMD.SUTW)
        uw(USBCMD, ur(USBCMD) | (1u << 13));
        s0 = qh(0, false)->setup[0];
        s1 = qh(0, false)->setup[1];
    } while (!(ur(USBCMD) & (1u << 13)));
    uw(USBCMD, ur(USBCMD) & ~(1u << 13));
    uw(SETUPSTAT, 1);
    while (ur(SETUPSTAT) & 1) {}
    g_hs = ((ur(PORTSC) >> 26) & 3) == 2;
    uint8_t type = s0 & 0xFF, req = (s0 >> 8) & 0xFF;
    uint16_t value = s0 >> 16, length = s1 >> 16;
    if (type == 0x80 && req == 6) {              // GET_DESCRIPTOR
        uint8_t dt = value >> 8, idx = value & 0xFF;
        if (dt == 1) return ep0_send(k_dev, 18, length);
        if (dt == 6) return ep0_send(k_qual, 10, length);
        if (dt == 2 || dt == 7) {
            uint16_t mps = dt == 2 ? (g_hs ? 512 : 64) : (g_hs ? 64 : 512);
            g_cfg[1] = dt;
            g_cfg[65] = g_cfg[72] = mps & 0xFF;
            g_cfg[66] = g_cfg[73] = mps >> 8;
            return ep0_send(g_cfg, sizeof g_cfg, length);
        }
        if (dt == 3 && idx == 0) { const uint8_t l[4] = {4, 3, 0x09, 0x04}; return ep0_send(l, 4, length); }
        if (dt == 3 && idx == 1) return string_desc("MOS", length);
        if (dt == 3 && idx == 2) return string_desc("MOS kernel log (Xperia TX)", length);
        return ep0_stall();
    }
    if (type == 0x00 && req == 5) {              // SET_ADDRESS, applied after the status stage
        uw(DEVICEADDR, ((uint32_t)value << 25) | (1u << 24));
        return ep0_status(true);
    }
    if (type == 0x00 && req == 9) {              // SET_CONFIGURATION
        if (value == 1) configure_eps();
        g_configured = value == 1;
        ep0_status(true);
        if (g_configured) LOG("usb", "configured by the host (%s speed)", g_hs ? "high" : "full");
        return;
    }
    if (type == 0x80 && req == 8) { uint8_t c = g_configured; return ep0_send(&c, 1, length); }
    if (type == 0x80 && req == 0) { const uint8_t st[2] = {0, 0}; return ep0_send(st, 2, length); }
    if ((type == 0x81 || type == 0x82) && req == 0) { const uint8_t st[2] = {0, 0}; return ep0_send(st, 2, length); }
    if (type == 0x81 && req == 10) { const uint8_t a = 0; return ep0_send(&a, 1, length); }
    if ((type == 0x01 && req == 11) || (type == 0x02 && (req == 1 || req == 3)))
        return ep0_status(true);                 // SET_INTERFACE 0, CLEAR/SET_FEATURE
    if (type == 0x21 && req == 0x20) {           // CDC SET_LINE_CODING: 7 bytes in
        prime(0, false, 0, EP0_OFF, 7);
        if (!ep0_wait()) return;
        for (int i = 0; i < 7; i++) g_line[i] = g_mem[EP0_OFF + i];
        return ep0_status(true);
    }
    if (type == 0xA1 && req == 0x21) return ep0_send(g_line, 7, length);   // GET_LINE_CODING
    if (type == 0x21 && req == 0x22) {           // CDC SET_CONTROL_LINE_STATE: bit 0 DTR
        bool closed = !(value & 1);
        if (closed != g_port_closed) { g_port_closed = closed; g_port_event = true; }
        return ep0_status(true);
    }
    if (type == 0x21 && req == 0x23) return ep0_status(true);   // SEND_BREAK
    LOG("usb", "unhandled request %x/%x value %x", type, req, value);
    ep0_stall();
}

void bus_reset() {
    g_host_seen = true;
    uw(SETUPSTAT, ur(SETUPSTAT));
    uw(COMPLETE, ur(COMPLETE));
    for (int t = 0; t < 1000 && ur(PRIME); t++) sched::sleep_ms(1);
    uw(FLUSH, 0xFFFFFFFF);
    for (int i = 0; i < 3; i++) td(i)->info = 0;
    g_configured = false;
    g_port_closed = g_port_event = false;
}

// A screenshot over the serial port. The PC sends k_shot_req (an escape sequence nobody types)
// as one write; MOS answers, with the log paused, "\r\nMOS-SCREENSHOT W H\r\n" and then chunks:
// a 16-bit little-endian length and that many bytes, ending with a 0 length and the CRC-32 of
// the chunks' bytes (little-endian). The bytes are the pixels, left to right and top to bottom,
// run-length coded: a byte c < 128 is followed by c + 1 pixels, c >= 128 by one pixel repeated
// c - 125 times; a pixel is R, G, B. The framebuffer is read as it is sent, so something moving
// on the screen may tear.
const char k_shot_req[] = "\x1b[mos:screenshot]";
bool command(const char* cmd);
struct Shot {
    bool active, header_sent, done;
    uint32_t w, h, pitch, crc;
    uint64_t pos;               // the next pixel
    const uint32_t* fb;
} g_shot;

uint32_t g_crc_table[256];
uint32_t crc32(uint32_t c, const uint8_t* p, uint32_t n) {
    if (!g_crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            g_crc_table[i] = v;
        }
    c = ~c;
    while (n--) c = g_crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}

void shot_start() {
    if (!dev::display::present()) { LOG("usb", "screenshot: no display"); return; }
    auto& m = dev::display::mode();
    g_shot = {};
    g_shot.active = true;
    g_shot.w = m.width;
    g_shot.h = m.height;
    g_shot.pitch = m.pitch / 4;
    g_shot.fb = m.kernel;
}

uint32_t shot_px(uint64_t i) {
    return g_shot.fb[(i / g_shot.w) * g_shot.pitch + i % g_shot.w] & 0xFFFFFF;
}

// The next piece of the answer into out; its length. It is built in normal memory and copied
// to the transmit buffer a byte at a time: g_mem is device memory, where ARMv7 faults on the
// unaligned accesses that the compiler or ksnprintf may make.
uint8_t g_shot_buf[TX_MAX];
uint32_t shot_fill() {
    uint8_t* out = g_shot_buf;
    if (!g_shot.header_sent) {
        g_shot.header_sent = true;
        return (uint32_t)kern::ksnprintf((char*)out, 64, "\r\nMOS-SCREENSHOT %u %u\r\n", g_shot.w, g_shot.h);
    }
    uint64_t n = (uint64_t)g_shot.w * g_shot.h;
    if (g_shot.pos >= n) {
        uint32_t c = g_shot.crc;
        out[0] = out[1] = 0;
        out[2] = (uint8_t)c; out[3] = (uint8_t)(c >> 8); out[4] = (uint8_t)(c >> 16); out[5] = (uint8_t)(c >> 24);
        g_shot.active = false;
        return 6;
    }
    uint32_t o = 2;
    while (g_shot.pos < n && o + 1 + 128 * 3 <= TX_MAX) {
        uint64_t i = g_shot.pos;
        uint32_t p = shot_px(i), run = 1;
        while (i + run < n && run < 130 && shot_px(i + run) == p) run++;
        if (run >= 3) {
            out[o++] = (uint8_t)(run + 125);
            out[o++] = (uint8_t)(p >> 16); out[o++] = (uint8_t)(p >> 8); out[o++] = (uint8_t)p;
            g_shot.pos += run;
            continue;
        }
        uint32_t lit = 0;                    // pixels as they are, up to the next run of 3
        while (i + lit < n && lit < 128) {
            uint32_t q = shot_px(i + lit);
            if (i + lit + 2 < n && shot_px(i + lit + 1) == q && shot_px(i + lit + 2) == q) break;
            lit++;
        }
        out[o++] = (uint8_t)(lit - 1);
        for (uint32_t k = 0; k < lit; k++) {
            uint32_t q = shot_px(i + k);
            out[o++] = (uint8_t)(q >> 16); out[o++] = (uint8_t)(q >> 8); out[o++] = (uint8_t)q;
        }
        g_shot.pos += lit;
    }
    out[0] = (uint8_t)(o - 2);
    out[1] = (uint8_t)((o - 2) >> 8);
    g_shot.crc = crc32(g_shot.crc, out + 2, o - 2);
    return o;
}

// Files to and from the PC (tools/mos-file.ps1), asked for as one write like the screenshot:
// "\x1b[mos:get PATH]" is answered with "\r\nMOS-FILE SIZE\r\n" and then the file's bytes in
// chunks as the screenshot's (a 16-bit little-endian length and that many bytes, then a 0
// length and the CRC-32 of the bytes). "\x1b[mos:put SIZE PATH]" creates or empties PATH and is
// answered with "\r\nMOS-PUT-READY\r\n"; the PC then sends SIZE bytes, which go into the file
// (not the console), and MOS answers "\r\nMOS-PUT-DONE SIZE CRC\r\n" (the CRC-32 in hex) once
// they are written. A failure is answered with "\r\nMOS-FILE-ERR E\r\n" (E a MOS error number).
// The log pauses while a file goes out. The transfer runs as the kernel (root); the phone's
// eMMC stays read-only.
struct Xfer {
    int mode;                   // 0 none, 1 get, 2 put
    fs::File* f;
    uint64_t size, done;
    uint32_t crc;
    int err;                    // put: the first write error (the rest of the data is drained)
    bool header_sent;
    char path[256];
} g_x;
char g_reply[96];               // an answer line waiting to go out
uint32_t g_reply_len;

void reply(const char* fmt, long long a, unsigned b = 0) {
    g_reply_len = (uint32_t)kern::ksnprintf(g_reply, sizeof g_reply, fmt, a, b);
}

void xfer_end(bool failed) {
    if (g_x.f) fs::file_unref(g_x.f);
    if (failed && g_x.mode == 2) fs::unlink(g_x.path);   // no half files
    if (failed) LOG("usb", "file transfer of %s broken off", g_x.path);
    g_x.mode = 0;
    g_x.f = nullptr;
}

void xfer_start(bool put, uint64_t size, const char* path) {
    if (g_x.mode) xfer_end(true);
    g_x = {};
    uint32_t i = 0;
    for (; path[i] && i + 1 < sizeof g_x.path; i++) g_x.path[i] = path[i];
    g_x.path[i] = 0;
    int r;
    if (put) {
        r = fs::open(g_x.path, MOS_O_WRONLY | MOS_O_CREAT | MOS_O_TRUNC, 0644, &g_x.f);
    } else {
        mos_stat st;
        r = fs::stat(g_x.path, &st);
        if (!r && st.type != MOS_FT_FILE) r = -MOS_EISDIR;
        if (!r) r = fs::open(g_x.path, MOS_O_RDONLY, 0, &g_x.f);
        size = r ? 0 : st.size;
    }
    if (r) { reply("\r\nMOS-FILE-ERR %lld\r\n", -r); g_x.f = nullptr; return; }
    g_x.mode = put ? 2 : 1;
    g_x.size = size;
    LOG("usb", "%s %s (%llu bytes)", put ? "receiving" : "sending", g_x.path, (unsigned long long)size);
    if (!put) return;
    if (size) { reply("\r\nMOS-PUT-READY\r\n", 0); return; }
    xfer_end(false);                            // nothing to wait for: both answers at once
    reply("\r\nMOS-PUT-READY\r\nMOS-PUT-DONE %lld %x\r\n", 0, 0);
}

void put_data(const uint8_t* p, uint32_t n) {   // bytes of a put, from normal memory
    if (n > g_x.size - g_x.done) n = (uint32_t)(g_x.size - g_x.done);
    if (!g_x.err) {
        int64_t w = g_x.f->ops->write(g_x.f, p, n);
        if (w != (int64_t)n) g_x.err = w < 0 ? (int)-w : MOS_EIO;
    }
    g_x.crc = crc32(g_x.crc, p, n);
    g_x.done += n;
    if (g_x.done < g_x.size) return;
    int err = g_x.err;
    xfer_end(err != 0);
    if (err) reply("\r\nMOS-FILE-ERR %lld\r\n", err);
    else reply("\r\nMOS-PUT-DONE %lld %x\r\n", (long long)g_x.size, g_x.crc);
}

uint32_t get_fill() {                           // the next piece of a get, into g_shot_buf
    uint8_t* out = g_shot_buf;
    if (!g_x.header_sent) {
        g_x.header_sent = true;
        return (uint32_t)kern::ksnprintf((char*)out, 64, "\r\nMOS-FILE %llu\r\n", (unsigned long long)g_x.size);
    }
    int64_t r = g_x.done < g_x.size ? g_x.f->ops->read(g_x.f, out + 2, TX_MAX - 2) : 0;
    if (r <= 0) {                               // the end (or a read error: the PC sees it short)
        uint32_t c = g_x.crc;
        out[0] = out[1] = 0;
        out[2] = (uint8_t)c; out[3] = (uint8_t)(c >> 8); out[4] = (uint8_t)(c >> 16); out[5] = (uint8_t)(c >> 24);
        if (r < 0) LOG("usb", "reading %s failed (%d)", g_x.path, (int)r);
        xfer_end(false);
        return 6;
    }
    out[0] = (uint8_t)r;
    out[1] = (uint8_t)(r >> 8);
    g_x.crc = crc32(g_x.crc, out + 2, (uint32_t)r);
    g_x.done += (uint64_t)r;
    return (uint32_t)r + 2;
}

uint64_t g_log_pos, g_tx_start;
bool g_tx, g_rx;
void tx_flush() {                              // take back what the PC has not read
    uw(FLUSH, bit(1, true));
    for (int t = 0; t < 100 && (ur(FLUSH) & bit(1, true)); t++) sched::sleep_ms(1);
    td(1)->info = 0;
    g_tx = false;
}

void pump() {
    if (g_tx && !busy(1)) g_tx = false;
    if (g_port_event) {
        g_port_event = false;
        if (g_port_closed) {
            if (g_tx) tx_flush();
            g_shot.active = false;
            if (g_x.mode) xfer_end(true);
            g_reply_len = 0;
        } else {
            if (g_port_opened) kern::log_read(~0ull, nullptr, 0, &g_log_pos);   // the log's end
            g_port_opened = true;
        }
    }
    if (g_port_closed) {                       // nobody reads: keep only the OUT side going
        if (!g_rx) { prime(1, false, 2, RX_OFF, RX_MAX); g_rx = true; }
        return;
    }
    if (g_tx && g_x.mode == 1 && kern::uptime_ms() - g_tx_start > 3000) {
        tx_flush();
        xfer_end(true);
    }
    if (g_tx && g_shot.active && kern::uptime_ms() - g_tx_start > 3000) {
        // The PC stopped reading (the script was stopped): drop the screenshot, so the log and
        // the console carry on.
        tx_flush();
        g_shot.active = false;
        LOG("usb", "screenshot: the PC stopped reading; dropped");
    }
    if (!g_tx && g_reply_len) {
        for (uint32_t i = 0; i < g_reply_len; i++) g_mem[TX_OFF + i] = (uint8_t)g_reply[i];
        prime(1, true, 1, TX_OFF, g_reply_len);
        g_reply_len = 0;
        g_tx = true;
        g_tx_start = kern::uptime_ms();
    }
    if (!g_tx && (g_shot.active || g_x.mode == 1)) {
        uint32_t n = g_shot.active ? shot_fill() : get_fill();
        for (uint32_t i = 0; i < n; i++) g_mem[TX_OFF + i] = g_shot_buf[i];
        prime(1, true, 1, TX_OFF, n);
        g_tx = true;
        g_tx_start = kern::uptime_ms();
    }
    if (!g_tx) {
        char src[TX_MAX / 2];
        uint64_t next;
        uint64_t n = kern::log_read(g_log_pos, src, sizeof src, &next);
        if (n) {
            uint32_t o = 0;
            for (uint64_t i = 0; i < n; i++) {   // the terminal wants CR LF
                if (src[i] == '\n') g_mem[TX_OFF + o++] = '\r';
                g_mem[TX_OFF + o++] = (uint8_t)src[i];
            }
            g_log_pos = next;
            prime(1, true, 1, TX_OFF, o);
            g_tx = true;
        }
    }
    if (g_rx && !busy(2) && g_x.mode == 2) {    // a put's data: into the file
        g_rx = false;
        uint32_t n = RX_MAX - left(2);
        static uint8_t buf[RX_MAX];
        for (uint32_t i = 0; i < n; i++) buf[i] = g_mem[RX_OFF + i];
        if (n) put_data(buf, n);
    }
    if (g_rx && !busy(2)) {
        g_rx = false;
        uint32_t n = RX_MAX - left(2);
        if (n > 7 && n < 320 && g_mem[RX_OFF] == 0x1b && g_mem[RX_OFF + n - 1] == ']') {
            char cmd[320];
            for (uint32_t i = 0; i < n; i++) cmd[i] = (char)g_mem[RX_OFF + i];   // bytes: device memory
            cmd[n - 1] = 0;
            if (command(cmd)) n = 0;
        }
        for (uint32_t i = 0; i < n; i++)       // typed into the console (not the desktop)
            dev::console::input_char((char)g_mem[RX_OFF + i]);
    }
    if (!g_rx) { prime(1, false, 2, RX_OFF, RX_MAX); g_rx = true; }
}

// Taps and keys from the PC (tools/mos-input.ps1), each one write like the screenshot request:
// "\x1b[mos:t D X Y]" puts a finger down (D 1) or lifts it (D 0) at screen pixel X, Y, and
// "\x1b[mos:k CODE CH D]" presses (D 1) or releases (D 0) key CODE (MOS_KEY_* or ASCII) that
// types CH, and "\x1b[mos:p X Y B]" puts the pointer at X, Y with buttons B (bit 0 the left one).
// Numbers are decimal.
bool parse_ints(const char* s, uint32_t* v, int n) {
    for (int i = 0; i < n; i++) {
        while (*s == ' ') s++;
        if (*s < '0' || *s > '9') return false;
        v[i] = 0;
        while (*s >= '0' && *s <= '9') v[i] = v[i] * 10 + (uint32_t)(*s++ - '0');
    }
    return true;
}

bool command(const char* cmd) {                 // cmd: the write without its closing ']'
    const char* k = k_shot_req;
    const char* c = cmd;
    while (*k && *k != ']' && *c == *k) { k++; c++; }
    if (*k == ']' && !*c) {
        LOG("usb", "screenshot requested");
        if (!g_shot.active) shot_start();
        return true;
    }
    if (cmd[1] != '[' || cmd[2] != 'm' || cmd[3] != 'o' || cmd[4] != 's' || cmd[5] != ':') return false;
    uint32_t v[3];
    if (cmd[6] == 't' && parse_ints(cmd + 7, v, 3)) { touch_inject(v[0] != 0, v[1], v[2]); return true; }
    if (cmd[6] == 'k' && parse_ints(cmd + 7, v, 3)) { input::key(v[0], v[1], v[2] != 0); return true; }
    if (cmd[6] == 'p' && parse_ints(cmd + 7, v, 3)) { arch::lt29i_pointer(v[0], v[1], v[2]); return true; }
    if (!__builtin_strncmp(cmd + 6, "get ", 4) && cmd[10]) { xfer_start(false, 0, cmd + 10); return true; }
    if (!__builtin_strncmp(cmd + 6, "put ", 4)) {
        const char* q = cmd + 10;
        uint64_t size = 0;
        if (*q < '0' || *q > '9') return false;
        while (*q >= '0' && *q <= '9') size = size * 10 + (uint64_t)(*q++ - '0');
        if (*q++ != ' ' || !*q) return false;
        xfer_start(true, size, q);
        return true;
    }
    return false;
}

void usb_thread(void*) {
    for (;;) {
        uint32_t sts = ur(USBSTS);
        if (sts & (STS_URI | STS_PCI)) uw(USBSTS, sts & (STS_URI | STS_PCI));
        if (sts & STS_URI) { bus_reset(); g_tx = g_rx = false; }
        uw(COMPLETE, ur(COMPLETE));
        if (ur(SETUPSTAT) & 1) setup();
        if (g_configured) pump();
        if ((g_shot.active || g_x.mode) && g_configured) sched::sleep_ms(1); else sched::sleep_ms(g_configured ? 5 : 1);
    }
}

} // namespace

bool usb_configured() { return g_configured; }
bool usb_host_seen() { return g_host_seen; }

void lt29i_usb() {
    auto gcc = (volatile uint8_t*)mm::map_mmio(GCC_PHYS, 0x4000);
    uint32_t hclk = mmio_read32(gcc + 0x2900), md = mmio_read32(gcc + 0x2908),
             ns = mmio_read32(gcc + 0x290C);
    LOG("usb", "clocks left by the boot loader: hclk %x md %x ns %x", hclk, md, ns);
    if (!(hclk & (1u << 4)) || !(ns & (1u << 9))) {
        // usb_hs1_xcvr_clk 60 MHz (pll8 384 MHz x 5/32, as Linux's clock-8960.c) and the bus clock
        mmio_write32(gcc + 0x290C, ns & ~((1u << 9) | (1u << 11)));
        mmio_write32(gcc + 0x2908, 0x000500DF);
        mmio_write32(gcc + 0x290C, 0x00E40043);
        mmio_write32(gcc + 0x290C, 0x00E40043 | (1u << 8));
        mmio_write32(gcc + 0x290C, 0x00E40043 | (1u << 8) | (1u << 11));
        mmio_write32(gcc + 0x290C, 0x00E40043 | (1u << 8) | (1u << 11) | (1u << 9));
        mmio_write32(gcc + 0x2900, hclk | (1u << 4));
        udelay(1000);
        LOG("usb", "clocks set: hclk %x ns %x", mmio_read32(gcc + 0x2900), mmio_read32(gcc + 0x290C));
    }
    g_usb = (volatile uint8_t*)mm::map_mmio(USB_PHYS, 0x1000);
    LOG("usb", "id %x, cmd %x sts %x portsc %x otgsc %x mode %x", ur(0), ur(USBCMD), ur(USBSTS),
        ur(PORTSC), ur(OTGSC), ur(USBMODE));

    g_mem_phys = mm::alloc_pages(4);
    if (!g_mem_phys) { LOG("usb", "no memory"); return; }
    auto dm = mm::phys_to_virt<uint8_t>(g_mem_phys);   // flush the direct map's lines out
    for (uint32_t o = 0; o < 16384; o += 32) asm volatile("mcr p15, 0, %0, c7, c14, 1" ::"r"(dm + o));
    dsb_sy();
    g_mem = (volatile uint8_t*)mm::map_mmio(g_mem_phys, 16384);

    uw(USBCMD, ur(USBCMD) & ~1u);                // detach: the host sees the boot loader leave
    sched::sleep_ms(20);
    uw(USBCMD, 0x00080002);                      // reset the core
    for (int t = 0; t < 100 && (ur(USBCMD) & 2); t++) sched::sleep_ms(1);
    uw(PORTSC, 0x80000000);                      // the ULPI PHY
    uw(SBUSCFG, 0);
    uw(AHBMODE, 0x08);
    uw(USBMODE, 0x02);                           // device mode, setup lockout
    uw(USBINTR, 0);                              // polled
    qh(0, false)->cfg = (64u << 16) | CFG_IOS | CFG_ZLT;
    qh(0, true)->cfg = (64u << 16) | CFG_ZLT;
    qh(0, false)->next = 1;
    qh(0, true)->next = 1;
    dsb_sy();
    uw(EPLISTADDR, (uint32_t)g_mem_phys);
    uw(FLUSH, 0xFFFFFFFF);
    uw(USBCMD, ur(USBCMD) | 0x00080001);         // run: the D+ pull-up
    LOG("usb", "running: portsc %x otgsc %x", ur(PORTSC), ur(OTGSC));
    sched::start(sched::create_kernel_thread("lt29i-usb", usb_thread, nullptr));
}
