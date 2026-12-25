# Builds the calculator in /usr/share/tcc/tests with make, tcc and ar on MOS
# (the shell-session test in tests/run_tests.py runs it): make -f $T/Makefile [T=DIR],
# where DIR holds calc.c, calc_main.c and calc.h
T ?= /usr/share/tcc/tests
CFLAGS = -I$(T)
OBJS := $(patsubst $(T)/%.c,%.o,$(T)/calc.c)
TCCV := $(shell tcc -v)

calc2: calc_main.o libcalc.a
	$(CC) -o $@ calc_main.o -L. -lcalc

libcalc.a: $(OBJS)
	$(AR) $(ARFLAGS) $@ $^

%.o: $(T)/%.c $(T)/calc.h
	$(CC) $(CFLAGS) -c -o $@ $<

.PHONY: clean version
version:
	@echo built with $(firstword $(TCCV)) $(word 3,$(TCCV))

clean:
	rm -f calc2 calc_main.o $(OBJS) libcalc.a
