/* SPDX-License-Identifier: GPL-2.0 */
/* MOS Linux driver compatibility layer.
 *
 * Force-included (-include linuxcompat.h) into every translation unit under
 * kernel/drivers/linux/. It provides the small part of the Linux kernel API the
 * adapted e1000e hardware layer uses, mapped onto MOS services through the
 * extern "C" bridge in linux_bridge.h. Everything else in linux/<x>.h is an
 * empty stub header. Linux-derived drivers built against this header are
 * GPL-2.0 (see kernel/drivers/linux/GPL-2.0 and docs/DRIVERS.md).
 */
#ifndef MOS_LINUXCOMPAT_H
#define MOS_LINUXCOMPAT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "linux_bridge.h"

/* ---- types ---------------------------------------------------------------- */
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef u16 __le16;
typedef u32 __le32;
typedef u64 __le64;
typedef u16 __be16;
typedef u32 __be32;
typedef u64 dma_addr_t;
typedef unsigned int gfp_t;
typedef long long ktime_t;

#define __iomem
#define __always_unused __attribute__((unused))
#define __maybe_unused __attribute__((unused))
#define __packed __attribute__((packed))
#define ____cacheline_aligned_in_smp __attribute__((aligned(64)))
#define fallthrough __attribute__((fallthrough))
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define EXPORT_SYMBOL(x)
#define READ_ONCE(x) (*(volatile __typeof__(x)*)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x)*)&(x) = (v))

/* ---- errno ---------------------------------------------------------------- */
#define EPERM 1
#define EIO 5
#define EAGAIN 11
#define ENOMEM 12
#define EBUSY 16
#define ENODEV 19
#define EINVAL 22
#define ERANGE 34
#define ENOSYS 38
#define ETIMEDOUT 110

/* ---- bit helpers ---------------------------------------------------------- */
#define BITS_PER_LONG 64
#define BIT(n) (1UL << (n))
#define BIT_ULL(n) (1ULL << (n))
#define GENMASK(h, l) (((~0UL) - (1UL << (l)) + 1) & (~0UL >> (BITS_PER_LONG - 1 - (h))))
#define GENMASK_ULL(h, l) GENMASK(h, l)
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define BITS_TO_LONGS(n) DIV_ROUND_UP(n, BITS_PER_LONG)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define __bf_shf(x) (__builtin_ffsll(x) - 1)
#define FIELD_GET(mask, reg) ((__typeof__(mask))(((reg) & (mask)) >> __bf_shf(mask)))
#define FIELD_PREP(mask, val) (((__typeof__(mask))(val) << __bf_shf(mask)) & (mask))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define lower_32_bits(n) ((u32)((n) & 0xffffffff))
#define upper_32_bits(n) ((u32)(((u64)(n)) >> 32))

static inline void set_bit(int nr, volatile unsigned long* a) { __atomic_fetch_or(&a[nr / 64], 1UL << (nr % 64), __ATOMIC_SEQ_CST); }
static inline void clear_bit(int nr, volatile unsigned long* a) { __atomic_fetch_and(&a[nr / 64], ~(1UL << (nr % 64)), __ATOMIC_SEQ_CST); }
static inline int test_bit(int nr, const volatile unsigned long* a) { return (a[nr / 64] >> (nr % 64)) & 1; }
static inline int test_and_set_bit(int nr, volatile unsigned long* a) {
    return (__atomic_fetch_or(&a[nr / 64], 1UL << (nr % 64), __ATOMIC_SEQ_CST) >> (nr % 64)) & 1;
}

/* ---- byte order (x86-64 and AArch64 MOS are little-endian) ------------------ */
#define cpu_to_le16(x) ((u16)(x))
#define cpu_to_le32(x) ((u32)(x))
#define cpu_to_le64(x) ((u64)(x))
#define le16_to_cpu(x) ((u16)(x))
#define le32_to_cpu(x) ((u32)(x))
#define le64_to_cpu(x) ((u64)(x))
#define htons(x) __builtin_bswap16(x)
#define ntohs(x) __builtin_bswap16(x)

/* ---- memory and MMIO ------------------------------------------------------ */
void* memset(void* d, int c, size_t n);
void* memcpy(void* d, const void* s, size_t n);
int memcmp(const void* a, const void* b, size_t n);

#if defined(__aarch64__)
#define mb() __asm__ volatile("dsb sy" ::: "memory")
#define rmb() __asm__ volatile("dsb ld" ::: "memory")
#define wmb() __asm__ volatile("dsb st" ::: "memory")
#define dma_wmb() __asm__ volatile("dmb oshst" ::: "memory")
#define dma_rmb() __asm__ volatile("dmb oshld" ::: "memory")
#define mos_iormb() __asm__ volatile("dmb oshld" ::: "memory")
#define mos_iowmb() __asm__ volatile("dmb oshst" ::: "memory")
#elif defined(__arm__)   /* ARMv7 has no load-only barriers */
#define mb() __asm__ volatile("dsb sy" ::: "memory")
#define rmb() __asm__ volatile("dsb sy" ::: "memory")
#define wmb() __asm__ volatile("dsb st" ::: "memory")
#define dma_wmb() __asm__ volatile("dmb oshst" ::: "memory")
#define dma_rmb() __asm__ volatile("dmb osh" ::: "memory")
#define mos_iormb() __asm__ volatile("dmb osh" ::: "memory")
#define mos_iowmb() __asm__ volatile("dmb oshst" ::: "memory")
#else
#define mb() __asm__ volatile("mfence" ::: "memory")
#define rmb() __asm__ volatile("lfence" ::: "memory")
#define wmb() __asm__ volatile("sfence" ::: "memory")
#define dma_wmb() __asm__ volatile("" ::: "memory")
#define dma_rmb() __asm__ volatile("" ::: "memory")
#define mos_iormb() __asm__ volatile("" ::: "memory")
#define mos_iowmb() __asm__ volatile("" ::: "memory")
#endif
static inline u32 readl(const volatile void __iomem* p) { u32 v = *(const volatile u32*)p; mos_iormb(); return v; }
static inline void writel(u32 v, volatile void __iomem* p) { mos_iowmb(); *(volatile u32*)p = v; }
static inline u16 readw(const volatile void __iomem* p) { u16 v = *(const volatile u16*)p; mos_iormb(); return v; }
static inline void writew(u16 v, volatile void __iomem* p) { mos_iowmb(); *(volatile u16*)p = v; }

/* ---- delays --------------------------------------------------------------- */
#define HZ 100
#define udelay(us) mos_linux_udelay(us)
#define ndelay(ns) mos_linux_udelay(((ns) + 999) / 1000)
#define mdelay(ms) mos_linux_udelay((ms) * 1000)
#define msleep(ms) mos_linux_msleep(ms)
#define usleep_range(lo, hi) mos_linux_udelay(lo)
#define might_sleep() do { } while (0)
#define jiffies mos_linux_jiffies()
#define msecs_to_jiffies(ms) (((ms) + 9) / 10)
#define time_after(a, b) ((long)((b) - (a)) < 0)
#define time_before(a, b) time_after(b, a)

/* ---- logging -------------------------------------------------------------- */
#define pr_err(fmt, ...) mos_linux_log(3, fmt, ##__VA_ARGS__)
#define pr_warn(fmt, ...) mos_linux_log(4, fmt, ##__VA_ARGS__)
#define pr_info(fmt, ...) mos_linux_log(6, fmt, ##__VA_ARGS__)
#define pr_debug(fmt, ...) do { if (0) mos_linux_log(7, fmt, ##__VA_ARGS__); } while (0)
#define netdev_dbg(nd, fmt, ...) pr_debug(fmt, ##__VA_ARGS__)
#define netdev_err(nd, fmt, ...) pr_err(fmt, ##__VA_ARGS__)
#define netdev_info(nd, fmt, ...) pr_info(fmt, ##__VA_ARGS__)
#define netdev_warn(nd, fmt, ...) pr_warn(fmt, ##__VA_ARGS__)
#define netdev_notice(nd, fmt, ...) pr_info(fmt, ##__VA_ARGS__)
#define dev_err(d, fmt, ...) pr_err(fmt, ##__VA_ARGS__)
#define dev_warn(d, fmt, ...) pr_warn(fmt, ##__VA_ARGS__)
#define dev_info(d, fmt, ...) pr_info(fmt, ##__VA_ARGS__)
#define dev_dbg(d, fmt, ...) pr_debug(fmt, ##__VA_ARGS__)
#define WARN_ON(c) ({ bool __c = !!(c); if (__c) pr_warn("WARN_ON %s:%d\n", __FILE__, __LINE__); __c; })
#define WARN(c, fmt, ...) ({ bool __c = !!(c); if (__c) pr_warn(fmt, ##__VA_ARGS__); __c; })
#define BUG_ON(c) do { if (c) pr_err("BUG_ON %s:%d\n", __FILE__, __LINE__); } while (0)

/* ---- locking (the driver runs single-threaded under the MOS net lock) ------ */
typedef struct { int unused; } spinlock_t;
struct mutex { volatile int locked; };
#define DEFINE_MUTEX(n) struct mutex n = { 0 }
#define mutex_init(m) ((m)->locked = 0)
#define mutex_lock(m) ((m)->locked = 1)
#define mutex_unlock(m) ((m)->locked = 0)
#define mutex_is_locked(m) ((m)->locked)
#define spin_lock_init(l) ((void)(l))
#define spin_lock(l) ((void)(l))
#define spin_unlock(l) ((void)(l))
#define spin_lock_irqsave(l, f) ((void)(l), (void)(f))
#define spin_unlock_irqrestore(l, f) ((void)(l), (void)(f))

/* ---- opaque kernel objects the adapter struct embeds ----------------------- */
struct timer_list { int unused; };
struct work_struct { int unused; };
struct delayed_work { struct work_struct work; };
struct napi_struct { int unused; };
struct hwtstamp_config { int flags, tx_type, rx_filter; };
struct cyclecounter { u64 (*read)(const struct cyclecounter*); u64 mask; u32 mult, shift; };
struct timecounter { const struct cyclecounter* cc; u64 cycle_last, nsec, mask, frac; };
struct ptp_clock;
struct ptp_clock_info { int unused; };
struct ptp_system_timestamp;
struct pm_qos_request { int unused; };
struct msix_entry { u32 vector; u16 entry; };
struct sk_buff;
struct page;
struct rtnl_link_stats64;
struct device { int unused; };
struct pci_dev { struct device dev; u16 vendor, device; void* mos; };
struct net_device { char name[16]; u8 dev_addr[6]; unsigned int mtu; void* priv; };
#define IFNAMSIZ 16
#define VLAN_N_VID 4096
#define VLAN_HLEN 4
#define ETH_ALEN 6
#define ETH_HLEN 14
#define ETH_ZLEN 60
#define ETH_FCS_LEN 4
#define ETH_FRAME_LEN 1514
#define ETH_DATA_LEN 1500
#define VLAN_ETH_HLEN 18
#define VLAN_ETH_FRAME_LEN 1518
#define ETH_P_8021Q 0x8100
#define CYCLECOUNTER_MASK(bits) (u64)((bits) < 64 ? ((1ULL << (bits)) - 1) : -1)

static inline bool is_valid_ether_addr(const u8* a) {
    return !(a[0] & 1) && (a[0] | a[1] | a[2] | a[3] | a[4] | a[5]);
}
static inline bool is_zero_ether_addr(const u8* a) { return !(a[0] | a[1] | a[2] | a[3] | a[4] | a[5]); }
static inline bool is_multicast_ether_addr(const u8* a) { return a[0] & 1; }

#define PCI_VENDOR_ID_INTEL 0x8086

/* ---- PCI config space ----------------------------------------------------- */
#define PCI_EXP_DEVCTL 8
#define PCI_EXP_LNKSTA 18
#define PCI_EXP_LNKSTA_NLW 0x03f0
#define PCI_EXP_LNKSTA_NLW_SHIFT 4
#define PCI_EXP_DEVCTL_PAYLOAD 0x00e0
#define PCI_EXP_DEVCTL_READRQ 0x7000
int pci_pcie_cap(struct pci_dev* dev);
int pcie_capability_read_word(struct pci_dev* dev, int pos, u16* val);
int pcie_capability_write_word(struct pci_dev* dev, int pos, u16 val);
void pci_clear_master(struct pci_dev* dev);

/* ---- MII / ethtool constants ---------------------------------------------- */
#define MII_BMCR 0x00
#define MII_BMSR 0x01
#define MII_PHYSID1 0x02
#define MII_PHYSID2 0x03
#define MII_ADVERTISE 0x04
#define MII_LPA 0x05
#define MII_EXPANSION 0x06
#define MII_CTRL1000 0x09
#define MII_STAT1000 0x0a
#define MII_ESTATUS 0x0f
#define BMCR_RESV 0x003f
#define BMCR_SPEED1000 0x0040
#define BMCR_CTST 0x0080
#define BMCR_FULLDPLX 0x0100
#define BMCR_ANRESTART 0x0200
#define BMCR_ISOLATE 0x0400
#define BMCR_PDOWN 0x0800
#define BMCR_ANENABLE 0x1000
#define BMCR_SPEED100 0x2000
#define BMCR_LOOPBACK 0x4000
#define BMCR_RESET 0x8000
#define BMSR_ERCAP 0x0001
#define BMSR_JCD 0x0002
#define BMSR_LSTATUS 0x0004
#define BMSR_ANEGCAPABLE 0x0008
#define BMSR_RFAULT 0x0010
#define BMSR_ANEGCOMPLETE 0x0020
#define BMSR_ESTATEN 0x0100
#define ADVERTISE_CSMA 0x0001
#define ADVERTISE_10HALF 0x0020
#define ADVERTISE_10FULL 0x0040
#define ADVERTISE_100HALF 0x0080
#define ADVERTISE_100FULL 0x0100
#define ADVERTISE_PAUSE_CAP 0x0400
#define ADVERTISE_PAUSE_ASYM 0x0800
#define ADVERTISE_1000HALF 0x0100
#define ADVERTISE_1000FULL 0x0200
#define LPA_PAUSE_CAP 0x0400
#define LPA_PAUSE_ASYM 0x0800
#define LPA_1000LOCALRXOK 0x2000
#define LPA_1000REMRXOK 0x1000
#define CTL1000_AS_MASTER 0x0800
#define CTL1000_ENABLE_MASTER 0x1000
#define EXPANSION_NWAY 0x0001
#define ESTATUS_1000_TFULL 0x2000
#define ESTATUS_1000_THALF 0x1000
#define SPEED_10 10
#define SPEED_100 100
#define SPEED_1000 1000
#define DUPLEX_HALF 0
#define DUPLEX_FULL 1
#define ADVERTISED_Pause (1 << 13)
#define ADVERTISED_Asym_Pause (1 << 14)
#define MDIO_EEE_100TX 0x0002
#define MDIO_EEE_1000T 0x0004

/* ---- crc32 (multicast hash helpers reference it) --------------------------- */
u32 crc32_le(u32 crc, const u8* p, size_t len);
#define ether_crc_le(len, p) crc32_le(~0U, p, len)

#endif
