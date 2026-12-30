CFLAGS = -O2 -std=gnu11 -Wall -Wextra

# In a clone, the commit comes from git; a source archive has it in
# cputimeout.c.  Only this directory's own .git counts.
COMMIT := $(if $(wildcard .git),$(shell git rev-parse HEAD))
COMMIT_FLAG := $(if $(COMMIT),-DCPUTIMEOUT_COMMIT='"$(COMMIT)"')

UNAME := $(shell uname -s)
PROC_Linux = proc_linux.c
PROC_Darwin = proc_macos.c
PROC = $(or $(PROC_$(UNAME)),$(error cputimeout builds on Linux and macOS, not $(UNAME)))

cputimeout: cputimeout.c count.c proc.h $(PROC) commit.stamp
	$(CC) $(CFLAGS) $(COMMIT_FLAG) cputimeout.c count.c $(PROC) -o $@

# rewritten, and so newer than the program, only when the commit changed
commit.stamp: FORCE
	@echo '$(COMMIT)' | cmp -s - $@ || echo '$(COMMIT)' > $@

tests/count_test: tests/count_test.c cputimeout.c count.c proc.h $(PROC)
	$(CC) $(CFLAGS) tests/count_test.c count.c $(PROC) -o $@

test: cputimeout tests/count_test
	python3 tests/test_cputimeout.py -v

clean:
	rm -f cputimeout tests/count_test commit.stamp

FORCE:

.PHONY: test clean FORCE
