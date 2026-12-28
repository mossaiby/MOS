# TinyCC for MOS: the native C compiler (/bin/tcc), and the development files it needs in the
# root file system (/usr/include, /usr/lib, /usr/lib/tcc). Included by the top-level Makefile.
#
#   $(TCC_CROSS)    host cross compiler (tcc targeting MOS), builds libtcc1.a
#   $(TCC_ELF)      tcc for MOS, built with the MOS toolchain against MOS libc
#   $(DEVROOT)      staging tree imported into the root file system:
#                   usr/include          MOS libc, mos/*.h (system, libmosgui)
#                   usr/lib              crt0.o, mos.ld, libc.a, libmosgui.a, libm.a, libpthread.a
#                   usr/lib/tcc          tcc's own headers (stdarg.h, tccdefs.h, ...), libtcc1.a
#                   usr/src/tcc          the tcc sources (tcc can rebuild itself on MOS)
#                   usr/share/tcc/tests  tests/tcc: programs the shell-session test compiles

TCC_DIR    := ports/tcc
TCC_T      := $(if $(filter aarch64,$(ARCH)),ARM64,$(if $(filter armv7,$(ARCH)),ARM,X86_64))
# ARMv7: the EABI with VFP and the hard-float calling convention, as MOS user space is built
TCC_TDEFS  := -DTCC_TARGET_$(TCC_T) $(if $(filter armv7,$(ARCH)),-DTCC_ARM_EABI -DTCC_ARM_VFP -DTCC_ARM_HARDFLOAT)
TCC_SRCS   := $(wildcard $(TCC_DIR)/*.c $(TCC_DIR)/*.h $(TCC_DIR)/*.def) $(wildcard $(TCC_DIR)/include/*.h)
# upstream builds tcc with these (see its configure)
TCC_WFLAGS := -Wno-unused-result -Wno-sign-compare -Wno-pointer-sign -Wno-missing-field-initializers \
              -Wno-unused-parameter -Wno-implicit-fallthrough -Wno-format-truncation -Wno-unterminated-string-initialization -Wno-stringop-truncation \
              -Wno-unknown-warning-option -Wno-old-style-declaration -Wno-type-limits -Wno-cast-function-type \
              -Wno-string-plus-int -Wno-unused-but-set-variable -Wno-unused-but-set-parameter -Wno-misleading-indentation \
              -fno-strict-aliasing
TCC_CROSS  := $(HOST)/$(ARCH)-mos-tcc
TCC_OUT    := $(OUT)/tcc
TCC_ELF    := $(TCC_OUT)/tcc.elf
LIBTCC1    := $(TCC_OUT)/libtcc1.a
DEVROOT    := $(OUT)/devroot
DEVROOT_STAMP := $(OUT)/devroot.stamp
STRIP_DEBUG := $(firstword $(foreach t,llvm-objcopy llvm-objcopy-22,$(shell command -v $(t) 2>/dev/null)) objcopy) --strip-debug

$(TCC_CROSS): $(TCC_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -g $(TCC_WFLAGS) $(TCC_TDEFS) -DTARGETOS_MOS -DONE_SOURCE=1 -I$(TCC_DIR) \
	    -o $@ $(TCC_DIR)/tcc.c -lm -ldl

# libtcc1.a: helpers tcc-generated code calls (va_arg on x86-64, long double on AArch64, EABI on ARMv7,
# atomics, alloca), compiled by tcc itself as upstream does
LIBTCC1_SRC_x86_64  := libtcc1.c va_list.c
LIBTCC1_SRC_aarch64 := lib-arm64.c
LIBTCC1_SRC_armv7   := libtcc1.c armeabi.c   # long long and float conversions, the EABI helpers
LIBTCC1_SRC := $(LIBTCC1_SRC_$(ARCH)) stdatomic.c atomic.S builtin.c alloca.S alloca-bt.S
LIBTCC1_OBJ := $(patsubst %,$(TCC_OUT)/lib/%.o,$(LIBTCC1_SRC))
TCC_XFLAGS  := -B$(TCC_DIR) -nostdinc -I$(TCC_DIR)/include -Ilibc/include -Iinclude

$(TCC_OUT)/lib/%.o: $(TCC_DIR)/lib/% $(TCC_CROSS)
	@mkdir -p $(dir $@)
	$(TCC_CROSS) $(TCC_XFLAGS) -c -o $@ $<

# armeabi.c includes tcc's config.h
$(TCC_OUT)/lib/armeabi.c.o: TCC_XFLAGS += -I$(TCC_DIR)

$(LIBTCC1): $(LIBTCC1_OBJ) $(TCC_CROSS)
	rm -f $@
	$(TCC_CROSS) -ar rcs $@ $(LIBTCC1_OBJ)

# tcc for MOS
$(OUT)/user/$(TCC_DIR)/tcc.o: $(TCC_DIR)/tcc.c $(TCC_SRCS)
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) $(TCC_WFLAGS) $(TCC_TDEFS) -DONE_SOURCE=1 -I$(TCC_DIR) -MD -MP -c -o $@ $<

$(TCC_ELF): $(OUT)/user/$(TCC_DIR)/tcc.o $(LIBC_A) $(CRT0)
	$(call link_user,$@,$<)

# the development tree in the root file system
DEV_HEADERS := $(shell find libc/include include/mos libgui/mos -type f)
$(DEVROOT_STAMP): $(LIBC_A) $(CRT0) $(MOSGUI_A) $(LIBTCC1) $(TCC_SRCS) $(DEV_HEADERS) $(TCC_DIR)/mos.mk $(ULD_SCRIPT) \
                  $(wildcard tests/tcc/*)
	rm -rf $(DEVROOT)
	mkdir -p $(DEVROOT)/usr/include/mos $(DEVROOT)/usr/lib/tcc/include $(DEVROOT)/usr/src/tcc
	cp -r libc/include/. $(DEVROOT)/usr/include/
	cp include/mos/*.h libgui/mos/*.h $(DEVROOT)/usr/include/mos/
	$(STRIP_DEBUG) $(LIBC_A) $(DEVROOT)/usr/lib/libc.a
	$(STRIP_DEBUG) $(MOSGUI_A) $(DEVROOT)/usr/lib/libmosgui.a
	$(STRIP_DEBUG) $(CRT0) $(DEVROOT)/usr/lib/crt0.o
	# the linker script of MOS programs, for GNU ld (gcc passes -T mos.ld)
	cp $(ULD_SCRIPT) $(DEVROOT)/usr/lib/mos.ld
	# math and threads are part of libc: -lm and -lpthread find empty archives
	printf '!<arch>\n' > $(DEVROOT)/usr/lib/libm.a
	printf '!<arch>\n' > $(DEVROOT)/usr/lib/libpthread.a
	cp $(TCC_DIR)/include/*.h $(DEVROOT)/usr/lib/tcc/include/
	cp $(LIBTCC1) $(DEVROOT)/usr/lib/tcc/
	cp $(TCC_DIR)/*.c $(TCC_DIR)/*.h $(TCC_DIR)/*.def $(TCC_DIR)/COPYING $(TCC_DIR)/README.MOS $(DEVROOT)/usr/src/tcc/
	# the programs the shell-session test compiles with tcc on MOS
	mkdir -p $(DEVROOT)/usr/share/tcc/tests
	cp tests/tcc/*.c tests/tcc/*.cc tests/tcc/*.h tests/tcc/Makefile tests/tcc/*.mk $(DEVROOT)/usr/share/tcc/tests/
	touch $@

tcc: $(TCC_ELF) $(DEVROOT_STAMP)
.PHONY: tcc
