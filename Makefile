CFLAGS = -O2 -std=gnu11 -Wall -Wextra

# In a clone the commit comes from git; a source archive has it in the source.
# Only this directory's own .git counts, not that of a repository around it.
COMMIT := $(if $(wildcard .git),$(shell git rev-parse HEAD))
COMMIT_FLAG := $(if $(COMMIT),-DCPUTIMEOUT_COMMIT='"$(COMMIT)"')

SYSTEM := $(shell uname -s | tr A-Z a-z)
SOURCES = src/cputimeout.c src/table.c src/$(SYSTEM).c

# rebuilt every time, so that --version never names an older commit
cputimeout: FORCE
	$(CC) $(CFLAGS) $(COMMIT_FLAG) $(SOURCES) -o $@

tests/tree: tests/tree.c
	$(CC) $(CFLAGS) $< -o $@

test: cputimeout tests/tree
	python3 -m unittest -v tests/test_cputimeout.py

clean:
	$(RM) cputimeout tests/tree

FORCE:

.PHONY: test clean FORCE
