# VPATH, vpath and archive members on MOS (the shell-session test in tests/run_tests.py
# runs it): the calculator's sources are in src/ and its header in inc/, found through
# VPATH and vpath; calc.o goes into libcalc3.a by the built-in (%): % rule
VPATH = src
vpath %.h inc
CFLAGS = -Iinc

calc3: calc_main.o libcalc3.a(calc.o)
	$(CC) -o $@ calc_main.o libcalc3.a

%.o: %.c calc.h
	$(CC) $(CFLAGS) -c -o $@ $<

# two members in one group, and a rule of its own for one: $@ is the archive, $% the member
.PHONY: both
both: libcalc3.a(calc.o calc_main.o)
libcalc3.a(calc_main.o): calc_main.o
	@echo member $% of $@ from $<
	$(AR) $(ARFLAGS) $@ $<
