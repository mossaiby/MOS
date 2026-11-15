# Build the MOS SDK examples on the host (WSL):
#   make                      build every example (*.mos)
#   make install IMG=../../build/debug/mos.img    copy them into a MOS disk image (/bin)
# Template for your own application: copy this file and list your sources.
SDK    ?= ..
MOSCC  := $(SDK)/bin/moscc
MOSCXX := $(SDK)/bin/mosc++
CFLAGS ?= -O2 -Wall
C_SRC   := $(wildcard *.c)
CXX_SRC := $(wildcard *.cpp)
PROGS   := $(C_SRC:.c=.mos) $(CXX_SRC:.cpp=.mos)

all: $(PROGS)

%.mos: %.c
	$(MOSCC) $(CFLAGS) $< -o $@

%.mos: %.cpp
	$(MOSCXX) $(CFLAGS) $< -o $@

install: $(PROGS)
	@test -n "$(IMG)" || (echo "usage: make install IMG=path/to/mos.img"; exit 2)
	for p in $(PROGS); do $(SDK)/bin/mosinstall $(IMG) $$p || exit 1; done

clean:
	rm -f *.mos *.o

.PHONY: all install clean
