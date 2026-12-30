#!/usr/bin/env python3
"""Write a flattened device tree (DTB) for the boards MOS knows, without needing dtc.

  mkdtb.py rpi3 OUT.dtb [--mem-mb N] [--bootargs "..."]
  mkdtb.py lt29i OUT.dtb

The LT29i (Sony Xperia TX, MSM8960) tree is for its bootloader, which passes ATAGs instead of a
device tree: the kernel takes the memory map, command line and RAM disk from the ATAGs and the
devices from this tree (compatible strings and addresses as in Linux's qcom-msm8960.dtsi).

The Raspberry Pi 3 tree follows the layout of the firmware's bcm2710-rpi-3-b.dtb (bus
addresses translated through /soc ranges, the BCM2836 local and BCM2835 ARM interrupt
controllers, spin-table CPUs), so the kernel takes the same paths with either.
"""
import argparse
import struct

FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_END = 1, 2, 3, 9


class Node:
    def __init__(self, name, **props):
        self.name, self.props, self.children = name, [], []
        for k, v in props.items():
            self.prop(k if k == 'device_type' else k.replace('_', '-'), v)

    def prop(self, name, value):
        self.props.append((name, value))
        return self

    def add(self, *nodes):
        self.children.extend(nodes)
        return self


def u32s(*vals):
    return b''.join(struct.pack('>I', v) for v in vals)


def encode(v):
    if v is None or v is True:    # before int: bool is an int subclass
        return b''
    if isinstance(v, bytes):
        return v
    if isinstance(v, str):
        return v.encode() + b'\0'
    if isinstance(v, list) and v and isinstance(v[0], str):
        return b''.join(s.encode() + b'\0' for s in v)
    if isinstance(v, int):
        return u32s(v)
    if isinstance(v, (list, tuple)):
        return u32s(*v)
    raise TypeError(v)


def build(root, reserve):
    strings, offsets, struct_ = bytearray(), {}, bytearray()

    def stroff(name):
        if name not in offsets:
            offsets[name] = len(strings)
            strings.extend(name.encode() + b'\0')
        return offsets[name]

    def pad():
        while len(struct_) % 4:
            struct_.append(0)

    def emit(n):
        struct_.extend(u32s(FDT_BEGIN_NODE))
        struct_.extend(n.name.encode() + b'\0')
        pad()
        for name, value in n.props:
            data = encode(value)
            struct_.extend(u32s(FDT_PROP, len(data), stroff(name)))
            struct_.extend(data)
            pad()
        for c in n.children:
            emit(c)
        struct_.extend(u32s(FDT_END_NODE))

    emit(root)
    struct_.extend(u32s(FDT_END))
    rsv = b''.join(struct.pack('>QQ', a, s) for a, s in reserve) + struct.pack('>QQ', 0, 0)
    off_rsv = 40
    off_struct = off_rsv + len(rsv)
    off_strings = off_struct + len(struct_)
    total = off_strings + len(strings)
    total = (total + 7) & ~7
    hdr = u32s(0xD00DFEED, total, off_struct, off_strings, off_rsv, 17, 16, 0, len(strings), len(struct_))
    blob = hdr + rsv + bytes(struct_) + bytes(strings)
    return blob + b'\0' * (total - len(blob))


def rpi3(mem_mb, bootargs):
    L1, ARMCTL = 1, 2   # phandles
    cpus = Node('cpus', **{'#address-cells': 1, '#size-cells': 0})
    for i in range(4):
        cpus.add(Node(f'cpu@{i}', device_type='cpu', compatible='arm,cortex-a53', reg=i,
                      enable_method='spin-table', cpu_release_addr=[0, 0xD8 + 8 * i]))
    soc = Node('soc', compatible='simple-bus', **{'#address-cells': 1, '#size-cells': 1})
    soc.prop('ranges', [0x7E000000, 0x3F000000, 0x01000000, 0x40000000, 0x40000000, 0x00001000])
    soc.add(
        Node('local_intc@40000000', compatible='brcm,bcm2836-l1-intc', reg=[0x40000000, 0x100],
             interrupt_controller=True, **{'#interrupt-cells': 2}, interrupt_parent=L1, phandle=L1),
        Node('interrupt-controller@7e00b200', compatible='brcm,bcm2836-armctrl-ic', reg=[0x7E00B200, 0x200],
             interrupt_controller=True, **{'#interrupt-cells': 2}, interrupt_parent=L1, interrupts=[8, 4],
             phandle=ARMCTL),
        Node('watchdog@7e100000', compatible='brcm,bcm2835-pm-wdt', reg=[0x7E100000, 0x114]),
        Node('mailbox@7e00b880', compatible='brcm,bcm2835-mbox', reg=[0x7E00B880, 0x40], interrupts=[0, 1]),
        Node('gpio@7e200000', compatible='brcm,bcm2835-gpio', reg=[0x7E200000, 0xB4]),
        Node('serial@7e201000', compatible=['arm,pl011', 'arm,primecell'], reg=[0x7E201000, 0x200],
             interrupts=[2, 25]),
        Node('serial@7e215040', compatible='brcm,bcm2835-aux-uart', reg=[0x7E215040, 0x40], interrupts=[1, 29]),
        Node('mmc@7e300000', compatible='brcm,bcm2835-sdhci', reg=[0x7E300000, 0x100], interrupts=[2, 30]),
        Node('usb@7e980000', compatible='brcm,bcm2835-usb', reg=[0x7E980000, 0x10000], interrupts=[1, 9]),
    )
    root = Node('', compatible=['raspberrypi,3-model-b', 'brcm,bcm2837'], model='Raspberry Pi 3 Model B',
                interrupt_parent=ARMCTL, **{'#address-cells': 1, '#size-cells': 1})
    root.add(
        Node('aliases', serial0='/soc/serial@7e215040', serial1='/soc/serial@7e201000'),
        Node('chosen', bootargs=bootargs, stdout_path='serial0:115200n8'),
        Node('memory@0', device_type='memory', reg=[0, mem_mb << 20]),
        cpus,
        Node('timer', compatible='arm,armv7-timer', interrupt_parent=L1,
             interrupts=[0, 4, 1, 4, 3, 4, 2, 4], always_on=True),
        soc,
    )
    return build(root, [(0, 0x1000)])


def lt29i():
    GIC = 1
    cpus = Node('cpus', **{'#address-cells': 1, '#size-cells': 0})
    cpus.add(Node('cpu@0', device_type='cpu', compatible='qcom,krait', reg=0))   # CPU 1: later (SCM)
    soc = Node('soc', compatible='simple-bus', ranges=True, **{'#address-cells': 1, '#size-cells': 1})
    soc.add(
        Node('interrupt-controller@2000000', compatible=['qcom,msm-qgic2', 'arm,cortex-a15-gic'],
             reg=[0x02000000, 0x1000, 0x02002000, 0x1000], interrupt_controller=True,
             **{'#interrupt-cells': 3}, phandle=GIC),
        # GPT (32768 Hz) at +0x04, DGT (27 MHz / 4) at +0x24, banked per CPU; CPU 0's view at +0x80000
        Node('timer@200a000', compatible=['qcom,kpss-timer', 'qcom,msm-timer'], reg=[0x0200a000, 0x100],
             interrupts=[1, 1, 0x301, 1, 2, 0x301], clock_frequency=[27000000, 32768], cpu_offset=0x80000),
        Node('ssbi@500000', compatible='qcom,ssbi', reg=[0x00500000, 0x1000], qcom_controller_type='pmic-arbiter')
            .add(Node('pmic', compatible='qcom,pm8921')),
    )
    root = Node('', compatible=['sony,lt29i', 'qcom,msm8960'], model='Sony Xperia TX (LT29i)',
                interrupt_parent=GIC, **{'#address-cells': 1, '#size-cells': 1})
    # the RAM the phone's Linux 3.4 kernel saw (docs/ARMV7.md), in case the ATAGs give none
    mem = [0x80200000, 0x08c00000, 0x90000000, 0x0fe00000, 0xa0000000, 0x04000000,
           0xa4100000, 0x1a800000, 0xbff00000, 0x00100000]
    root.add(Node('chosen', bootargs=''), Node('memory@80200000', device_type='memory', reg=mem), cpus, soc)
    return build(root, [])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('board', choices=['rpi3', 'lt29i'])
    ap.add_argument('out')
    ap.add_argument('--mem-mb', type=int, default=948)   # 1 GiB minus the firmware's default GPU split
    ap.add_argument('--bootargs', default='')
    a = ap.parse_args()
    with open(a.out, 'wb') as f:
        f.write(rpi3(a.mem_mb, a.bootargs) if a.board == 'rpi3' else lt29i())


if __name__ == '__main__':
    main()
