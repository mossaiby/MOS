# MOS build. Run inside WSL (or any Linux):
#
#   make [ARCH=<arch>] [MACHINE=<machine>] [BUILD=debug|release] [target]
#
# Platforms (ARCH-MACHINE):  x86_64-pc (default), aarch64-virt, aarch64-rpi3
#   make platforms    list them
#
# Targets, the same on every platform:
#   all / image       the bootable disk image  build/<arch>-<build>/<machine>/mos.img
#   kernel            the kernel binary
#   rootfs            the root file system (MOSFS)
#   sdk               headers, libraries and compiler wrappers in sdk/ (sdk/lib/<arch>)
#   run               boot the image in QEMU: a window, and the serial console on this terminal
#   run-headless      the same without a window
#   debug             run, halted for gdb on :1234
#   test              build and run the automated tests for this platform
#   test-all          the tests on every platform
#   man-check         check that every libc function, program and system call has a man page
#   clean             remove build/
# Each platform may add its own (x86_64-pc: run-virtio, run-ahci, run-uefi).
#
# Layout: kernel/arch/<arch>, boot/<arch>, libc/arch/<arch>, mk/arch/<arch>.mk (toolchain and
# arch-specific rules), mk/platform/<arch>-<machine>.mk (images and QEMU machine).

ARCH     ?= x86_64
BUILD    ?= debug
VBE      ?= 1024x768
SMP      ?= 4
MEM      ?= 512M
SWAP_MB  ?= 16
# GCC=1 adds GNU binutils and GCC for MOS under /usr (build them first with make toolchain,
# see toolchain/README); the image then defaults to 320 MB
GCC      ?= 0
IMG_MB   ?= $(if $(filter 1,$(GCC)),320,96)
TC_WORK  ?= build/$(if $(filter aarch64,$(ARCH)),toolchain-aarch64,toolchain)
GCC_ROOT ?= $(TC_WORK)/native/root
FS_MB    := $(shell echo $$(( $(IMG_MB) - 8 - $(SWAP_MB) )))
SWAP_SECTORS := $(shell echo $$(( $(SWAP_MB) * 2048 )))

ARCHES   := $(patsubst mk/arch/%.mk,%,$(wildcard mk/arch/*.mk))
ifeq ($(filter $(ARCH),$(ARCHES)),)
  $(error unknown ARCH '$(ARCH)'; known: $(ARCHES))
endif

OUT      := build/$(ARCH)-$(BUILD)
UEFI_DIR := $(OUT)/boot/uefi
PY       := python3

ifeq ($(BUILD),release)
  OPT := -O2 -DNDEBUG
else
  OPT := -O1 -g -DMOS_DEBUG
endif

# kernel objects must be known before the arch file's link rules are read
# ARM architectures (aarch64, armv7) also build the code they share in kernel/arch/arm
ARCH_FAMILY := $(if $(filter aarch64 armv7,$(ARCH)),arm)
KERNEL_SRC_ALL := $(shell find kernel -name '*.cpp' \( -not -path 'kernel/arch/*' -o -path 'kernel/arch/$(ARCH)/*' \
                  $(if $(ARCH_FAMILY),-o -path 'kernel/arch/$(ARCH_FAMILY)/*') \) | sort)
KERNEL_ASM_ALL := $(sort $(wildcard kernel/arch/$(ARCH)/*.asm kernel/arch/$(ARCH)/*.S))
COMMON_C   := common/format.c common/string.c
FSX_C      := common/fsx.c common/fsx_fat.c common/fsx_ext.c common/fsx_ntfs.c
KCOMMON_C  := $(COMMON_C) common/mosfs_core.c $(FSX_C)
# Linux-derived drivers (GPL-2.0, see docs/DRIVERS.md): C sources under kernel/drivers/linux,
# built against the MOS compatibility layer (linuxcompat.h, force-included).
LINUX_C_ALL := $(shell find kernel/drivers/linux -name '*.c' | sort)

# `make` alone builds the image: the files included below define rules before `all`
.DEFAULT_GOAL := all

# the architecture: toolchain, flags, the kernel link and boot loader rules
include mk/arch/$(ARCH).mk

MACHINE  ?= $(DEFAULT_MACHINE)
ifeq ($(filter $(MACHINE),$(MACHINES)),)
  $(error unknown MACHINE '$(MACHINE)' for $(ARCH); known: $(MACHINES))
endif
PLATFORM := $(ARCH)-$(MACHINE)
POUT     := $(OUT)/$(MACHINE)
IMAGE    := $(POUT)/mos.img
TEST_IMAGE := $(POUT)/mos-test.img
# SPLASH=0: the image boots showing the kernel log instead of the splash screen (the boot
# option splash=0, in BOOT.CFG on PCs and on the kernel command line on ARM). Kept in
# $(SPLASH_OPT), so the boot files are made again when it changes.
SPLASH   ?= 1
NOSPLASH := $(filter 0,$(SPLASH))
SPLASH_OPT := $(POUT)/splash.opt
$(shell mkdir -p $(POUT) && (echo $(SPLASH) | cmp -s - $(SPLASH_OPT) || echo $(SPLASH) > $(SPLASH_OPT)))

KERNEL_CXX := $(filter-out $(KERNEL_EXCLUDE),$(KERNEL_SRC_ALL))
KERNEL_ASM := $(filter-out $(KERNEL_EXCLUDE),$(KERNEL_ASM_ALL))
LINUX_C    := $(filter-out $(KERNEL_EXCLUDE),$(LINUX_C_ALL))
KERNEL_OBJ := $(patsubst %,$(OUT)/%.o,$(KERNEL_ASM)) $(KERNEL_CXX:%.cpp=$(OUT)/%.o) \
              $(KCOMMON_C:common/%.c=$(OUT)/kernel/common/%.o) $(LINUX_C:%.c=$(OUT)/%.o)

KFLAGS_COMMON := -ffreestanding -fno-stack-protector -fno-pic -fno-pie -fno-omit-frame-pointer -fno-builtin \
                 $(KARCH_FLAGS) -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers $(OPT) \
                 -Ikernel -Iinclude -Icommon -DMOS_KERNEL $(if $(ARCH_FAMILY),-DMOS_ARM)
KCFLAGS   := -std=c11 $(KFLAGS_COMMON)
KCXXFLAGS := -std=c++20 $(KFLAGS_COMMON) -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit
LINUX_CFLAGS := -std=gnu11 $(KFLAGS_COMMON) -fno-strict-aliasing -Wno-sign-compare -Wno-unused-function \
             -Wno-implicit-fallthrough -Wno-unused-but-set-variable $(LINUX_ARCH_FLAGS) \
             -Ikernel/drivers/linux/include -Ikernel/drivers/linux/e1000e/upstream -include linuxcompat.h

.PHONY: man-check all image kernel boot rootfs run run-headless debug test test-all clean libc sdk fsx-test platforms list-machines test-image
.SECONDARY:

all: image

platforms:
	@for a in $(ARCHES); do $(MAKE) -s --no-print-directory ARCH=$$a list-machines; done
list-machines:
	@for m in $(MACHINES); do echo "$(ARCH)-$$m    make ARCH=$(ARCH) MACHINE=$$m"; done

# ---------------------------------------------------------------- kernel
$(OUT)/kernel/%.asm.o: kernel/%.asm
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 -g -o $@ $<

$(OUT)/kernel/%.S.o: kernel/%.S
	@mkdir -p $(dir $@)
	$(CC) -Ikernel -Iinclude -MD -MP -c -o $@ $<

$(OUT)/kernel/%.o: kernel/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KCXXFLAGS) -MMD -MP -c -o $@ $<

$(OUT)/kernel/drivers/linux/%.o: kernel/drivers/linux/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LINUX_CFLAGS) -MMD -MP -c -o $@ $<

$(OUT)/kernel/common/%.o: common/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -MMD -MP -c -o $@ $<

$(OUT)/kernel.elf: $(KERNEL_OBJ) $(KERNEL_LD)
	$(KERNEL_LINK_ELF)

$(KERNEL_IMG): $(KERNEL_IMG_DEPS)
	$(KERNEL_LINK_IMG)

kernel: $(KERNEL_IMG) $(OUT)/kernel.elf
boot: $(BOOT_FILES)

# ---------------------------------------------------------------- user space: libc, libc++, libmosgui
UCFLAGS_COMMON := -nostdinc -isystem libc/include -isystem include -isystem libgui -isystem $(CC_INC) -Icommon \
                  -fpie -fno-stack-protector -fno-omit-frame-pointer -O2 -g \
                  -Wall -Wextra -Wno-unused-parameter $(UARCH_FLAGS) -DMOS_FORMAT_FLOAT -D__MOS__
UCFLAGS   := -std=gnu11 $(UCFLAGS_COMMON)
UCXXFLAGS := -std=c++20 -nostdinc++ -isystem libcpp/include $(UCFLAGS_COMMON) -fno-threadsafe-statics
ULD_SCRIPT := libc/arch/$(ARCH)/mos.ld
# static PIE: position-independent code, relative relocations only, no dynamic linker
ULDFLAGS  := -nostdlib -static -pie --no-dynamic-linker -z text -z max-page-size=0x1000 $(ULD_ARCH) -T $(ULD_SCRIPT)

LIBC_C    := $(wildcard libc/src/*.c) $(COMMON_C)
LIBC_ARCH := $(filter-out %/crt0.asm %/crt0.S,$(wildcard libc/arch/$(ARCH)/*.asm libc/arch/$(ARCH)/*.S))
LIBC_OBJ  := $(patsubst %.c,$(OUT)/user/%.o,$(LIBC_C)) $(patsubst %,$(OUT)/user/%.o,$(LIBC_ARCH))
CRT0_SRC  := $(wildcard libc/arch/$(ARCH)/crt0.asm libc/arch/$(ARCH)/crt0.S)
LIBC_A    := $(OUT)/sdk/lib/libc.a
CRT0      := $(OUT)/sdk/lib/crt0.o

$(OUT)/user/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -MD -MP -c -o $@ $<

# libc itself must not let the compiler rewrite its own functions into calls to themselves
$(OUT)/user/libc/%.o: libc/%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) $(NOBUILTIN) -MD -MP -c -o $@ $<

$(OUT)/user/common/%.o: common/%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) $(NOBUILTIN) -MD -MP -c -o $@ $<

$(OUT)/user/%.asm.o: %.asm
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 -o $@ $<

$(OUT)/user/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(UASFLAGS) -MD -MP -c -o $@ $<

$(OUT)/user/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(UCXXFLAGS) -MD -MP -c -o $@ $<

$(LIBC_A): $(LIBC_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

$(CRT0): $(OUT)/user/$(CRT0_SRC).o
	@mkdir -p $(dir $@)
	cp $< $@

libc: $(LIBC_A) $(CRT0)

# C++: own headers (libcpp/include) + MOS libc++ runtime + GCC libsupc++/libgcc_eh (EH, RTTI)
LIBCPP_SRC := $(wildcard libcpp/src/*.cpp)
LIBCPP_OBJ := $(patsubst %.cpp,$(OUT)/user/%.o,$(LIBCPP_SRC))
LIBCPP_A   := $(OUT)/sdk/lib/libc++.a

$(LIBCPP_A): $(LIBCPP_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

MOSGUI_SRC := $(wildcard libgui/*.c)
MOSGUI_OBJ := $(patsubst %.c,$(OUT)/user/%.o,$(MOSGUI_SRC))
MOSGUI_A   := $(OUT)/sdk/lib/libmosgui.a

$(MOSGUI_A): $(MOSGUI_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

# $(call link_user,out,objs): a C program; link_user_cxx: a C++ program
define link_user
	@mkdir -p $(dir $(1))
	$(LD) $(ULDFLAGS) -o $(1) $(CRT0) $(2) --start-group $(LIBC_A) $(LIBGCC) --end-group
endef
define link_user_cxx
	@mkdir -p $(dir $(1))
	$(LD) $(ULDFLAGS) --eh-frame-hdr -o $(1) $(CRT0) $(2) --start-group $(LIBCPP_A) $(LIBSUPCXX) $(LIBC_A) \
	    $(LIBGCC_EH) $(LIBGCC) --end-group
endef

# ---------------------------------------------------------------- host tools and host unit tests
HOSTCC     := gcc
HOSTCFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -DMOS_HOST_TEST -DMOS_FORMAT_FLOAT \
              -Icommon -Iinclude
HOST_COMMON := common/mosfs_core.c common/format.c
HOST       := build/host
MOSFS_TOOL := $(HOST)/mosfs

$(MOSFS_TOOL): tools/mosfs/mosfs.c $(HOST_COMMON) common/mosfs_core.h include/mos/mosfs.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/mosfs/mosfs.c $(HOST_COMMON)

$(HOST)/fsxtool: tools/fsx/fsxtool.c $(FSX_C) common/fsx.h common/mos_common.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/fsx/fsxtool.c $(FSX_C)

fsx-test: $(HOST)/fsxtool
	bash tests/fsx_test.sh $(HOST)/fsxtool all

$(HOST)/image-test: tests/image_test.c libgui/image.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tests/image_test.c libgui/image.c -lm

$(HOST)/host-tests: tests/host/host_tests.c $(HOST_COMMON) common/mosfs_core.h include/mos/mosfs.h libgui/ttf.c libc/src/crypt.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -Ilibgui -o $@ tests/host/host_tests.c $(HOST_COMMON) libgui/ttf.c libc/src/crypt.c -lm

# the kernel's AML interpreter, run against hand-assembled AML (tests/host/aml_unit.inc)
$(HOST)/aml-test: tests/host/aml_test.cpp tests/host/aml_unit.inc kernel/acpi/aml.cpp kernel/acpi/aml.h
	@mkdir -p $(dir $@)
	g++ -std=c++20 -O1 -g -Wall -Wextra -Wno-unused-parameter -Ikernel -Icommon -o $@ tests/host/aml_test.cpp kernel/acpi/aml.cpp

$(HOST)/mkfont: tools/mkfont.c libgui/ttf.c libgui/mos/mosgui.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCFLAGS) -Ilibgui -o $@ tools/mkfont.c libgui/ttf.c -lm

# console font shared by the UEFI loaders and the kernel's early console
$(UEFI_DIR)/font8x16.bin: $(HOST)/mkfont sysroot/usr/share/fonts/DejaVuSansMono.ttf
	@mkdir -p $(dir $@)
	$(HOST)/mkfont sysroot/usr/share/fonts/DejaVuSansMono.ttf $@

$(UEFI_DIR)/uefi_font.h: $(UEFI_DIR)/font8x16.bin tools/bin2c.py
	$(PY) tools/bin2c.py mos_font8x16 $< $@

# ---------------------------------------------------------------- SDK (sdk/bin wrappers use these)
# Headers are shared; libraries and the toolchain description are per architecture.
SDK_LIB   := sdk/lib/$(ARCH)
SDK_STAMP := $(SDK_LIB)/.stamp
# The GCC runtime archives are prerequisites so that a missing one (scripts/toolchain.sh not run) is
# an error here, not an empty path written into toolchain.conf.
$(SDK_STAMP): $(LIBC_A) $(CRT0) $(LIBCPP_A) $(MOSGUI_A) $(ULD_SCRIPT) $(MOSFS_TOOL) mk/arch/$(ARCH).mk \
              $(LIBGCC) $(LIBGCC_EH) $(LIBSUPCXX) \
              $(shell find libc/include libcpp/include include/mos libgui/mos -type f)
	mkdir -p $(SDK_LIB) sdk/include/c++ sdk/include/mos
	cp -r libc/include/. sdk/include/
	cp include/mos/*.h sdk/include/mos/
	cp libgui/mos/*.h sdk/include/mos/
	cp -r libcpp/include/. sdk/include/c++/
	cp $(LIBC_A) $(CRT0) $(LIBCPP_A) $(MOSGUI_A) $(SDK_LIB)/
	cp $(ULD_SCRIPT) $(SDK_LIB)/mos.ld
	printf '%s\n' "# MOS SDK toolchain for $(ARCH) (written by make sdk)" \
	    "MOS_SDK_CC='$(CC)'" "MOS_SDK_CXX='$(CXX)'" "MOS_SDK_LD='$(LD)'" "MOS_SDK_CC_INC='$(CC_INC)'" \
	    "MOS_SDK_CFLAGS='$(UARCH_FLAGS)'" "MOS_SDK_LDFLAGS='$(ULD_ARCH)'" \
	    "MOS_SDK_LIBGCC='$(LIBGCC)'" "MOS_SDK_LIBGCC_EH='$(LIBGCC_EH)'" "MOS_SDK_LIBSUPCXX='$(LIBSUPCXX)'" \
	    > $(SDK_LIB)/toolchain.conf
	cp $(MOSFS_TOOL) sdk/bin/mosfs
	chmod +x sdk/bin/moscc sdk/bin/mosc++ sdk/bin/mosinstall
	touch $@

sdk: $(SDK_STAMP)

# SDK examples, built with the SDK wrappers like a third-party application
EXAMPLE_SRC   := $(wildcard sdk/examples/*.c sdk/examples/*.cpp)
EXAMPLE_DIR   := $(OUT)/examples
EXAMPLE_PROGS := $(patsubst sdk/examples/%,$(EXAMPLE_DIR)/%.mos,$(basename $(EXAMPLE_SRC)))
EXAMPLES_STAMP := $(EXAMPLE_DIR)/.stamp
$(EXAMPLES_STAMP): $(SDK_STAMP) $(EXAMPLE_SRC) sdk/examples/Makefile sdk/bin/moscc sdk/bin/mosc++
	$(MAKE) -C sdk/examples ARCH=$(ARCH) O=$(abspath $(EXAMPLE_DIR))
	touch $@

# ---------------------------------------------------------------- ports: the TinyCC C compiler
include ports/tcc/mos.mk

# ---------------------------------------------------------------- programs and the root file system
# Programs: user/bin/NAME.c -> /bin/NAME, user/gui/NAME.c -> /bin/NAME (GUI); multi-call
# binaries are installed under several names.
USER_BIN_SRC := $(wildcard user/bin/*.c)
USER_BINS    := $(patsubst user/bin/%.c,$(OUT)/user/bin/%.elf,$(USER_BIN_SRC))
FILEUTILS    := cat cp mv rm mkdir rmdir touch echo wc head tail grep find hexdump sleep cmp chmod chown getfacl setfacl
SYSUTILS     := ps kill free meminfo cpuinfo uname poweroff reboot env dmesg stty swapon swapoff mkswap caps quota setquota brightness date
NETUTILS     := ifconfig ping ping6 nslookup nc udpsend
ACCOUNTUTILS := login su passwd id whoami useradd userdel groupadd groupdel faillock
# Default passwords of the built-in accounts (change them in MOS with passwd).
ROOT_PASSWORD ?= root
USER_PASSWORD ?= user
# The local time zone, a name under /usr/share/zoneinfo (make TIMEZONE=Europe/Berlin); empty = UTC.
TIMEZONE ?=
GUI_SRC      := $(wildcard user/gui/*.c)
GUI_BINS     := $(patsubst user/gui/%.c,$(OUT)/user/gui/%.elf,$(GUI_SRC))
USER_PROGS   := $(OUT)/user/utest.elf $(OUT)/user/ptest.elf $(OUT)/user/cxxtest.elf $(OUT)/user/gtest.elf \
                $(OUT)/user/dltest.elf \
                $(USER_BINS) $(GUI_BINS)

$(OUT)/user/bin/%.elf: $(OUT)/user/user/bin/%.o $(LIBC_A) $(CRT0)
	$(call link_user,$@,$<)

$(OUT)/user/gui/%.elf: $(OUT)/user/user/gui/%.o $(MOSGUI_A) $(LIBC_A) $(CRT0)
	$(call link_user,$@,$< $(MOSGUI_A))

$(OUT)/user/utest.elf: $(OUT)/user/user/tests/utest.o $(LIBC_A) $(CRT0)
	$(call link_user,$@,$<)

$(OUT)/user/ptest.elf: $(OUT)/user/user/tests/ptest.o $(LIBC_A) $(CRT0)
	$(call link_user,$@,$<)

$(OUT)/user/gtest.elf: $(OUT)/user/user/tests/gtest.o $(MOSGUI_A) $(LIBC_A) $(CRT0)
	$(call link_user,$@,$< $(MOSGUI_A))

# dltest loads shared objects: it exports the whole C library (moscc -rdynamic does the same)
$(OUT)/user/dltest.elf: $(OUT)/user/user/tests/dltest.o $(LIBC_A) $(CRT0)
	$(LD) $(ULDFLAGS) --export-dynamic -o $@ $(CRT0) $< --whole-archive $(LIBC_A) --no-whole-archive $(LIBGCC)

# its test objects, for /lib (moscc -shared -fPIC)
DL_LIBS := $(OUT)/user/libdlbase.so $(OUT)/user/libdlplug.so
$(OUT)/user/user/tests/dl%.pic.o: user/tests/dl%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -fPIC -MD -MP -c -o $@ $<
$(OUT)/user/libdlbase.so: $(OUT)/user/user/tests/dlbase.pic.o
	$(LD) -nostdlib -shared -z text -z max-page-size=0x1000 $(ULD_ARCH) -soname libdlbase.so -o $@ $< $(LIBGCC)
$(OUT)/user/libdlplug.so: $(OUT)/user/user/tests/dlplug.pic.o $(OUT)/user/libdlbase.so
	$(LD) -nostdlib -shared -z text -z max-page-size=0x1000 $(ULD_ARCH) -soname libdlplug.so -o $@ $^ $(LIBGCC)

$(OUT)/user/cxxtest.elf: $(OUT)/user/user/tests/cxxtest.o $(LIBCPP_A) $(LIBC_A) $(CRT0)
	$(call link_user_cxx,$@,$<)

# Every program lands in /bin: names must be unique (an SDK example once replaced /bin/files).
BIN_NAMES    := $(notdir $(basename $(USER_PROGS))) tcc ar $(FILEUTILS) $(SYSUTILS) $(NETUTILS) $(ACCOUNTUTILS)
BIN_CLASH    := $(filter $(BIN_NAMES),$(notdir $(basename $(EXAMPLE_PROGS))))
$(if $(BIN_CLASH),$(error SDK examples clash with system programs in /bin: $(BIN_CLASH)))

# The manual: man/manN/*.N -> /usr/share/man with its whatis index (tools/mkman.py).
MAN_STAGE := $(OUT)/manroot
MAN_STAMP := $(OUT)/man.stamp
$(MAN_STAMP): $(shell find man -type f 2>/dev/null) tools/mkman.py
	rm -rf $(MAN_STAGE)
	$(PY) tools/mkman.py build man $(MAN_STAGE)/usr/share/man
	touch $@

# Time zones: the host's TZif files (the region directories, UTC and GMT, links copied as files
# since MOSFS has none) -> /usr/share/zoneinfo. Without them libc still reads POSIX TZ strings.
ZONEINFO      ?= /usr/share/zoneinfo
ZONEINFO_DIRS := Africa America Antarctica Arctic Asia Atlantic Australia Europe Indian Pacific Etc UTC GMT
TZ_STAGE      := $(OUT)/tzroot
TZ_STAMP      := $(OUT)/tz.stamp
$(TZ_STAMP):
	rm -rf $(TZ_STAGE)
	mkdir -p $(TZ_STAGE)/usr/share/zoneinfo
	for d in $(ZONEINFO_DIRS); do if [ -e $(ZONEINFO)/$$d ]; then \
	    cp -rL $(ZONEINFO)/$$d $(TZ_STAGE)/usr/share/zoneinfo/ || exit 1; fi; done
	touch $@

# Every libc and libmosgui function, program and system call has a page.
man-check: $(LIBC_A) $(MOSGUI_A)
	$(PY) tools/mkman.py check man --libc $(LIBC_A) --libc $(MOSGUI_A) --syscalls include/mos/syscall.h \
	    --bins $(BIN_NAMES)

ROOTFS := $(OUT)/rootfs.img
# Rebuild the root file system when GCC=, GCC_ROOT= or IMG_MB= differ from the settings it was built
# with. The recipe records them in rootfs.cfg only once the file system is complete, so another make
# reading the Makefile in the meantime (make toolchain, make -n) cannot mark it as built otherwise.
ROOTFS_CFG  := $(OUT)/rootfs.cfg
ROOTFS_WANT := GCC=$(GCC) GCC_ROOT=$(GCC_ROOT) FS_MB=$(FS_MB) TIMEZONE=$(TIMEZONE)
ROOTFS_SAME := $(shell mkdir -p $(OUT); [ "$$(cat $(ROOTFS_CFG) 2>/dev/null)" = '$(ROOTFS_WANT)' ] && echo y)
.PHONY: rootfs-settings-changed
rootfs-settings-changed: ;
$(ROOTFS): $(if $(ROOTFS_SAME),,rootfs-settings-changed) $(USER_PROGS) $(DL_LIBS) $(EXAMPLES_STAMP) $(MOSFS_TOOL) tools/mkshadow.py $(shell find sysroot -type f 2>/dev/null) \
          $(TCC_ELF) $(DEVROOT_STAMP) $(MAN_STAMP) $(TZ_STAMP)
	rm -f $(ROOTFS_CFG)
	$(MOSFS_TOOL) mkfs $@ $(FS_MB) MOSROOT
	$(MOSFS_TOOL) import $@ sysroot /
	$(MOSFS_TOOL) import $@ $(DEVROOT) /
	$(MOSFS_TOOL) import $@ $(MAN_STAGE) /
	$(MOSFS_TOOL) import $@ $(TZ_STAGE) /
	$(if $(filter 1,$(GCC)),$(MOSFS_TOOL) import $@ $(GCC_ROOT) /)
	$(MOSFS_TOOL) mkdir $@ /bin
	$(MOSFS_TOOL) mkdir $@ /lib
	for l in $(DL_LIBS); do $(MOSFS_TOOL) put $@ $$l /lib/$$(basename $$l) || exit 1; done
	$(MOSFS_TOOL) put $@ $(TCC_ELF) /bin/tcc
	$(MOSFS_TOOL) put $@ $(TCC_ELF) /bin/ar
	for p in $(USER_PROGS); do $(MOSFS_TOOL) put $@ $$p /bin/$$(basename $$p .elf) || exit 1; done
	for t in $(FILEUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/fileutils.elf /bin/$$t || exit 1; done
	for t in $(SYSUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/sysutils.elf /bin/$$t || exit 1; done
	for t in $(NETUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/netutils.elf /bin/$$t || exit 1; done
	for t in $(ACCOUNTUTILS); do $(MOSFS_TOOL) put $@ $(OUT)/user/bin/accounts.elf /bin/$$t || exit 1; done
	for p in $(EXAMPLE_PROGS); do $(MOSFS_TOOL) put $@ $$p /bin/$$(basename $$p .mos) || exit 1; done
	# accounts, home directories and permissions
	$(PY) tools/mkshadow.py $(OUT)/shadow root=$(ROOT_PASSWORD) user=$(USER_PASSWORD)
	$(MOSFS_TOOL) put $@ $(OUT)/shadow /etc/shadow
	$(MOSFS_TOOL) chmod $@ 0600 /etc/shadow
	$(if $(TIMEZONE),echo '$(TIMEZONE)' > $(OUT)/timezone && $(MOSFS_TOOL) put $@ $(OUT)/timezone /etc/timezone)
	$(MOSFS_TOOL) mkdir $@ /root
	$(MOSFS_TOOL) chmod $@ 0700 /root
	$(MOSFS_TOOL) mkdir $@ /home/user
	$(MOSFS_TOOL) chown $@ 1000:100 /home/user
	$(MOSFS_TOOL) chmod $@ 0750 /home/user
	$(MOSFS_TOOL) chmod $@ 1777 /tmp
	$(MOSFS_TOOL) chmod $@ 4755 /bin/su
	$(MOSFS_TOOL) chmod $@ 4755 /bin/passwd
	$(MOSFS_TOOL) check $@
	echo '$(ROOTFS_WANT)' > $(ROOTFS_CFG)

rootfs: $(ROOTFS)

# ---------------------------------------------------------------- the machine: images and QEMU
include mk/platform/$(PLATFORM).mk

image: $(IMAGE)
test-image: $(TEST_IMAGE)

# The GNU toolchain for MOS (toolchain/README): fetch, verify and patch the binutils and GCC
# sources, then build the cross toolchain and the native one that make GCC=1 puts in the image.
# Takes an hour or more; the MOS headers and libraries (make tcc) come first.
.PHONY: toolchain
toolchain: tcc
	sh scripts/fetch-toolchain.sh $(abspath $(TC_WORK))
	ARCH=$(ARCH) TC_WORK=$(abspath $(TC_WORK)) OUT=$(abspath $(OUT)) sh toolchain/build.sh

# A window (GTK through X11: WSLg or a Linux desktop) and the serial console on this terminal
# (QEMU monitor: Ctrl-A C; quit: Ctrl-A X).
QEMU_WINDOW ?= -display gtk
QEMU_RUN    := $(QEMU_ENV) GDK_BACKEND=x11 $(QEMU)
run: $(RUN_DEPS)
	$(QEMU_RUN) $(QEMU_ARGS) $(QEMU_WINDOW) $(QEMU_SERIAL)

run-headless: $(RUN_DEPS)
	$(QEMU_RUN) $(QEMU_ARGS) -display none $(QEMU_SERIAL)

debug: $(RUN_DEPS)
	$(QEMU_RUN) $(QEMU_ARGS) $(QEMU_WINDOW) $(QEMU_SERIAL) -s -S

test:
	$(PY) tests/run_tests.py --platform $(PLATFORM) --build-type $(BUILD)

test-all:
	$(PY) tests/run_tests.py --platform all --build-type $(BUILD)

clean:
	rm -rf build

-include $(shell find $(OUT) -name '*.d' 2>/dev/null)
