// USB mass storage: Bulk-Only Transport (USB MSC BOT 1.0) carrying SCSI commands (SPC/SBC:
// INQUIRY, TEST UNIT READY, REQUEST SENSE, READ CAPACITY, READ/WRITE 10/16). Written from the
// specifications; no Linux code. Each logical unit 0 with 512-byte blocks becomes a block
// device usbN, so USB sticks and disks carry MOSFS root file systems like any other disk.
#include "drivers/usb/core.h"
#include "drivers/block.h"
#include "sched/sync.h"
#include "sched/sched.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace usb {

static constexpr int MAX_MSC = 8;   // devices since boot: block device names are not reused
static constexpr uint32_t MAX_SECTORS = 128;   // 64 KiB per SCSI command (one bulk transfer)
static constexpr uint32_t DATA_TIMEOUT = 10000, CSW_TIMEOUT = 10000;

struct Msc {
    Device* dev;
    Pipe* in;
    Pipe* out;
    uint8_t iface;
    uint32_t tag;
    uint64_t blocks;
    uint32_t block_size;
    uint64_t commands, errors;
    bool gone;             // unplugged: every request fails
    sched::Mutex lock;
    dev::BlockDevice bd;
};

static Msc* g_msc[MAX_MSC];
static int g_nmsc;

static int ctrl(Device* d, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len) {
    uint8_t s[8] = {type, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8),
                    (uint8_t)len, (uint8_t)(len >> 8)};
    return d->hc->control(d->hc, d, s, data, len);
}

static void clear_halt(Msc* m, Pipe* p) {
    ctrl(m->dev, 0x02, 1, 0, m->dev->hc->pipe_endpoint(p), nullptr, 0); // CLEAR_FEATURE(ENDPOINT_HALT)
}

// BOT reset recovery (section 5.3.4): mass storage reset, then clear both endpoint halts.
static void reset_recovery(Msc* m) {
    ctrl(m->dev, 0x21, 0xFF, 0, m->iface, nullptr, 0);
    clear_halt(m, m->in);
    clear_halt(m, m->out);
}

// One command: CBW, optional data phase, CSW. Returns 0 (passed), 1 (failed: check sense),
// -1 (transport error; the device has been reset).
static int bot(Msc* m, const uint8_t* cdb, uint8_t cdb_len, void* data, uint32_t len, bool in) {
    Hcd* hc = m->dev->hc;
    m->commands++;
    uint8_t cbw[31] = {};
    uint32_t tag = ++m->tag;
    cbw[0] = 'U'; cbw[1] = 'S'; cbw[2] = 'B'; cbw[3] = 'C';
    memcpy(cbw + 4, &tag, 4);
    memcpy(cbw + 8, &len, 4);
    cbw[12] = in ? 0x80 : 0;
    cbw[13] = 0; // LUN 0
    cbw[14] = cdb_len;
    memcpy(cbw + 15, cdb, cdb_len);
    int r = hc->bulk(hc, m->out, cbw, 31, DATA_TIMEOUT);
    if (r != 31) {
        if (r == -2) clear_halt(m, m->out);
        reset_recovery(m);
        m->errors++;
        return -1;
    }
    if (len) {
        r = hc->bulk(hc, in ? m->in : m->out, data, len, DATA_TIMEOUT);
        if (r == -2) clear_halt(m, in ? m->in : m->out); // the CSW still follows
        else if (r < 0) {
            reset_recovery(m);
            m->errors++;
            return -1;
        }
    }
    uint8_t csw[13];
    r = hc->bulk(hc, m->in, csw, 13, CSW_TIMEOUT);
    if (r == -2) { // stalled before the CSW: clear and read it again
        clear_halt(m, m->in);
        r = hc->bulk(hc, m->in, csw, 13, CSW_TIMEOUT);
    }
    uint32_t sig, ctag;
    memcpy(&sig, csw, 4);
    memcpy(&ctag, csw + 4, 4);
    if (r != 13 || sig != 0x53425355u || ctag != tag || csw[12] > 1) { // invalid CSW or phase error
        reset_recovery(m);
        m->errors++;
        return -1;
    }
    return csw[12];
}

static void request_sense(Msc* m, uint8_t* key, uint8_t* asc) {
    uint8_t cdb[6] = {0x03, 0, 0, 0, 18, 0};
    uint8_t s[18] = {};
    *key = *asc = 0;
    if (bot(m, cdb, 6, s, 18, true) == 0) {
        *key = s[2] & 0x0F;
        *asc = s[12];
    }
}

static int rw(Msc* m, uint64_t lba, uint32_t count, void* buf, bool write) {
    uint8_t cdb[16] = {};
    uint8_t n;
    if (lba + count > 0xFFFFFFFFull) {
        cdb[0] = write ? 0x8A : 0x88; // READ/WRITE (16)
        for (int i = 0; i < 8; i++) cdb[2 + i] = (uint8_t)(lba >> (56 - 8 * i));
        cdb[10] = (uint8_t)(count >> 24);
        cdb[11] = (uint8_t)(count >> 16);
        cdb[12] = (uint8_t)(count >> 8);
        cdb[13] = (uint8_t)count;
        n = 16;
    } else {
        cdb[0] = write ? 0x2A : 0x28; // READ/WRITE (10)
        cdb[2] = (uint8_t)(lba >> 24);
        cdb[3] = (uint8_t)(lba >> 16);
        cdb[4] = (uint8_t)(lba >> 8);
        cdb[5] = (uint8_t)lba;
        cdb[7] = (uint8_t)(count >> 8);
        cdb[8] = (uint8_t)count;
        n = 10;
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        int r = bot(m, cdb, n, buf, count * 512, !write);
        if (r == 0) return 0;
        if (r == 1) {
            uint8_t key, asc;
            request_sense(m, &key, &asc);
            LOG("usb", "%s: %s at %lu failed: sense key %u asc %#x", m->bd.name, write ? "write" : "read", lba, key, asc);
            if (key != 6 && key != 2) return -MOS_EIO; // retry only unit attention / not ready
        }
        sched::sleep_ms(50);
    }
    return -MOS_EIO;
}

static int msc_read(dev::BlockDevice* bd, uint64_t lba, uint32_t count, void* buf) {
    Msc* m = (Msc*)bd->priv;
    sched::MutexGuard g(m->lock);
    if (m->gone) return -MOS_EIO;
    while (count) {
        uint32_t n = count < MAX_SECTORS ? count : MAX_SECTORS;
        int r = rw(m, lba, n, buf, false);
        if (r) return r;
        lba += n;
        count -= n;
        buf = (uint8_t*)buf + n * 512;
    }
    return 0;
}

static int msc_write(dev::BlockDevice* bd, uint64_t lba, uint32_t count, const void* buf) {
    Msc* m = (Msc*)bd->priv;
    sched::MutexGuard g(m->lock);
    if (m->gone) return -MOS_EIO;
    while (count) {
        uint32_t n = count < MAX_SECTORS ? count : MAX_SECTORS;
        int r = rw(m, lba, n, (void*)buf, true);
        if (r) return r;
        lba += n;
        count -= n;
        buf = (const uint8_t*)buf + n * 512;
    }
    return 0;
}

static bool scsi_init(Msc* m) {
    uint8_t inq[36] = {};
    uint8_t cdb_inq[6] = {0x12, 0, 0, 0, 36, 0};
    if (bot(m, cdb_inq, 6, inq, 36, true) != 0) {
        LOG("usb", "msc: INQUIRY failed");
        return false;
    }
    char vendor[9], product[17];
    memcpy(vendor, inq + 8, 8);
    memcpy(product, inq + 16, 16);
    vendor[8] = product[16] = 0;
    for (int i = 7; i >= 0 && vendor[i] == ' '; i--) vendor[i] = 0;
    for (int i = 15; i >= 0 && product[i] == ' '; i--) product[i] = 0;
    if ((inq[0] & 0x1F) != 0) {
        LOG("usb", "msc: '%s %s' is not a direct-access device (type %u)", vendor, product, inq[0] & 0x1F);
        return false;
    }
    // Wait for the medium (card readers, sticks after reset report "not ready"/"unit attention").
    bool ready = false;
    for (int i = 0; i < 50 && !ready; i++) {
        uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
        int r = bot(m, tur, 6, nullptr, 0, false);
        if (r == 0) ready = true;
        else {
            uint8_t key, asc;
            if (r == 1) request_sense(m, &key, &asc);
            sched::sleep_ms(100);
        }
    }
    if (!ready) {
        LOG("usb", "msc: '%s %s': no medium", vendor, product);
        return false;
    }
    uint8_t cap[32] = {};
    uint8_t rc10[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    if (bot(m, rc10, 10, cap, 8, true) != 0) {
        LOG("usb", "msc: READ CAPACITY failed");
        return false;
    }
    uint64_t last = (uint32_t)(cap[0] << 24 | cap[1] << 16 | cap[2] << 8 | cap[3]);
    uint32_t bs = (uint32_t)(cap[4] << 24 | cap[5] << 16 | cap[6] << 8 | cap[7]);
    if (last == 0xFFFFFFFFull) { // larger than 2 TiB: READ CAPACITY (16)
        uint8_t rc16[16] = {0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0};
        if (bot(m, rc16, 16, cap, 32, true) != 0) return false;
        last = 0;
        for (int i = 0; i < 8; i++) last = last << 8 | cap[i];
        bs = (uint32_t)(cap[8] << 24 | cap[9] << 16 | cap[10] << 8 | cap[11]);
    }
    m->blocks = last + 1;
    m->block_size = bs;
    LOG("usb", "msc: '%s %s', %lu blocks of %u bytes (%lu MiB)", vendor, product, m->blocks, bs,
        m->blocks * bs >> 20);
    if (bs != 512) {
        LOG("usb", "msc: only 512-byte blocks are supported");
        return false;
    }
    return true;
}

bool msc_probe(Device* d, const uint8_t* cfg, int len) {
    Hcd* hc = d->hc;
    int iface = -1, alt = 0;
    bool mine = false;
    uint8_t ep_in = 0, ep_out = 0, burst_in = 0, burst_out = 0;
    uint16_t mp_in = 0, mp_out = 0;
    uint8_t* last_burst = nullptr;
    for (int o = 0; o + 1 < len && cfg[o]; o += cfg[o]) {
        const uint8_t* x = cfg + o;
        if (x[1] == 4) { // interface: bulk-only SCSI in its default alternate setting
            alt = x[3];
            bool bot_scsi = x[5] == 8 && x[6] == 6 && x[7] == 0x50 && alt == 0;
            if (bot_scsi && iface < 0) iface = x[2];
            mine = bot_scsi && x[2] == iface;
            last_burst = nullptr;
        } else if (x[1] == 5 && mine && (x[3] & 3) == 2) { // bulk endpoint
            uint16_t mp = (uint16_t)(x[4] | x[5] << 8);
            if (x[2] & 0x80) { ep_in = x[2]; mp_in = mp; last_burst = &burst_in; }
            else { ep_out = x[2]; mp_out = mp; last_burst = &burst_out; }
        } else if (x[1] == 0x30 && mine && last_burst) { // SuperSpeed endpoint companion
            *last_burst = x[2];
            last_burst = nullptr;
        }
    }
    if (iface < 0) return false;
    if (!ep_in || !ep_out) {
        LOG("usb", "%s: mass storage interface without bulk endpoints", hc->name);
        return true;
    }
    if (!hc->open_bulk || !hc->bulk) {
        LOG("usb", "%s: mass storage needs bulk transfers (EHCI, xHCI or DWC2)", hc->name);
        return true;
    }
    if (g_nmsc >= MAX_MSC) return true;
    auto* m = (Msc*)mm::kcalloc(1, sizeof(Msc));
    if (!m) return true;
    m->dev = d;
    m->iface = (uint8_t)iface;
    m->in = hc->open_bulk(hc, d, ep_in, mp_in, burst_in);
    m->out = hc->open_bulk(hc, d, ep_out, mp_out, burst_out);
    if (!m->in || !m->out) {
        LOG("usb", "%s: cannot open the mass storage endpoints", hc->name);
        return true;
    }
    if (!scsi_init(m)) return true;
    kern::ksnprintf(m->bd.name, sizeof m->bd.name, "usb%d", g_nmsc);
    m->bd.sectors = m->blocks;
    m->bd.read = msc_read;
    m->bd.write = msc_write;
    m->bd.priv = m;
    g_msc[g_nmsc++] = m;
    dev::block_register(&m->bd);
    return true;
}

void msc_detach(Device* d) {
    for (int i = 0; i < g_nmsc; i++) {
        Msc* m = g_msc[i];
        if (m->dev != d) continue;
        sched::MutexGuard g(m->lock); // waits for a request in flight
        m->gone = true;
        m->dev = nullptr;
        LOG("usb", "%s: removed; its I/O fails from now on", m->bd.name);
    }
}

int msc_count() { return g_nmsc; }

bool msc_stats(int i, uint64_t* commands, uint64_t* errors) {
    if (i < 0 || i >= g_nmsc) return false;
    *commands = g_msc[i]->commands;
    *errors = g_msc[i]->errors;
    return true;
}

} // namespace usb
