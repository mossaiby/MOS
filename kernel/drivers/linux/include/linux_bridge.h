// MOS-side services exported to Linux-derived drivers (implemented in
// kernel/drivers/linux_bridge.cpp). This header is MOS code and carries no Linux
// code; it is the only interface between the GPL-2.0 driver objects and the kernel.
#ifndef MOS_LINUX_BRIDGE_H
#define MOS_LINUX_BRIDGE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void mos_linux_udelay(unsigned long us);
void mos_linux_msleep(unsigned long ms);
unsigned long mos_linux_jiffies(void);
void mos_linux_log(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

// PCI. A handle is an opaque pointer to the MOS dev::pci::Device.
void* mos_linux_pci_find(uint16_t vendor, const uint16_t* devices, int ndevices, uint16_t* found_device);
void mos_linux_pci_enable(void* pdev);
uint64_t mos_linux_pci_bar(void* pdev, int bar, uint64_t* size);
uint8_t mos_linux_pci_irq(void* pdev);
uint8_t mos_linux_pci_func(void* pdev);
uint32_t mos_linux_pci_read32(void* pdev, uint8_t off);
void mos_linux_pci_write16(void* pdev, uint8_t off, uint16_t v);
uint16_t mos_linux_pci_read16(void* pdev, uint8_t off);
uint8_t mos_linux_pci_find_cap(void* pdev, uint8_t cap);
int mos_linux_request_irq(void* pdev, void (*handler)(void* ctx), void* ctx);

// Memory.
void* mos_linux_ioremap(uint64_t phys, uint64_t size);
void* mos_linux_dma_alloc(size_t size, uint64_t* phys); // zeroed, physically contiguous, page aligned

// Networking. The driver registers one interface and hands received frames up.
typedef int (*mos_linux_xmit_fn)(void* ctx, const void* frame, size_t len);
typedef void (*mos_linux_poll_fn)(void* ctx);
void* mos_linux_netif_register(const char* name, const uint8_t mac[6], mos_linux_xmit_fn xmit,
                               mos_linux_poll_fn poll, void* ctx);
void mos_linux_netif_receive(void* nif, const void* frame, size_t len);
// csum_ok: the hardware checked the frame's TCP or UDP checksum and found it right.
void mos_linux_netif_receive_csum(void* nif, const void* frame, size_t len, int csum_ok);
// Offloads after registration: xmit_csum sends a frame whose TCP/UDP checksum (the field at
// frame offset cso, holding the pseudo-header sum, summed from offset css to the end) the
// hardware fills in; set_mtu changes the link MTU up to max_mtu.
#define MOS_LINUX_NETIF_TX_CSUM 1
#define MOS_LINUX_NETIF_RX_CSUM 2
typedef int (*mos_linux_xmit_csum_fn)(void* ctx, const void* frame, size_t len, unsigned int css, unsigned int cso);
typedef int (*mos_linux_mtu_fn)(void* ctx, unsigned int mtu);
void mos_linux_netif_set_offload(void* nif, mos_linux_xmit_csum_fn xmit_csum, mos_linux_mtu_fn set_mtu,
                                 unsigned int max_mtu, unsigned int features);
void mos_linux_netif_set_link(void* nif, int up);
void mos_linux_netif_rx_dropped(void* nif);

#ifdef __cplusplus
}
#endif
#endif
