// SPDX-License-Identifier: GPL-2.0
/* Copyright(c) 1999 - 2018 Intel Corporation. */
/* MOS adaptation of drivers/net/ethernet/intel/e1000e/netdev.c (Linux 6.12.113).
 *
 * This file replaces netdev.c. It keeps the Linux driver's probe, reset and
 * configure sequences for the 82574 path (e1000_probe, e1000_sw_init,
 * e1000e_reset, e1000_configure_tx, e1000_setup_rctl, e1000_configure_rx,
 * e1000_intr, e1000_clean_rx_irq, e1000_xmit_frame, e1000_tx_csum,
 * e1000_change_mtu), translated from the Linux
 * net_device/NAPI/sk_buff model to MOS: fixed copy buffers instead of sk_buffs,
 * legacy INTx plus polling from the MOS net thread instead of NAPI/MSI-X, and a
 * link poll instead of the watchdog timer. TCP/UDP checksums are offloaded in both
 * directions (a context descriptor on transmit, RXCSUM.TUOFL on receive) and
 * frames up to a 9000-byte MTU span several 2 KiB buffers (RCTL.LPE); there is
 * no segmentation offload. The hardware layer (82571.c, mac.c,
 * phy.c, nvm.c, manage.c) is the unmodified upstream code in upstream/.
 */
#include "e1000.h"

#define MOS_RXD 64
#define MOS_TXD 64
#define MOS_BUFSZ 2048
#define MOS_MAX_MTU 9000
#define MOS_MAX_FRAME (MOS_MAX_MTU + VLAN_ETH_HLEN + ETH_FCS_LEN)

/* netdev.c: char e1000e_driver_name[] = "e1000e"; */
char e1000e_driver_name[] = "e1000e";

struct mos_e1000e {
    struct e1000_adapter adapter;
    struct net_device netdev;
    struct pci_dev pdev;
    struct e1000_ring tx_ring, rx_ring;
    u8* rx_buf;
    u8* tx_buf;
    u64 rx_buf_dma, tx_buf_dma;
    void* nif;
    volatile int lock;
    unsigned long interrupts;
    /* the offload context last loaded into the hardware (e1000_tx_csum) */
    int tx_ctx_valid;
    unsigned int tx_css, tx_cso, tx_tcp;
    /* a long frame being gathered from several receive buffers */
    u32 rx_long_len;
    /* MAC loopback for the kernel tests: frames to our own address are kept, not delivered */
    int loopback;
    u32 lb_len;
    int lb_csum;
    unsigned long tx_csum, rx_csum, tx_jumbo, rx_jumbo;
};

static struct mos_e1000e g_card;
static u8 g_rx_long[16384];
static u8 g_lb_frame[16384];

/* ---- small MOS helpers ----------------------------------------------------- */

static inline unsigned long lock_irqsave(volatile int* l) {
    unsigned long flags;
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, daif; msr daifset, #2" : "=r"(flags)::"memory");
#elif defined(__arm__)
    __asm__ volatile("mrs %0, cpsr; cpsid i" : "=r"(flags)::"memory");
#else
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory");
#endif
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
#if defined(__aarch64__) || defined(__arm__)
        __asm__ volatile("yield");
#else
        __asm__ volatile("pause");
#endif
    return flags;
}

static inline void unlock_irqrestore(volatile int* l, unsigned long flags) {
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
#if defined(__aarch64__) || defined(__arm__)
    if (!(flags & 0x80))   /* DAIF.I / CPSR.I was clear */
#if defined(__arm__)
        __asm__ volatile("cpsie i" ::: "memory");
#else
        __asm__ volatile("msr daifclr, #2" ::: "memory");
#endif
#else
    if (flags & 0x200)     /* RFLAGS.IF */
        __asm__ volatile("sti" ::: "memory");
#endif
}

/* PCI Express capability helpers used by e1000e_get_bus_info_pcie() (mac.c). */
int pci_pcie_cap(struct pci_dev* dev) { return mos_linux_pci_find_cap(dev->mos, 0x10); }

int pcie_capability_read_word(struct pci_dev* dev, int pos, u16* val) {
    int cap = pci_pcie_cap(dev);
    *val = cap ? mos_linux_pci_read16(dev->mos, (u8)(cap + pos)) : 0;
    return cap ? 0 : -EINVAL;
}

int pcie_capability_write_word(struct pci_dev* dev, int pos, u16 val) {
    int cap = pci_pcie_cap(dev);
    if (cap)
        mos_linux_pci_write16(dev->mos, (u8)(cap + pos), val);
    return cap ? 0 : -EINVAL;
}

/* ---- netdev.c: register write with the PCIm2PCI arbiter workaround ---------- */

static void __ew32_prepare(struct e1000_hw* hw) {
    s32 i = E1000_ICH_FWSM_PCIM2PCI_COUNT;

    while ((er32(FWSM) & E1000_ICH_FWSM_PCIM2PCI) && --i)
        udelay(50);
}

void __ew32(struct e1000_hw* hw, unsigned long reg, u32 val) {
    if (hw->adapter->flags2 & FLAG2_PCIM2PCI_ARBITER_WA)
        __ew32_prepare(hw);

    writel(val, (hw->hw_addr + reg));
}

/* ---- netdev.c: interrupts, hardware control, ITR ---------------------------- */

static void e1000_irq_disable(struct e1000_adapter* adapter) {
    struct e1000_hw* hw = &adapter->hw;

    ew32(IMC, ~0);
    e1e_flush();
}

static void e1000_irq_enable(struct e1000_adapter* adapter) {
    struct e1000_hw* hw = &adapter->hw;

    /* legacy INTx only on MOS (no MSI-X): the non-MSI-X branch of upstream */
    ew32(IMS, IMS_ENABLE_MASK);
    e1e_flush();
}

void e1000e_get_hw_control(struct e1000_adapter* adapter) {
    struct e1000_hw* hw = &adapter->hw;
    u32 ctrl_ext;
    u32 swsm;

    /* Let firmware know the driver has taken over */
    if (adapter->flags & FLAG_HAS_SWSM_ON_LOAD) {
        swsm = er32(SWSM);
        ew32(SWSM, swsm | E1000_SWSM_DRV_LOAD);
    } else if (adapter->flags & FLAG_HAS_CTRLEXT_ON_LOAD) {
        ctrl_ext = er32(CTRL_EXT);
        ew32(CTRL_EXT, ctrl_ext | E1000_CTRL_EXT_DRV_LOAD);
    }
}

void e1000e_write_itr(struct e1000_adapter* adapter, u32 itr) {
    struct e1000_hw* hw = &adapter->hw;
    u32 new_itr = itr ? 1000000000 / (itr * 256) : 0;

    ew32(ITR, new_itr);
}

/* ---- netdev.c: e1000_configure_tx (82574 subset) ----------------------------- */

static void e1000_configure_tx(struct e1000_adapter* adapter) {
    struct e1000_hw* hw = &adapter->hw;
    struct e1000_ring* tx_ring = adapter->tx_ring;
    u64 tdba;
    u32 tdlen, tctl;

    /* Setup the HW Tx Head and Tail descriptor pointers */
    tdba = tx_ring->dma;
    tdlen = tx_ring->count * sizeof(struct e1000_tx_desc);
    ew32(TDBAL(0), (tdba & 0xffffffffULL));
    ew32(TDBAH(0), (tdba >> 32));
    ew32(TDLEN(0), tdlen);
    ew32(TDH(0), 0);
    ew32(TDT(0), 0);
    tx_ring->head = adapter->hw.hw_addr + E1000_TDH(0);
    tx_ring->tail = adapter->hw.hw_addr + E1000_TDT(0);

    writel(0, tx_ring->head);
    writel(0, tx_ring->tail);

    /* Set the Tx Interrupt Delay register */
    ew32(TIDV, adapter->tx_int_delay);
    /* Tx irq moderation */
    ew32(TADV, adapter->tx_abs_int_delay);

    if (adapter->flags2 & FLAG2_DMA_BURST) {
        u32 txdctl = er32(TXDCTL(0));

        txdctl &= ~(E1000_TXDCTL_PTHRESH | E1000_TXDCTL_HTHRESH | E1000_TXDCTL_WTHRESH);
        txdctl |= E1000_TXDCTL_DMA_BURST_ENABLE;
        ew32(TXDCTL(0), txdctl);
    }
    /* erratum work around: set txdctl the same for both queues */
    ew32(TXDCTL(1), er32(TXDCTL(0)));

    /* Program the Transmit Control Register */
    tctl = er32(TCTL);
    tctl &= ~E1000_TCTL_CT;
    tctl |= E1000_TCTL_PSP | E1000_TCTL_RTLC | (E1000_COLLISION_THRESHOLD << E1000_CT_SHIFT);

    /* Setup Transmit Descriptor Settings for eop descriptor */
    adapter->txd_cmd = E1000_TXD_CMD_EOP | E1000_TXD_CMD_IFCS;

    /* only set IDE if we are delaying interrupts using the timers */
    if (adapter->tx_int_delay)
        adapter->txd_cmd |= E1000_TXD_CMD_IDE;

    /* enable Report Status bit */
    adapter->txd_cmd |= E1000_TXD_CMD_RS;

    ew32(TCTL, tctl);

    hw->mac.ops.config_collision_dist(hw);
}

/* ---- netdev.c: e1000_setup_rctl (2 KiB buffers, no packet split) ------------ */

static void e1000_setup_rctl(struct e1000_adapter* adapter) {
    struct e1000_hw* hw = &adapter->hw;
    u32 rctl, rfctl;

    rctl = er32(RCTL);
    rctl &= ~(3 << E1000_RCTL_MO_SHIFT);
    rctl |= E1000_RCTL_EN | E1000_RCTL_MPE | E1000_RCTL_BAM | E1000_RCTL_LBM_NO | E1000_RCTL_RDMTS_HALF |
            (adapter->hw.mac.mc_filter_type << E1000_RCTL_MO_SHIFT);

    /* Do not Store bad packets */
    rctl &= ~E1000_RCTL_SBP;

    /* Enable Long Packet receive */
    if (adapter->netdev->mtu <= ETH_DATA_LEN)
        rctl &= ~E1000_RCTL_LPE;
    else
        rctl |= E1000_RCTL_LPE;

    /* Some systems expect that the CRC is included in SMBUS traffic. The
     * hardware strips the CRC before sending to both SMBUS (BMC) and to
     * host memory when this is enabled
     */
    if (adapter->flags2 & FLAG2_CRC_STRIPPING)
        rctl |= E1000_RCTL_SECRC;

    /* Setup buffer sizes: 2048 bytes */
    rctl &= ~E1000_RCTL_SZ_4096;
    rctl |= E1000_RCTL_BSEX;
    rctl &= ~E1000_RCTL_SZ_256;
    rctl &= ~E1000_RCTL_BSEX;
    rctl |= E1000_RCTL_SZ_2048;

    /* Enable Extended Status in all Receive Descriptors */
    rfctl = er32(RFCTL);
    rfctl |= E1000_RFCTL_EXTEN;
    ew32(RFCTL, rfctl);

    adapter->rx_ps_pages = 0;

    ew32(RCTL, rctl);
    /* just started the receive unit, no need to restart */
    adapter->flags &= ~FLAG_RESTART_NOW;
}

/* ---- netdev.c: e1000_configure_rx (extended descriptors) ------------------- */

static void e1000_configure_rx(struct e1000_adapter* adapter) {
    struct e1000_hw* hw = &adapter->hw;
    struct e1000_ring* rx_ring = adapter->rx_ring;
    u64 rdba;
    u32 rdlen, rctl, rxcsum, ctrl_ext;

    rdlen = rx_ring->count * sizeof(union e1000_rx_desc_extended);

    /* disable receives while setting up the descriptors */
    rctl = er32(RCTL);
    if (!(adapter->flags2 & FLAG2_NO_DISABLE_RX))
        ew32(RCTL, rctl & ~E1000_RCTL_EN);
    e1e_flush();
    usleep_range(10000, 11000);

    if (adapter->flags2 & FLAG2_DMA_BURST) {
        /* set the writeback threshold (only takes effect if the RDTR
         * is set). set GRAN=1 and write back up to 0x4 worth, and
         * enable prefetching of 0x20 Rx descriptors
         */
        ew32(RXDCTL(0), E1000_RXDCTL_DMA_BURST_ENABLE);
        ew32(RXDCTL(1), E1000_RXDCTL_DMA_BURST_ENABLE);
    }

    /* set the Receive Delay Timer Register */
    ew32(RDTR, adapter->rx_int_delay);

    /* irq moderation */
    ew32(RADV, adapter->rx_abs_int_delay);
    if ((adapter->itr_setting != 0) && (adapter->itr != 0))
        e1000e_write_itr(adapter, adapter->itr);

    ctrl_ext = er32(CTRL_EXT);
    /* Auto-Mask interrupts upon ICR access */
    ctrl_ext |= E1000_CTRL_EXT_IAME;
    ew32(IAM, 0xffffffff);
    ew32(CTRL_EXT, ctrl_ext);
    e1e_flush();

    /* Setup the HW Rx Head and Tail Descriptor Pointers and
     * the Base and Length of the Rx Descriptor Ring
     */
    rdba = rx_ring->dma;
    ew32(RDBAL(0), (rdba & 0xffffffffULL));
    ew32(RDBAH(0), (rdba >> 32));
    ew32(RDLEN(0), rdlen);
    ew32(RDH(0), 0);
    ew32(RDT(0), 0);
    rx_ring->head = adapter->hw.hw_addr + E1000_RDH(0);
    rx_ring->tail = adapter->hw.hw_addr + E1000_RDT(0);

    writel(0, rx_ring->head);
    writel(0, rx_ring->tail);

    /* Enable Receive Checksum Offload for TCP and UDP */
    rxcsum = er32(RXCSUM);
    rxcsum |= E1000_RXCSUM_TUOFL;
    ew32(RXCSUM, rxcsum);

    /* Enable Receives */
    ew32(RCTL, rctl);
}

/* ---- netdev.c: e1000_alloc_rx_buffers_ext (fixed buffers) ------------------- */

static void mos_alloc_rx_buffers(struct mos_e1000e* c, int cleaned_count) {
    struct e1000_ring* rx_ring = &c->rx_ring;
    union e1000_rx_desc_extended* rx_desc;
    unsigned int i = rx_ring->next_to_use;

    while (cleaned_count--) {
        rx_desc = E1000_RX_DESC_EXT(*rx_ring, i);
        rx_desc->read.buffer_addr = cpu_to_le64(c->rx_buf_dma + (u64)i * MOS_BUFSZ);
        rx_desc->read.reserved = 0;
        if (++i == rx_ring->count)
            i = 0;
    }
    if (rx_ring->next_to_use != i) {
        rx_ring->next_to_use = i;
        /* Force memory writes to complete before letting h/w
         * know there are new descriptors to fetch.
         */
        wmb();
        writel(i, rx_ring->tail);
    }
}

/* ---- netdev.c: e1000_clean_rx_irq ------------------------------------------- */

static void e1000_clean_rx_irq(struct mos_e1000e* c) {
    struct e1000_adapter* adapter = &c->adapter;
    struct e1000_ring* rx_ring = adapter->rx_ring;
    union e1000_rx_desc_extended* rx_desc;
    u32 length, staterr;
    unsigned int i;
    int cleaned_count = 0;

    i = rx_ring->next_to_clean;
    rx_desc = E1000_RX_DESC_EXT(*rx_ring, i);
    staterr = le32_to_cpu(rx_desc->wb.upper.status_error);

    while (staterr & E1000_RXD_STAT_DD) {
        dma_rmb(); /* read descriptor and rx_buffer_info after status DD */
        length = le16_to_cpu(rx_desc->wb.upper.length);
        const u8* data = c->rx_buf + (u64)i * MOS_BUFSZ;

        /* !EOP means multiple descriptors were used to store a single
         * packet (a long frame with RCTL.LPE): gather it, and toss one
         * that would not fit
         */
        if (adapter->flags2 & FLAG2_IS_DISCARDING) {
            if (staterr & E1000_RXD_STAT_EOP)
                adapter->flags2 &= ~FLAG2_IS_DISCARDING;
            mos_linux_netif_rx_dropped(c->nif);
        } else if (c->rx_long_len + length > sizeof g_rx_long) {
            c->rx_long_len = 0;
            if (!(staterr & E1000_RXD_STAT_EOP))
                adapter->flags2 |= FLAG2_IS_DISCARDING;
            mos_linux_netif_rx_dropped(c->nif);
        } else if (!(staterr & E1000_RXD_STAT_EOP)) {
            memcpy(g_rx_long + c->rx_long_len, data, length);
            c->rx_long_len += length;
        } else if (unlikely(staterr & E1000_RXDEXT_ERR_FRAME_ERR_MASK)) {
            c->rx_long_len = 0;
            mos_linux_netif_rx_dropped(c->nif);
        } else {
            if (c->rx_long_len) {
                memcpy(g_rx_long + c->rx_long_len, data, length);
                length += c->rx_long_len;
                data = g_rx_long;
                c->rx_long_len = 0;
                c->rx_jumbo++;
            }
            /* adjust length to remove Ethernet CRC */
            if (!(adapter->flags2 & FLAG2_CRC_STRIPPING))
                length -= 4;
            adapter->total_rx_bytes += length;
            adapter->total_rx_packets++;
            /* e1000_rx_checksum: the hardware checked a TCP or UDP checksum
             * and found no error (IXSM: it did not look)
             */
            int csum_ok = !(staterr & E1000_RXD_STAT_IXSM) &&
                          (staterr & (E1000_RXD_STAT_TCPCS | E1000_RXD_STAT_UDPCS)) &&
                          !(staterr & ((E1000_RXD_ERR_TCPE | E1000_RXD_ERR_IPE) << 24));
            if (csum_ok)
                c->rx_csum++;
            if (c->loopback) {
                if (length <= sizeof g_lb_frame && !memcmp(data, c->netdev.dev_addr, ETH_ALEN)) {
                    memcpy(g_lb_frame, data, length);
                    c->lb_len = length;
                    c->lb_csum = csum_ok;
                }
            } else {
                mos_linux_netif_receive_csum(c->nif, data, length, csum_ok);
            }
        }

        cleaned_count++;
        if (++i == rx_ring->count)
            i = 0;
        rx_ring->next_to_clean = i;

        /* return some buffers to hardware, one at a time is too slow */
        if (cleaned_count >= E1000_RX_BUFFER_WRITE) {
            mos_alloc_rx_buffers(c, cleaned_count);
            cleaned_count = 0;
        }

        rx_desc = E1000_RX_DESC_EXT(*rx_ring, i);
        staterr = le32_to_cpu(rx_desc->wb.upper.status_error);
    }

    if (cleaned_count)
        mos_alloc_rx_buffers(c, cleaned_count);
}

/* ---- netdev.c: e1000e_has_link / watchdog link check ------------------------ */

static void mos_update_link(struct mos_e1000e* c) {
    struct e1000_adapter* adapter = &c->adapter;
    struct e1000_hw* hw = &adapter->hw;
    bool link_active = false;

    /* get_link_status is set on LSC (link status) interrupt or rx
     * sequence error interrupt (except on intr test). reset is done
     * when get_link_status is cleared
     */
    if (hw->phy.media_type == e1000_media_type_copper) {
        if (hw->mac.get_link_status) {
            s32 ret_val = hw->mac.ops.check_for_link(hw);

            link_active = !hw->mac.get_link_status && !ret_val;
        } else {
            link_active = true;
        }
    }
    if (!link_active)
        link_active = er32(STATUS) & E1000_STATUS_LU;

    if (link_active && !adapter->link_speed) {
        hw->mac.ops.get_link_up_info(hw, &adapter->link_speed, &adapter->link_duplex);
        /* e1000_watchdog_task: enable transmits in the hardware once the
         * link is up
         */
        ew32(TCTL, er32(TCTL) | E1000_TCTL_EN);
        pr_info("e1000e: link up, %u Mbps %s duplex\n", adapter->link_speed,
                adapter->link_duplex == FULL_DUPLEX ? "full" : "half");
    } else if (!link_active && adapter->link_speed) {
        adapter->link_speed = 0;
        adapter->link_duplex = 0;
        pr_info("e1000e: link down\n");
    }
    if (c->nif)
        mos_linux_netif_set_link(c->nif, link_active);
}

/* ---- netdev.c: e1000_intr (legacy INTx) ------------------------------------ */

static void e1000_intr(void* data) {
    struct mos_e1000e* c = data;
    struct e1000_adapter* adapter = &c->adapter;
    struct e1000_hw* hw = &adapter->hw;
    u32 icr;

    if (!hw->hw_addr || test_bit(__E1000_DOWN, &adapter->state))
        return;
    icr = er32(ICR);
    if (!icr)
        return; /* Not our interrupt */

    /* IMS will not auto-mask if INT_ASSERTED is not set, and if it is
     * not set, then the adapter didn't send an interrupt
     */
    if (!(icr & E1000_ICR_INT_ASSERTED))
        return;

    unsigned long flags = lock_irqsave(&c->lock);
    c->interrupts++;
    if (icr & E1000_ICR_LSC) {
        hw->mac.get_link_status = true;
        mos_update_link(c);
    }
    e1000_clean_rx_irq(c);
    unlock_irqrestore(&c->lock, flags);

    /* Interrupt Auto-Mask (IAME) masked everything on the ICR read */
    e1000_irq_enable(adapter);
}

/* Called by the MOS net thread: the interrupt fallback and the link poll that
 * replaces the upstream watchdog timer.
 */
static void mos_poll(void* data) {
    struct mos_e1000e* c = data;
    unsigned long flags = lock_irqsave(&c->lock);

    e1000_clean_rx_irq(c);
    if (c->adapter.hw.mac.get_link_status || !c->adapter.link_speed)
        mos_update_link(c);
    unlock_irqrestore(&c->lock, flags);
}

/* ---- netdev.c: e1000_xmit_frame / e1000_tx_csum / e1000_tx_queue ------------ */

/* Queue one frame. css and cso (offsets in the frame of the TCP/UDP header and
 * of its checksum field, which holds the pseudo-header sum) ask the hardware to
 * fill in the checksum; css 0 sends the frame as it is. A frame longer than a
 * buffer takes several data descriptors, EOP on the last.
 */
static int mos_xmit(struct mos_e1000e* c, const void* frame, size_t len, unsigned int css, unsigned int cso) {
    struct e1000_adapter* adapter = &c->adapter;
    struct e1000_ring* tx_ring = adapter->tx_ring;
    unsigned int i, head, used, need, ndata, k;
    unsigned int tcp = css && cso == css + 16;
    u32 lower = E1000_TXD_CMD_IFCS, upper = 0;

    if (!len || len > MOS_MAX_FRAME || (css && (css > 255 || cso > 255 || cso + 2 > len)))
        return -EINVAL;
    ndata = len <= MOS_BUFSZ ? 1 : (unsigned int)((len + MOS_BUFSZ - 1) / MOS_BUFSZ);

    unsigned long flags = lock_irqsave(&c->lock);
    int load_ctx = css && (!c->tx_ctx_valid || c->tx_css != css || c->tx_cso != cso || c->tx_tcp != tcp);
    need = ndata + (load_ctx ? 1 : 0);
    /* descriptors between TDH and TDT are the hardware's; TDT must not
     * catch up with TDH (context descriptors write back no DD bit)
     */
    i = tx_ring->next_to_use;
    head = readl(tx_ring->head);
    used = (i + tx_ring->count - head) % tx_ring->count;
    if (used + need >= tx_ring->count) {
        unlock_irqrestore(&c->lock, flags);
        return -EAGAIN;
    }

    if (load_ctx) {
        /* e1000_tx_csum: the checksum runs from tucss to the end of the
         * frame and lands at tucso; no IP header checksum
         */
        struct e1000_context_desc* context_desc = E1000_CONTEXT_DESC(*tx_ring, i);
        context_desc->lower_setup.ip_config = 0;
        context_desc->upper_setup.tcp_fields.tucss = (u8)css;
        context_desc->upper_setup.tcp_fields.tucso = (u8)cso;
        context_desc->upper_setup.tcp_fields.tucse = 0;
        context_desc->tcp_seg_setup.data = 0;
        context_desc->cmd_and_length = cpu_to_le32(E1000_TXD_CMD_DEXT | (tcp ? E1000_TXD_CMD_TCP : 0));
        c->tx_ctx_valid = 1;
        c->tx_css = css;
        c->tx_cso = cso;
        c->tx_tcp = tcp;
        if (++i == tx_ring->count)
            i = 0;
    }
    if (css) {
        lower |= E1000_TXD_CMD_DEXT | E1000_TXD_DTYP_D;
        upper |= E1000_TXD_POPTS_TXSM << 8;
        c->tx_csum++;
    }

    const u8* src = frame;
    size_t left = len;
    for (k = 0; k < ndata; k++) {
        struct e1000_tx_desc* tx_desc = E1000_TX_DESC(*tx_ring, i);
        size_t n = left < MOS_BUFSZ ? left : MOS_BUFSZ;
        u8* buf = c->tx_buf + (u64)i * MOS_BUFSZ;
        memcpy(buf, src, n);
        /* The minimum packet size with TCTL.PSP set is 17 bytes so
         * pad here to the Ethernet minimum like the upstream skb_put_padto
         */
        if (len < ETH_ZLEN) {
            memset(buf + n, 0, ETH_ZLEN - n);
            n = ETH_ZLEN;
        }
        tx_desc->buffer_addr = cpu_to_le64(c->tx_buf_dma + (u64)i * MOS_BUFSZ);
        tx_desc->upper.data = cpu_to_le32(upper);
        tx_desc->lower.data = cpu_to_le32((k == ndata - 1 ? lower | adapter->txd_cmd : lower) | (u32)n);
        src += n;
        left -= n < left ? n : left;
        if (++i == tx_ring->count)
            i = 0;
    }
    if (ndata > 1)
        c->tx_jumbo++;
    tx_ring->next_to_use = i;

    /* Force memory writes to complete before letting h/w
     * know there are new descriptors to fetch.
     */
    wmb();
    writel(i, tx_ring->tail);
    adapter->total_tx_bytes += len;
    adapter->total_tx_packets++;
    unlock_irqrestore(&c->lock, flags);
    return 0;
}

static int e1000_xmit_frame(void* data, const void* frame, size_t len) {
    return mos_xmit(data, frame, len, 0, 0);
}

static int e1000_xmit_frame_csum(void* data, const void* frame, size_t len, unsigned int css, unsigned int cso) {
    return mos_xmit(data, frame, len, css, cso);
}

/* ---- netdev.c: e1000_change_mtu --------------------------------------------- */

/* Upstream resets the adapter; here the receive unit pauses while long packet
 * receive and the flow control thresholds (e1000e_reset) follow the new size.
 */
static int e1000_change_mtu(void* data, unsigned int new_mtu) {
    struct mos_e1000e* c = data;
    struct e1000_adapter* adapter = &c->adapter;
    struct e1000_hw* hw = &adapter->hw;
    struct e1000_fc_info* fc = &hw->fc;
    u32 rctl, max_frame = new_mtu + VLAN_ETH_HLEN + ETH_FCS_LEN, pba = adapter->pba;
    u16 hwm;

    if (new_mtu < 68 || new_mtu > MOS_MAX_MTU)
        return -EINVAL;
    unsigned long flags = lock_irqsave(&c->lock);
    rctl = er32(RCTL);
    ew32(RCTL, rctl & ~E1000_RCTL_EN);
    e1e_flush();
    c->netdev.mtu = new_mtu;
    adapter->max_frame_size = max_frame;
    if (new_mtu > ETH_DATA_LEN)
        rctl |= E1000_RCTL_LPE;
    else
        rctl &= ~E1000_RCTL_LPE;
    hwm = min(((pba << 10) * 9 / 10), ((pba << 10) - max_frame));
    fc->high_water = hwm & E1000_FCRTH_RTH;
    fc->low_water = fc->high_water - 8;
    e1000e_set_fc_watermarks(hw);
    ew32(RCTL, rctl);
    unlock_irqrestore(&c->lock, flags);
    return 0;
}

/* ---- netdev.c: e1000e_reset (82574 path) ------------------------------------ */

void e1000e_reset(struct e1000_adapter* adapter) {
    struct e1000_mac_info* mac = &adapter->hw.mac;
    struct e1000_fc_info* fc = &adapter->hw.fc;
    struct e1000_hw* hw = &adapter->hw;
    u32 pba = adapter->pba;
    u16 hwm;

    /* reset Packet Buffer Allocation to default */
    ew32(PBA, pba);

    /* flow control settings: the high water mark is the lower of
     * - 90% of the Rx FIFO size, and
     * - the full Rx FIFO size minus one full frame
     */
    if (adapter->flags & FLAG_DISABLE_FC_PAUSE_TIME)
        fc->pause_time = 0xFFFF;
    else
        fc->pause_time = E1000_FC_PAUSE_TIME;
    fc->send_xon = true;
    fc->current_mode = fc->requested_mode;

    hwm = min(((pba << 10) * 9 / 10), ((pba << 10) - adapter->max_frame_size));
    fc->high_water = hwm & E1000_FCRTH_RTH; /* 8-byte granularity */
    fc->low_water = fc->high_water - 8;

    /* Allow time for pending master requests to run */
    mac->ops.reset_hw(hw);

    /* For parts with AMT enabled, let the firmware know
     * that the network interface is in control
     */
    if (adapter->flags & FLAG_HAS_AMT)
        e1000e_get_hw_control(adapter);

    ew32(WUC, 0);

    if (mac->ops.init_hw(hw))
        pr_err("e1000e: Hardware Error\n");

    /* Enable h/w to recognize an 802.1Q VLAN Ethernet packet */
    ew32(VET, ETH_P_8021Q);

    e1000e_reset_adaptive(hw);

    e1000_get_phy_info(hw);

    if ((adapter->flags & FLAG_HAS_SMART_POWER_DOWN) && !(adapter->flags & FLAG_SMART_POWER_DOWN)) {
        u16 phy_data = 0;
        /* speed up time to link by disabling smart power down, ignore
         * the return value of this function because there is nothing
         * different we would do if it failed
         */
        e1e_rphy(hw, IGP02E1000_PHY_POWER_MGMT, &phy_data);
        phy_data &= ~IGP02E1000_PM_SPD;
        e1e_wphy(hw, IGP02E1000_PHY_POWER_MGMT, phy_data);
    }
}

void e1000e_power_up_phy(struct e1000_adapter* adapter) {
    if (adapter->hw.phy.ops.power_up)
        adapter->hw.phy.ops.power_up(&adapter->hw);

    adapter->hw.mac.ops.setup_link(&adapter->hw);
}

/* ---- netdev.c: e1000_probe + e1000_sw_init + e1000e_open -------------------- */

static const u16 mos_e1000e_ids[] = { E1000_DEV_ID_82574L, E1000_DEV_ID_82574LA };

void mos_e1000e_init(void) {
    struct mos_e1000e* c = &g_card;
    struct e1000_adapter* adapter = &c->adapter;
    struct e1000_hw* hw = &adapter->hw;
    const struct e1000_info* ei = &e1000_82574_info;
    u16 device;
    s32 ret_val;
    int i;

    c->pdev.mos = mos_linux_pci_find(PCI_VENDOR_ID_INTEL, mos_e1000e_ids, ARRAY_SIZE(mos_e1000e_ids), &device);
    if (!c->pdev.mos)
        return;
    c->pdev.vendor = PCI_VENDOR_ID_INTEL;
    c->pdev.device = device;
    mos_linux_pci_enable(c->pdev.mos);

    adapter->netdev = &c->netdev;
    adapter->pdev = &c->pdev;
    adapter->ei = ei;
    adapter->pba = ei->pba;
    adapter->flags = ei->flags;
    adapter->flags2 = ei->flags2;
    adapter->hw.adapter = adapter;
    adapter->hw.mac.type = ei->mac;
    adapter->max_hw_frame_size = ei->max_hw_frame_size;
    adapter->msg_enable = 0;
    c->netdev.mtu = ETH_DATA_LEN;
    c->netdev.priv = adapter;

    u64 mmio_len;
    u64 mmio_start = mos_linux_pci_bar(c->pdev.mos, 0, &mmio_len);
    adapter->hw.hw_addr = mos_linux_ioremap(mmio_start, mmio_len);
    if (!adapter->hw.hw_addr)
        return;

    /* e1000e_check_options (param.c) defaults */
    adapter->tx_int_delay = 8;
    adapter->tx_abs_int_delay = 32;
    adapter->rx_int_delay = 0;
    adapter->rx_abs_int_delay = 8;
    adapter->itr_setting = 3;
    adapter->itr = 20000;
    adapter->flags2 |= FLAG2_CRC_STRIPPING | FLAG2_DFLT_CRC_STRIPPING;

    /* e1000_sw_init */
    adapter->rx_buffer_len = VLAN_ETH_FRAME_LEN + ETH_FCS_LEN;
    adapter->max_frame_size = c->netdev.mtu + VLAN_ETH_HLEN + ETH_FCS_LEN;
    adapter->min_frame_size = ETH_ZLEN + ETH_FCS_LEN;
    adapter->tx_ring_count = MOS_TXD;
    adapter->rx_ring_count = MOS_RXD;
    adapter->int_mode = E1000E_INT_MODE_LEGACY;
    adapter->tx_ring = &c->tx_ring;
    adapter->rx_ring = &c->rx_ring;
    c->tx_ring.adapter = adapter;
    c->rx_ring.adapter = adapter;
    /* Explicitly disable IRQ since the NIC can be in any state. */
    e1000_irq_disable(adapter);
    set_bit(__E1000_DOWN, &adapter->state);

    memcpy(&hw->mac.ops, ei->mac_ops, sizeof(hw->mac.ops));
    memcpy(&hw->nvm.ops, ei->nvm_ops, sizeof(hw->nvm.ops));
    memcpy(&hw->phy.ops, ei->phy_ops, sizeof(hw->phy.ops));

    if (ei->get_variants(adapter)) {
        pr_err("e1000e: get_variants failed\n");
        return;
    }

    hw->mac.ops.get_bus_info(&adapter->hw);

    adapter->hw.phy.autoneg_wait_to_complete = 0;

    /* Copper options */
    if (adapter->hw.phy.media_type == e1000_media_type_copper) {
        adapter->hw.phy.mdix = AUTO_ALL_MODES;
        adapter->hw.phy.disable_polarity_correction = 0;
        adapter->hw.phy.ms_type = e1000_ms_hw_default;
    }

    if (hw->phy.ops.check_reset_block && hw->phy.ops.check_reset_block(hw))
        pr_info("e1000e: PHY reset is blocked due to SOL/IDER session.\n");

    if (e1000e_enable_mng_pass_thru(&adapter->hw))
        adapter->flags |= FLAG_MNG_PT_ENABLED;

    /* before reading the NVM, reset the controller to
     * put the device in a known good starting state
     */
    adapter->hw.mac.ops.reset_hw(&adapter->hw);

    /* systems with ASPM and others may see the checksum fail on the first
     * attempt. Let's give it a few tries
     */
    for (i = 0;; i++) {
        if (e1000_validate_nvm_checksum(&adapter->hw) >= 0)
            break;
        if (i == 2) {
            pr_err("e1000e: The NVM Checksum Is Not Valid\n");
            return;
        }
    }

    /* copy the MAC address */
    if (e1000e_read_mac_addr(&adapter->hw))
        pr_err("e1000e: NVM Read Error while reading MAC address\n");

    memcpy(c->netdev.dev_addr, adapter->hw.mac.addr, ETH_ALEN);

    if (!is_valid_ether_addr(c->netdev.dev_addr)) {
        pr_err("e1000e: Invalid MAC Address\n");
        return;
    }

    /* Initialize link parameters. User can change them with ethtool */
    adapter->hw.mac.autoneg = 1;
    adapter->fc_autoneg = true;
    adapter->hw.fc.requested_mode = e1000_fc_default;
    adapter->hw.fc.current_mode = e1000_fc_default;
    adapter->hw.phy.autoneg_advertised = 0x2f;

    /* save off EEPROM version number */
    ret_val = e1000_read_nvm(&adapter->hw, 5, 1, &adapter->eeprom_vers);
    if (ret_val)
        adapter->eeprom_vers = 0;

    /* reset the hardware with the new settings */
    e1000e_reset(adapter);

    /* If the controller has AMT, do not set DRV_LOAD until the interface
     * is up.  For all other cases, let the f/w know that the h/w is now
     * under the control of the driver.
     */
    if (!(adapter->flags & FLAG_HAS_AMT))
        e1000e_get_hw_control(adapter);

    /* e1000e_setup_tx_resources / e1000e_setup_rx_resources: rings and
     * fixed 2 KiB copy buffers in physically contiguous memory
     */
    c->tx_ring.count = MOS_TXD;
    c->tx_ring.size = MOS_TXD * sizeof(struct e1000_tx_desc);
    c->tx_ring.desc = mos_linux_dma_alloc(c->tx_ring.size, &c->tx_ring.dma);
    c->rx_ring.count = MOS_RXD;
    c->rx_ring.size = MOS_RXD * sizeof(union e1000_rx_desc_extended);
    c->rx_ring.desc = mos_linux_dma_alloc(c->rx_ring.size, &c->rx_ring.dma);
    c->tx_buf = mos_linux_dma_alloc(MOS_TXD * MOS_BUFSZ, &c->tx_buf_dma);
    c->rx_buf = mos_linux_dma_alloc(MOS_RXD * MOS_BUFSZ, &c->rx_buf_dma);
    if (!c->tx_ring.desc || !c->rx_ring.desc || !c->tx_buf || !c->rx_buf) {
        pr_err("e1000e: out of memory for rings\n");
        return;
    }

    /* e1000e_open -> e1000_configure + e1000e_up */
    e1000e_power_up_phy(adapter);
    e1000_configure_tx(adapter);
    e1000_setup_rctl(adapter);
    e1000_configure_rx(adapter);
    mos_alloc_rx_buffers(c, MOS_RXD - 1);

    hw->mac.get_link_status = true;
    clear_bit(__E1000_DOWN, &adapter->state);

    c->nif = mos_linux_netif_register("eth0", c->netdev.dev_addr, e1000_xmit_frame, mos_poll, c);
    if (c->nif)
        mos_linux_netif_set_offload(c->nif, e1000_xmit_frame_csum, e1000_change_mtu, MOS_MAX_MTU,
                                    MOS_LINUX_NETIF_TX_CSUM | MOS_LINUX_NETIF_RX_CSUM);
    if (mos_linux_request_irq(c->pdev.mos, e1000_intr, c))
        pr_warn("e1000e: no INTx line, polling only\n");
    e1000_irq_enable(adapter);
    /* fire a link status change interrupt to start the link check */
    ew32(ICS, E1000_ICS_LSC);

    pr_info("e1000e: 82574L %04x:%04x %02x:%02x:%02x:%02x:%02x:%02x, irq %u, NVM v%x, bus width x%d\n",
            c->pdev.vendor, c->pdev.device, c->netdev.dev_addr[0], c->netdev.dev_addr[1],
            c->netdev.dev_addr[2], c->netdev.dev_addr[3], c->netdev.dev_addr[4], c->netdev.dev_addr[5],
            mos_linux_pci_irq(c->pdev.mos), adapter->eeprom_vers, hw->bus.width);
}

/* Read-only state for the kernel tests (linux_e1000e_tests.cpp). */
int mos_e1000e_present(void) { return g_card.nif != NULL; }
unsigned int mos_e1000e_link_speed(void) { return g_card.adapter.link_speed; }
unsigned long mos_e1000e_rx_packets(void) { return g_card.adapter.total_rx_packets; }
unsigned long mos_e1000e_tx_packets(void) { return g_card.adapter.total_tx_packets; }
int mos_e1000e_phy_id(unsigned int* id) {
    *id = g_card.adapter.hw.phy.id;
    return g_card.adapter.hw.phy.type;
}
unsigned long mos_e1000e_interrupts(void) { return g_card.interrupts; }
void mos_e1000e_offload_stats(unsigned long out[4]) {
    out[0] = g_card.tx_csum;
    out[1] = g_card.rx_csum;
    out[2] = g_card.tx_jumbo;
    out[3] = g_card.rx_jumbo;
}
/* MAC loopback (RCTL.LBM_MAC): transmitted frames come straight back; those to
 * our own address are kept for mos_e1000e_captured and the rest are dropped.
 */
void mos_e1000e_loopback(int on) {
    struct mos_e1000e* c = &g_card;
    struct e1000_hw* hw = &c->adapter.hw;
    unsigned long flags = lock_irqsave(&c->lock);
    u32 rctl = er32(RCTL) & ~E1000_RCTL_LBM_TCVR; /* both loopback bits */
    ew32(RCTL, on ? rctl | E1000_RCTL_LBM_MAC : rctl);
    c->loopback = on;
    c->lb_len = 0;
    unlock_irqrestore(&c->lock, flags);
}
/* The frame captured in loopback (its length, 0 if none yet) and whether the
 * hardware vouched for its checksum; taking it makes room for the next.
 */
unsigned int mos_e1000e_captured(void* buf, unsigned int max, int* csum_ok) {
    struct mos_e1000e* c = &g_card;
    unsigned long flags = lock_irqsave(&c->lock);
    unsigned int n = c->lb_len;
    if (n)
        memcpy(buf, g_lb_frame, n < max ? n : max);
    *csum_ok = c->lb_csum;
    c->lb_len = 0;
    unlock_irqrestore(&c->lock, flags);
    return n;
}
