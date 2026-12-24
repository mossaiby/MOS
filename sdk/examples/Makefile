# Build the MOS SDK examples on the host (WSL or Linux):
#   make [ARCH=x86_64|aarch64]          build every example into $(O) (default: ./<arch>)
#   make install IMG=path/to/mos.img     copy them into a MOS disk image (/bin)
# Template for your own application: copy this file and list your sources.
SDK    ?= ..
ARCH   ?= x86_64
O      ?= $(ARCH)
MOSCC  := $(SDK)/bin/moscc --arch=$(ARCH)
MOSCXX := $(SDK)/bin/mosc++ --arch=$(ARCH)
CFLAGS ?= -O2 -Wall
C_SRC   := $(wildcard *.c)
CXX_SRC := $(wildcard *.cpp)
PROGS   := $(addprefix $(O)/,$(C_SRC:.c=.mos) $(CXX_SRC:.cpp=.mos))

all: $(PROGS)

$(O)/%.mos: %.c
	@mkdir -p $(O)
	$(MOSCC) $(CFLAGS) $< -o $@

$(O)/%.mos: %.cpp
	@mkdir -p $(O)
	$(MOSCXX) $(CFLAGS) $< -o $@

install: $(PROGS)
	@test -n "$(IMG)" || (echo "usage: make install IMG=path/to/mos.img"; exit 2)
	for p in $(PROGS); do $(SDK)/bin/mosinstall $(IMG) $$p || exit 1; done

clean:
	rm -rf $(O)

.PHONY: all install clean
