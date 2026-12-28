// AHCI (SATA) host controller driver — written from the Serial ATA AHCI 1.3.1 specification
// and the ATA/ATAPI-8 command set; no Linux code.
//   - every implemented port with an attached SATA disk becomes sda, sdb, ...
//   - up to MAX_SLOTS command slots per port in flight; with native command queuing
//     (HBA CAP.SNCQ and IDENTIFY word 76 bit 8) reads/writes are READ/WRITE FPDMA QUEUED,
//     otherwise READ/WRITE DMA EXT queued in the command list (executed in order)
//   - data goes straight to the caller's buffer (PRD entries from dev::dma_map); a slot's
//     64 KiB bounce buffer is the fallback for unmapped or odd-aligned buffers
//   - FLUSH CACHE EXT after writes, issued with every slot reserved (it is not queueable)
//   - completion: port interrupt (legacy INTx, shared) reaps CI/SACT, polling fallback;
//     a task-file error aborts every outstanding command and restarts the port
#include "drivers/block.h"
#include "drivers/pci.h"
#include "arch/arch.h"
#include "sched/sync.h"
#include "core/spinlock.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace dev {

// HBA registers
enum : uint32_t { HBA_CAP = 0x00, HBA_GHC = 0x04, HBA_IS = 0x08, HBA_PI = 0x0C, HBA_VS = 0x10 };
enum : uint32_t { GHC_HR = 1u << 0, GHC_IE = 1u << 1, GHC_AE = 1u << 31, CAP_SNCQ = 1u << 30 };
// Port registers (offset 0x100 + 0x80 * port)
enum : uint32_t {
    P_CLB = 0x00, P_CLBU = 0x04, P_FB = 0x08, P_FBU = 0x0C, P_IS = 0x10, P_IE = 0x14, P_CMD = 0x18,
    P_TFD = 0x20, P_SIG = 0x24, P_SSTS = 0x28, P_SCTL = 0x2C, P_SERR = 0x30, P_SACT = 0x34, P_CI = 0x38,
};
enum : uint32_t {
    CMD_ST = 1u << 0, CMD_SUD = 1u << 1, CMD_POD = 1u << 2, CMD_FRE = 1u << 4, CMD_FR = 1u << 14, CMD_CR = 1u << 15,
    IS_DHRS = 1u << 0, IS_TFES = 1u << 30,
    TFD_ERR = 1u << 0, TFD_DRQ = 1u << 3, TFD_BSY = 1u << 7,
};
constexpr uint32_t SIG_SATA = 0x00000101;
enum : uint8_t {
    ATA_IDENTIFY = 0xEC, ATA_READ_DMA_EXT = 0x25, ATA_WRITE_DMA_EXT = 0x35, ATA_FLUSH_EXT = 0xEA,
    ATA_READ_FPDMA = 0x60, ATA_WRITE_FPDMA = 0x61,
};

constexpr uint32_t CHUNK_SECTORS = 128;                               // 64 KiB per command
constexpr int MAX_PRDS = CHUNK_SECTORS * 512 / mm::PAGE_SIZE + 1;   // unaligned 64 KiB spans 17 pages
constexpr int MAX_SLOTS = 8;
constexpr uint32_t TABLE_STRIDE = 512;                                // command tables, 128-byte aligned

struct CmdHeader {          // 32 bytes, 32 per port (command list, 1 KiB aligned)
    uint16_t flags;         // CFL[4:0] (FIS dwords), A, W (bit 6), P, R, B, C, PMP
    uint16_t prdtl;         // PRD entries
    uint32_t prdbc;         // bytes transferred (written by the HBA)
    uint64_t ctba;          // command table, 128-byte aligned
    uint32_t reserved[4];
};
struct Prd {
    uint64_t dba;           // word aligned
    uint32_t reserved;
    uint32_t dbc;           // byte count - 1 (bit 0 must be 1 → even counts); bit 31: interrupt
};
struct CmdTable {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t reserved[48];
    Prd prdt[MAX_PRDS];
};
static_assert(sizeof(CmdTable) <= TABLE_STRIDE, "command table stride");

struct Slot {
    CmdTable* tbl;
    uint64_t tbl_phys;
    uint8_t* bounce;
    uint64_t bounce_phys;
    sched::Semaphore done{0};
    volatile bool complete;
    volatile int status;    // 0 or -MOS_EIO, valid once complete
    bool bounced, read;
    void* user_buf;
    uint32_t bytes;
};

struct AhciPort {
    volatile uint8_t* regs;
    int index;
    bool not_sata;          // probe: the port holds no SATA disk (ATAPI, port multiplier)
    uint64_t mem_phys;      // page 0: command list (1 KiB) + received FIS (256 B); page 1: tables
    uint8_t* mem;
    Slot slots[MAX_SLOTS];
    int nslots;
    kern::IrqSpinlock lock; // slot bookkeeping, issue and reap
    uint32_t free_mask, issued;
    sched::Semaphore free_slots{0};
    sched::Mutex excl_turn; // one exclusive() at a time: two taking slots in turns would deadlock
    bool lba48, ncq;
    int inflight, max_inflight;
    BlockDevice bd;
    uint64_t commands, irqs, zero_copy, bounced, queued, errors;
};

static volatile uint8_t* g_hba;
static uint32_t g_cap;
static AhciPort* g_ports[32];
static int g_nports, g_ndisks;

static inline uint32_t hrd(uint32_t r) { return arch::mmio_read32(g_hba + r); }
static inline void hwr(uint32_t r, uint32_t v) { arch::mmio_write32(g_hba + r, v); }
static inline uint32_t prd(AhciPort* p, uint32_t r) { return arch::mmio_read32(p->regs + r); }
static inline void pwr(AhciPort* p, uint32_t r, uint32_t v) { arch::mmio_write32(p->regs + r, v); }

static bool wait_clear(AhciPort* p, uint32_t reg, uint32_t bits, uint32_t ms) {
    for (uint32_t i = 0; i < ms * 100; i++) {
        if (!(prd(p, reg) & bits)) return true;
        arch::udelay(10);
    }
    return false;
}

static void complete_slot(AhciPort* p, int i, int status) {
    Slot& s = p->slots[i];
    p->issued &= ~(1u << i);
    p->inflight--;
    s.status = status;
    s.complete = true;
    s.done.up_from_irq();
}

// Stop and restart the command engine, failing every outstanding command. Once CR is clear
// the HBA owns no buffers, so the slots can be reused; if it never clears, they stay reserved.
// Called with p->lock held. Returns whether the engine stopped.
static bool restart_engine(AhciPort* p) {
    pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_ST); // clears CI and SACT
    bool stopped = wait_clear(p, P_CMD, CMD_CR, 500);
    pwr(p, P_SERR, 0xFFFFFFFF);
    pwr(p, P_IS, 0xFFFFFFFF);
    pwr(p, P_CMD, prd(p, P_CMD) | CMD_ST);
    if (stopped)
        for (uint32_t m = p->issued; m; m &= m - 1) complete_slot(p, __builtin_ctz(m), -MOS_EIO);
    return stopped;
}

// A command that never completed: abort everything outstanding so the port stays usable.
static void recover_timeout(AhciPort* p) {
    kern::IrqLockGuard g(p->lock);
    p->errors++;
    if (!restart_engine(p)) LOG("ahci", "port %d: engine did not stop; slots stay reserved", p->index);
}

// Collect finished commands: a slot is done once its CI and SACT bits are both clear.
// A task-file error aborts all outstanding commands (NCQ error semantics): restart the
// command engine and fail them. Any context; takes p->lock.
static void reap(AhciPort* p) {
    kern::IrqLockGuard g(p->lock);
    uint32_t pis = prd(p, P_IS);
    if (pis) {
        pwr(p, P_IS, pis); // write-1-to-clear
        p->irqs++;
    }
    if ((pis & IS_TFES) || (p->issued && (prd(p, P_TFD) & TFD_ERR))) {
        int aborted = 0;
        for (uint32_t m = p->issued; m; m &= m - 1) aborted++;
        LOG("ahci", "port %d: task-file error, tfd %08x serr %08x, %d command(s) aborted", p->index, prd(p, P_TFD),
            prd(p, P_SERR), aborted);
        p->errors++;
        restart_engine(p);
        return;
    }
    uint32_t busy = prd(p, P_CI) | prd(p, P_SACT);
    for (uint32_t m = p->issued & ~busy; m; m &= m - 1) complete_slot(p, __builtin_ctz(m), 0);
}

static void ahci_irq(void*) {
    if (!g_hba) return;
    uint32_t is = hrd(HBA_IS);
    if (!is) return;
    uint32_t mine = 0;
    for (int i = 0; i < g_nports; i++) {
        AhciPort* p = g_ports[i];
        if (is & (1u << p->index)) reap(p);
        mine |= 1u << p->index;
    }
    // A port's HBA bit stays set while its PxIS has enabled bits: acknowledge ports no disk
    // owns (yet), or the interrupt repeats forever (an MSI storm on machines without firmware)
    for (uint32_t other = is & ~mine; other; other &= other - 1) {
        volatile uint8_t* regs = g_hba + 0x100 + 0x80 * __builtin_ctz(other);
        arch::mmio_write32(regs + P_IS, arch::mmio_read32(regs + P_IS));
    }
    hwr(HBA_IS, is);
}

static Slot* try_get_slot(AhciPort* p) {
    if (!p->free_slots.try_down()) return nullptr;
    kern::IrqLockGuard g(p->lock);
    int i = __builtin_ctz(p->free_mask);
    p->free_mask &= ~(1u << i);
    return &p->slots[i];
}

static void put_slot(AhciPort* p, Slot* s) {
    {
        kern::IrqLockGuard g(p->lock);
        p->free_mask |= 1u << (int)(s - p->slots);
    }
    p->free_slots.up();
}

static void wait_for_slot(AhciPort* p) {
    p->free_slots.down();
    p->free_slots.up();
}

// Build and issue one command on a slot. buf/bytes: data (nullptr/0 for none).
static void submit(AhciPort* p, Slot* s, uint8_t cmd, uint64_t lba, uint32_t sectors, void* buf, uint32_t bytes,
                   bool write) {
    int tag = (int)(s - p->slots);
    bool queued = cmd == ATA_READ_FPDMA || cmd == ATA_WRITE_FPDMA;
    CmdTable* tbl = s->tbl;
    memset(tbl, 0, sizeof(CmdTable));
    uint8_t* f = tbl->cfis;
    f[0] = 0x27;            // FIS type: register host-to-device
    f[1] = 0x80;            // command (not control)
    f[2] = cmd;
    f[4] = (uint8_t)lba;
    f[5] = (uint8_t)(lba >> 8);
    f[6] = (uint8_t)(lba >> 16);
    f[7] = 0x40;            // device: LBA mode
    f[8] = (uint8_t)(lba >> 24);
    f[9] = (uint8_t)(lba >> 32);
    f[10] = (uint8_t)(lba >> 40);
    if (queued) {           // FPDMA: sector count in FEATURES, tag in COUNT[7:3]
        f[3] = (uint8_t)sectors;
        f[11] = (uint8_t)(sectors >> 8);
        f[12] = (uint8_t)(tag << 3);
    } else {
        f[12] = (uint8_t)sectors;
        f[13] = (uint8_t)(sectors >> 8);
    }
    s->complete = false;
    s->status = 0;
    s->bounced = false;
    s->read = !write;
    s->user_buf = buf;
    s->bytes = bytes;
    while (s->done.try_down()) {}
    int nprd = 0;
    if (bytes) {
        DmaSeg segs[MAX_PRDS];
        int ns = dma_map(buf, bytes, segs, MAX_PRDS);
        for (int i = 0; i < ns && ns > 0; i++)
            if ((segs[i].phys & 1) || (segs[i].len & 1) || // PRDs need word alignment
                (!(g_cap & (1u << 31)) && segs[i].phys + segs[i].len > 0x100000000ull)) // no 64-bit DMA
                ns = -1;
        if (ns > 0) {
            for (int i = 0; i < ns; i++) tbl->prdt[i] = {segs[i].phys, 0, segs[i].len - 1};
            nprd = ns;
            p->zero_copy++;
        } else {
            s->bounced = true;
            if (write) memcpy(s->bounce, buf, bytes);
            tbl->prdt[0] = {s->bounce_phys, 0, bytes - 1};
            nprd = 1;
            p->bounced++;
        }
        tbl->prdt[nprd - 1].dbc |= 1u << 31;
    }
    auto* hdr = (CmdHeader*)p->mem + tag;
    hdr->flags = (uint16_t)(5 | (write ? 1 << 6 : 0));
    hdr->prdtl = (uint16_t)nprd;
    hdr->prdbc = 0;
    hdr->ctba = s->tbl_phys;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    kern::IrqLockGuard g(p->lock);
    p->issued |= 1u << tag;
    if (queued) {
        pwr(p, P_SACT, 1u << tag); // SACT before CI (AHCI 1.3.1 section 5.3.6.1)
        p->queued++;
    }
    pwr(p, P_CI, 1u << tag);
    p->commands++;
    if (++p->inflight > p->max_inflight) p->max_inflight = p->inflight;
}

// Wait for a slot, copy out a bounced read, release the slot.
static int finish(AhciPort* p, Slot* s) {
    uint64_t waited = 0;
    for (int spin = 0; !s->complete; spin++) {
        if (spin < 2000) {
            arch::pause();
            if ((spin & 63) == 63) reap(p);
            continue;
        }
        s->done.down_timeout(2);
        reap(p);
        if (!s->complete && (waited += 2) > 30000) {
            LOG("ahci", "%s: command timed out", p->bd.name);
            recover_timeout(p); // fails it (and the rest) with EIO once the engine stops
            if (!s->complete) return -MOS_EIO; // the HBA may still own its buffers: keep the slot
        }
    }
    int r = s->status;
    if (r == 0 && s->bounced && s->read && s->bytes) memcpy(s->user_buf, s->bounce, s->bytes);
    put_slot(p, s);
    return r;
}

// One command with no others outstanding (IDENTIFY, FLUSH): reserve every slot. The slots
// are taken one by one, so two callers at once (two threads flushing after their writes)
// could each hold some and wait for the rest forever: they take turns.
static int exclusive(AhciPort* p, uint8_t cmd, void* buf, uint32_t bytes) {
    sched::MutexGuard turn(p->excl_turn);
    for (int i = 0; i < p->nslots; i++) p->free_slots.down();
    Slot* s;
    {
        kern::IrqLockGuard g(p->lock);
        s = &p->slots[0];
        p->free_mask = 0;
    }
    submit(p, s, cmd, 0, 0, buf, bytes, false);
    uint64_t waited = 0;
    while (!s->complete) {
        s->done.down_timeout(2);
        reap(p);
        if (!s->complete && (waited += 2) > 30000) {
            LOG("ahci", "%s: command %02x timed out", p->bd.name, cmd);
            recover_timeout(p);
            if (!s->complete) return -MOS_EIO; // the HBA may still own the buffer: keep the slots
        }
    }
    int r = s->status;
    if (r == 0 && s->bounced && bytes) memcpy(buf, s->bounce, bytes);
    {
        kern::IrqLockGuard g(p->lock);
        p->free_mask = (p->nslots == 32 ? ~0u : (1u << p->nslots) - 1);
    }
    for (int i = 0; i < p->nslots; i++) p->free_slots.up();
    return r;
}

// Split into 64 KiB commands, keep up to nslots in flight; a caller out of slots retires
// its own oldest command first, so no caller sleeps on another while holding slots.
static int transfer(AhciPort* p, bool write, uint64_t lba, uint32_t count, uint8_t* buf) {
    uint8_t cmd = p->ncq ? (write ? ATA_WRITE_FPDMA : ATA_READ_FPDMA) : (write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT);
    Slot* mine[MAX_SLOTS];
    unsigned head = 0, tail = 0;
    int r = 0;
    while (count && r == 0) {
        Slot* s = try_get_slot(p);
        if (!s) {
            if (head != tail) r = finish(p, mine[head++ % MAX_SLOTS]);
            else wait_for_slot(p);
            continue;
        }
        uint32_t n = count < CHUNK_SECTORS ? count : CHUNK_SECTORS;
        submit(p, s, cmd, lba, n, buf, n * 512, write);
        mine[tail++ % MAX_SLOTS] = s;
        buf += n * 512;
        lba += n;
        count -= n;
    }
    while (head != tail) {
        int e = finish(p, mine[head++ % MAX_SLOTS]);
        if (!r) r = e;
    }
    return r;
}

static int ahci_read(BlockDevice* bd, uint64_t lba, uint32_t count, void* out) {
    return transfer((AhciPort*)bd->priv, false, lba, count, (uint8_t*)out);
}

static int ahci_write(BlockDevice* bd, uint64_t lba, uint32_t count, const void* in) {
    auto* p = (AhciPort*)bd->priv;
    int r = transfer(p, true, lba, count, (uint8_t*)in);
    if (r) return r;
    return exclusive(p, ATA_FLUSH_EXT, nullptr, 0);
}

static bool port_start(AhciPort* p) {
    // stop the command engine and FIS receive before reprogramming the bases
    pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_ST);
    if (!wait_clear(p, P_CMD, CMD_CR, 500)) return false;
    pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_FRE);
    if (!wait_clear(p, P_CMD, CMD_FR, 500)) return false;
    p->mem_phys = mm::alloc_pages_low(2); // command list + FIS, then MAX_SLOTS command tables
    if (!p->mem_phys) return false;
    p->mem = mm::phys_to_virt<uint8_t>(p->mem_phys);
    for (int i = 0; i < MAX_SLOTS; i++) {
        Slot& s = p->slots[i];
        s.tbl_phys = p->mem_phys + mm::PAGE_SIZE + (uint64_t)i * TABLE_STRIDE;
        s.tbl = mm::phys_to_virt<CmdTable>(s.tbl_phys);
        s.bounce_phys = mm::alloc_pages_low(CHUNK_SECTORS * 512 / mm::PAGE_SIZE);
        if (!s.bounce_phys) return false;
        s.bounce = mm::phys_to_virt<uint8_t>(s.bounce_phys);
    }
    // one slot until IDENTIFY tells us the queue depth
    p->nslots = 1;
    p->free_mask = 1;
    p->free_slots.up();
    pwr(p, P_CLB, (uint32_t)p->mem_phys);
    pwr(p, P_CLBU, (uint32_t)(p->mem_phys >> 32));
    pwr(p, P_FB, (uint32_t)(p->mem_phys + 1024));
    pwr(p, P_FBU, (uint32_t)((p->mem_phys + 1024) >> 32));
    pwr(p, P_SERR, 0xFFFFFFFF);
    pwr(p, P_IS, 0xFFFFFFFF);
    pwr(p, P_CMD, prd(p, P_CMD) | CMD_FRE | CMD_SUD | CMD_POD);
    if (!wait_clear(p, P_TFD, TFD_BSY | TFD_DRQ, 1000)) return false;
    // Without firmware that already started the port (no BIOS on device-tree machines) the
    // signature arrives with the device's first D2H register FIS, once FIS receive is on.
    for (int i = 0; i < 1000 && prd(p, P_SIG) == 0xFFFFFFFF; i++) arch::udelay(1000);
    if (prd(p, P_SIG) != SIG_SATA) {
        LOG("ahci", "port %d: signature %08x (not a SATA disk), ignored", p->index, prd(p, P_SIG));
        pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_FRE);
        p->not_sata = true;
        return false;
    }
    pwr(p, P_SERR, 0xFFFFFFFF);   // the D2H FIS above set DHRS: start with no stale status
    pwr(p, P_IS, 0xFFFFFFFF);
    pwr(p, P_CMD, prd(p, P_CMD) | CMD_ST);
    pwr(p, P_IE, IS_DHRS | IS_TFES | (1u << 1) /*PSS*/ | (1u << 2) /*DSS*/ | (1u << 3) /*SDBS*/ | (1u << 5));
    return true;
}

static void probe_port(int i) {
    volatile uint8_t* regs = g_hba + 0x100 + 0x80 * i;
    uint32_t ssts = arch::mmio_read32(regs + P_SSTS);
    if ((ssts & 0xF) != 3 || ((ssts >> 8) & 0xF) != 1) return; // device present + PHY active
    uint32_t sig = arch::mmio_read32(regs + P_SIG);
    if (sig != SIG_SATA && sig != 0xFFFFFFFF) {   // all ones: not latched yet, see port_start
        LOG("ahci", "port %d: signature %08x (not a SATA disk), ignored", i, sig);
        return;
    }
    auto* p = new AhciPort();
    p->regs = regs;
    p->index = i;
    if (!port_start(p)) {
        if (!p->not_sata) LOG("ahci", "port %d: failed to start", i);
        return;
    }
    g_ports[g_nports++] = p;
    auto* id = (uint16_t*)mm::kmalloc(512);
    if (!id || exclusive(p, ATA_IDENTIFY, id, 512)) {
        LOG("ahci", "port %d: IDENTIFY failed", i);
        return;
    }
    p->lba48 = id[83] & (1 << 10);
    uint64_t sectors = p->lba48 ? *(uint64_t*)&id[100] : *(uint32_t*)&id[60];
    char model[41];
    for (int k = 0; k < 20; k++) {
        model[k * 2] = (char)(id[27 + k] >> 8);
        model[k * 2 + 1] = (char)(id[27 + k] & 0xFF);
    }
    model[40] = 0;
    for (int k = 39; k >= 0 && model[k] == ' '; k--) model[k] = 0;
    if (!p->lba48) {
        LOG("ahci", "port %d: '%s' has no LBA48 support, ignored", i, model);
        return;
    }
    // queue depth: HBA command slots, and the disk's NCQ depth (word 75) when it queues
    int depth = (int)((g_cap >> 8) & 0x1F) + 1;
    p->ncq = (g_cap & CAP_SNCQ) && (id[76] & (1 << 8));
    if (p->ncq && (id[75] & 0x1F) + 1 < depth) depth = (id[75] & 0x1F) + 1;
    if (depth > MAX_SLOTS) depth = MAX_SLOTS;
    {
        kern::IrqLockGuard g(p->lock);
        p->free_mask = (1u << depth) - 1;
        p->nslots = depth;
    }
    for (int k = 1; k < depth; k++) p->free_slots.up();
    mm::kfree(id);
    kern::ksnprintf(p->bd.name, sizeof p->bd.name, "sd%c", 'a' + g_ndisks++);
    p->bd.sectors = sectors;
    p->bd.read = ahci_read;
    p->bd.write = ahci_write;
    p->bd.priv = p;
    LOG("ahci", "%s: port %d '%s', %d slots%s", p->bd.name, i, model, p->nslots, p->ncq ? ", NCQ" : "");
    block_register(&p->bd);
}

void ahci_init() {
    const pci::Device* pd = nullptr;
    for (int i = 0; i < pci::count() && !pd; i++) {
        const pci::Device* d = pci::get(i);
        if (d->class_code == 0x01 && d->subclass == 0x06 && d->prog_if == 0x01) pd = d;
    }
    if (!pd) return;
    uint64_t abar = pci::bar_address(*pd, 5);
    if (!abar || (pd->bar[5] & 1)) {
        LOG("ahci", "no ABAR");
        return;
    }
    pci::enable_bus_master(*pd);
    g_hba = (volatile uint8_t*)mm::map_mmio(abar, 0x1100);
    hwr(HBA_GHC, hrd(HBA_GHC) | GHC_AE);
    if (hrd(0x24) & 1) { // CAP2.BOH: take ownership from the firmware (BIOS/OS handoff)
        hwr(0x28, hrd(0x28) | 2);                                         // BOHC.OOS
        for (int i = 0; i < 25 && (hrd(0x28) & 1); i++) arch::udelay(1000); // BOS clears
        for (int i = 0; i < 2000 && (hrd(0x28) & 0x10); i++) arch::udelay(1000); // BIOS busy
    }
    uint32_t cap = g_cap = hrd(HBA_CAP), pi = hrd(HBA_PI), vs = hrd(HBA_VS);
    LOG("ahci", "%02x:%02x.%u %04x:%04x, AHCI %u.%u, %u ports (pi %08x), %u slots%s%s, irq %u", pd->bus, pd->slot,
        pd->func, pd->vendor, pd->device, vs >> 16, (vs >> 8) & 0xFF, (cap & 0x1F) + 1, pi, ((cap >> 8) & 0x1F) + 1,
        (cap & (1u << 31)) ? ", 64-bit" : "", (cap & CAP_SNCQ) ? ", NCQ" : "", pd->irq_line);
    hwr(HBA_IS, 0xFFFFFFFF);
    if (!pci::register_irq_msi(*pd, ahci_irq, nullptr)) LOG("ahci", "no usable interrupt: polling");
    hwr(HBA_GHC, hrd(HBA_GHC) | GHC_IE);
    for (int i = 0; i < 32; i++)
        if (pi & (1u << i)) probe_port(i);
}

bool ahci_dma_stats(int disk, uint64_t* zero_copy, uint64_t* bounced, uint64_t* queued, int* max_inflight,
                    int* slots) {
    for (int i = 0; i < g_nports; i++) {
        AhciPort* p = g_ports[i];
        if (p->bd.name[0] == 's' && p->bd.name[2] == 'a' + disk) {
            *zero_copy = p->zero_copy;
            *bounced = p->bounced;
            *queued = p->queued;
            *max_inflight = p->max_inflight;
            *slots = p->nslots;
            return true;
        }
    }
    return false;
}

uint64_t ahci_stats(int disk, uint64_t* irqs) {
    for (int i = 0; i < g_nports; i++) {
        AhciPort* p = g_ports[i];
        if (p->bd.name[0] == 's' && p->bd.name[2] == 'a' + disk) {
            if (irqs) *irqs = p->irqs;
            return p->commands;
        }
    }
    return 0;
}

} // namespace dev
