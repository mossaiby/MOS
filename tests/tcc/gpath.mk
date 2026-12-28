# GPATH and long archive member names on MOS (the shell-session test in tests/run_tests.py
# runs it): calc.o, found through VPATH in src/, is rebuilt there because src is in GPATH;
# the member of libgp.a has a name longer than the 15 characters an ar header holds
VPATH = src
GPATH = src
vpath %.h inc
CFLAGS = -Iinc

all: calc.o libgp.a(calculator_long_name.o)

%.o: %.c calc.h
	$(CC) $(CFLAGS) -c -o $@ $<
