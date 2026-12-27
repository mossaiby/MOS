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
	rm -f calc2 calc_main.o $(OBJS) libcalc.a j.log

# make -j: in jpar, jb's line lands between ja's two only when they run together;
# in jfail, jbad fails while jslow runs, and make waits for jslow before it stops
.PHONY: jpar ja jb jfail jslow jbad
jpar: ja jb
	@cat j.log
ja:
	@echo a1 >> j.log; sleep 1.5; echo a2 >> j.log
jb:
	@sleep 0.5; echo b >> j.log
jfail: jslow jbad
jslow:
	@sleep 1; echo slow job done
jbad:
	@false

# the job server: jsrv's two sub-makes share make -j3, so three of their four jobs run at once
# and the fourth starts when one ends; jforce's sub-make leaves the job server for its own -j1
.PHONY: jsrv jsa jsb jw1 jw2 jw3 jw4 jforce
jsrv: jsa jsb
	@echo start; cat js.log
jsa:
	@$(MAKE) -f $(T)/Makefile jw1 jw2
jsb:
	@$(MAKE) -f $(T)/Makefile jw3 jw4
jw1 jw2 jw3 jw4:
	@echo + >> js.log; sleep 2; echo - >> js.log
jforce:
	@$(MAKE) -j1 -f $(T)/Makefile version
