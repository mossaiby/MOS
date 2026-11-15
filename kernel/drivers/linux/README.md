# Linux-derived drivers (GPL-2.0)

Everything under this directory is derived from the Linux kernel and is licensed
under GPL-2.0 (`GPL-2.0` here holds the licence text, `COPYING` the Linux notice).
A MOS kernel that links these objects is a GPL-2.0 combined work.

- `e1000e/upstream/`: unmodified files from Linux 6.12.113
  `drivers/net/ethernet/intel/e1000e` (82571/82574 hardware layer).
- `e1000e/mos_netdev.c`: MOS replacement for `netdev.c` (translated probe, reset,
  ring, interrupt and transmit code).
- `include/`: the compatibility layer (`linuxcompat.h`, empty `linux/*.h` stubs)
  and `linux_bridge.h`, the `extern "C"` interface to MOS
  (implemented by MOS code in `kernel/drivers/linux_bridge.cpp`).

See `docs/DRIVERS.md`, "Adapted driver: Intel e1000e", for the API mapping and
how to build MOS without this directory.
