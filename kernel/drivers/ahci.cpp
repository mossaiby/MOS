// AHCI (SATA) host controller driver — written from the Serial ATA AHCI 1.3.1 specification
// and the ATA/ATAPI-8 command set; no Linux code.
//   - every implemented port with an attached SATA disk becomes sda, sdb, ...
//   - one command slot per port (slot 0), requests serialised by a per-port mutex
//   - data goes through a 64 KiB DMA bounce buffer described by one PRD entry
//   - READ/WRITE DMA EXT, FLUSH CACHE EXT after writes (the block cache is write-through)
//   - completion: port interrupt (legacy INTx, shared) with polling fallback
#include "drivers/block.h"
#include "drivers/pci.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/apic.h"
#include "sched/sync.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace dev {

// HBA registers
enum : uint32_t { HBA_CAP = 0x00, HBA_GHC = 0x04, HBA_IS = 0x08, HBA_PI = 0x0C, HBA_VS = 0x10 };
enum : uint32_t { GHC_HR = 1u << 0, GHC_IE = 1u << 1, GHC_AE = 1u << 31 };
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
enum : uint8_t { ATA_IDENTIFY = 0xEC, ATA_READ_DMA_EXT = 0x25, ATA_WRITE_DMA_EXT = 0x35, ATA_FLUSH_EXT = 0xEA };

struct CmdHeader {          // 32 bytes, 32 per port (command list, 1 KiB aligned)
    uint16_t flags;         // CFL[4:0] (FIS dwords), A, W (bit 6), P, R, B, C, PMP
    uint16_t prdtl;         // PRD entries
    uint32_t prdbc;         // bytes transferred (written by the HBA)
    uint64_t ctba;          // command table, 128-byte aligned
    uint32_t reserved[4];
};
struct Prd {
    uint64_t dba;
    uint32_t reserved;
    uint32_t dbc;           // byte count - 1 (bit 0 must be 1 → even counts); bit 31: interrupt
};
struct CmdTable {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t reserved[48];
    Prd prdt[1];
};

constexpr uint32_t CHUNK_SECTORS = 128; // 64 KiB per command

struct AhciPort {
    volatile uint8_t* regs;
    int index;
    uint64_t mem_phys;      // page 0: command list (1 KiB) + received FIS (256 B) + command table
    uint8_t* mem;
    uint64_t buf_phys;      // bounce buffer
    uint8_t* buf;
    sched::Mutex lock;
    sched::Semaphore done{0};
    bool lba48;
    BlockDevice bd;
    uint64_t commands, irqs;
};

static volatile uint8_t* g_hba;
static AhciPort* g_ports[32];
static int g_nports, g_ndisks;

static inline uint32_t hrd(uint32_t r) { return *(volatile uint32_t*)(g_hba + r); }
static inline void hwr(uint32_t r, uint32_t v) { *(volatile uint32_t*)(g_hba + r) = v; }
static inline uint32_t prd(AhciPort* p, uint32_t r) { return *(volatile uint32_t*)(p->regs + r); }
static inline void pwr(AhciPort* p, uint32_t r, uint32_t v) { *(volatile uint32_t*)(p->regs + r) = v; }

static bool wait_clear(AhciPort* p, uint32_t reg, uint32_t bits, uint32_t ms) {
    for (uint32_t i = 0; i < ms * 100; i++) {
        if (!(prd(p, reg) & bits)) return true;
        arch::udelay(10);
    }
    return false;
}

static void ahci_irq(void*) {
    if (!g_hba) return;
    uint32_t is = hrd(HBA_IS);
    if (!is) return;
    for (int i = 0; i < g_nports; i++) {
        AhciPort* p = g_ports[i];
        if (!(is & (1u << p->index))) continue;
        uint32_t pis = prd(p, P_IS);
        pwr(p, P_IS, pis); // write-1-to-clear
        if (pis) {
            p->irqs++;
            p->done.up_from_irq();
        }
    }
    hwr(HBA_IS, is);
}

// Issue one command in slot 0 and wait. Called with p->lock held (or during probe).
static int issue(AhciPort* p, uint8_t cmd, uint64_t lba, uint32_t sectors, uint32_t bytes, bool write) {
    auto* hdr = (CmdHeader*)p->mem;
    auto* tbl = (CmdTable*)(p->mem + 1024 + 256);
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
    f[12] = (uint8_t)sectors;
    f[13] = (uint8_t)(sectors >> 8);
    hdr->flags = (uint16_t)(5 | (write ? 1 << 6 : 0));
    hdr->prdtl = bytes ? 1 : 0;
    hdr->prdbc = 0;
    hdr->ctba = p->mem_phys + 1024 + 256;
    if (bytes) {
        tbl->prdt[0].dba = p->buf_phys;
        tbl->prdt[0].dbc = (bytes - 1) | (1u << 31);
    }
    if (!wait_clear(p, P_TFD, TFD_BSY | TFD_DRQ, 1000)) return -MOS_EIO;
    while (p->done.try_down()) {}
    pwr(p, P_IS, 0xFFFFFFFF);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    pwr(p, P_CI, 1);
    p->commands++;
    uint64_t waited = 0;
    for (int spin = 0;; spin++) {
        if (prd(p, P_IS) & IS_TFES) break;
        if (!(prd(p, P_CI) & 1)) break;
        if (spin < 2000) {
            arch::pause();
            continue;
        }
        p->done.down_timeout(2);
        if ((waited += 2) > 30000) {
            LOG("ahci", "%s: command %02x timed out", p->bd.name, cmd);
            return -MOS_EIO;
        }
    }
    if ((prd(p, P_IS) & IS_TFES) || (prd(p, P_TFD) & TFD_ERR)) {
        LOG("ahci", "port %d: command %02x failed, tfd %08x serr %08x", p->index, cmd, prd(p, P_TFD),
            prd(p, P_SERR));
        pwr(p, P_SERR, 0xFFFFFFFF);
        pwr(p, P_IS, 0xFFFFFFFF);
        // recover: restart the command engine
        pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_ST);
        wait_clear(p, P_CMD, CMD_CR, 500);
        pwr(p, P_CMD, prd(p, P_CMD) | CMD_ST);
        return -MOS_EIO;
    }
    return 0;
}

static int ahci_read(BlockDevice* bd, uint64_t lba, uint32_t count, void* out) {
    auto* p = (AhciPort*)bd->priv;
    sched::MutexGuard g(p->lock);
    auto* o = (uint8_t*)out;
    while (count) {
        uint32_t n = count < CHUNK_SECTORS ? count : CHUNK_SECTORS;
        int r = issue(p, ATA_READ_DMA_EXT, lba, n, n * 512, false);
        if (r) return r;
        memcpy(o, p->buf, n * 512);
        o += n * 512;
        lba += n;
        count -= n;
    }
    return 0;
}

static int ahci_write(BlockDevice* bd, uint64_t lba, uint32_t count, const void* in) {
    auto* p = (AhciPort*)bd->priv;
    sched::MutexGuard g(p->lock);
    auto* s = (const uint8_t*)in;
    while (count) {
        uint32_t n = count < CHUNK_SECTORS ? count : CHUNK_SECTORS;
        memcpy(p->buf, s, n * 512);
        int r = issue(p, ATA_WRITE_DMA_EXT, lba, n, n * 512, true);
        if (r) return r;
        s += n * 512;
        lba += n;
        count -= n;
    }
    return issue(p, ATA_FLUSH_EXT, 0, 0, 0, false);
}

static bool port_start(AhciPort* p) {
    // stop the command engine and FIS receive before reprogramming the bases
    pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_ST);
    if (!wait_clear(p, P_CMD, CMD_CR, 500)) return false;
    pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_FRE);
    if (!wait_clear(p, P_CMD, CMD_FR, 500)) return false;
    p->mem_phys = mm::alloc_page();
    p->buf_phys = mm::alloc_pages(CHUNK_SECTORS * 512 / mm::PAGE_SIZE);
    if (!p->mem_phys || !p->buf_phys) return false;
    p->mem = mm::phys_to_virt<uint8_t>(p->mem_phys);
    p->buf = mm::phys_to_virt<uint8_t>(p->buf_phys);
    pwr(p, P_CLB, (uint32_t)p->mem_phys);
    pwr(p, P_CLBU, (uint32_t)(p->mem_phys >> 32));
    pwr(p, P_FB, (uint32_t)(p->mem_phys + 1024));
    pwr(p, P_FBU, (uint32_t)((p->mem_phys + 1024) >> 32));
    pwr(p, P_SERR, 0xFFFFFFFF);
    pwr(p, P_IS, 0xFFFFFFFF);
    pwr(p, P_CMD, prd(p, P_CMD) | CMD_FRE | CMD_SUD | CMD_POD);
    if (!wait_clear(p, P_TFD, TFD_BSY | TFD_DRQ, 1000)) return false;
    pwr(p, P_CMD, prd(p, P_CMD) | CMD_ST);
    pwr(p, P_IE, IS_DHRS | IS_TFES | (1u << 1) /*PSS*/ | (1u << 2) /*DSS*/ | (1u << 3) /*SDBS*/ | (1u << 5));
    return true;
}

static void probe_port(int i) {
    volatile uint8_t* regs = g_hba + 0x100 + 0x80 * i;
    uint32_t ssts = *(volatile uint32_t*)(regs + P_SSTS);
    if ((ssts & 0xF) != 3 || ((ssts >> 8) & 0xF) != 1) return; // device present + PHY active
    uint32_t sig = *(volatile uint32_t*)(regs + P_SIG);
    if (sig != SIG_SATA) {
        LOG("ahci", "port %d: signature %08x (not a SATA disk), ignored", i, sig);
        return;
    }
    auto* p = new AhciPort();
    p->regs = regs;
    p->index = i;
    if (!port_start(p)) {
        LOG("ahci", "port %d: failed to start", i);
        return;
    }
    g_ports[g_nports++] = p;
    if (issue(p, ATA_IDENTIFY, 0, 0, 512, false)) {
        LOG("ahci", "port %d: IDENTIFY failed", i);
        return;
    }
    auto* id = (uint16_t*)p->buf;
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
    kern::ksnprintf(p->bd.name, sizeof p->bd.name, "sd%c", 'a' + g_ndisks++);
    p->bd.sectors = sectors;
    p->bd.read = ahci_read;
    p->bd.write = ahci_write;
    p->bd.priv = p;
    LOG("ahci", "%s: port %d '%s'", p->bd.name, i, model);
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
    uint32_t cap = hrd(HBA_CAP), pi = hrd(HBA_PI), vs = hrd(HBA_VS);
    LOG("ahci", "%02x:%02x.%u %04x:%04x, AHCI %u.%u, %u ports (pi %08x), %u slots%s, irq %u", pd->bus, pd->slot,
        pd->func, pd->vendor, pd->device, vs >> 16, (vs >> 8) & 0xFF, (cap & 0x1F) + 1, pi, ((cap >> 8) & 0x1F) + 1,
        (cap & (1u << 31)) ? ", 64-bit" : "", pd->irq_line);
    if (!(cap & (1u << 31)) && mm::max_phys_addr() > 0x100000000ull)
        LOG("ahci", "warning: 32-bit DMA only; memory above 4 GiB not supported");
    hwr(HBA_IS, 0xFFFFFFFF);
    pci::register_irq(*pd, ahci_irq, nullptr);
    hwr(HBA_GHC, hrd(HBA_GHC) | GHC_IE);
    for (int i = 0; i < 32; i++)
        if (pi & (1u << i)) probe_port(i);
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
