/* What each system provides: src/linux.c and src/darwin.c. */
#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdint.h>

#include "table.h"

/* Prints the error and ends the program, with its process group once the
   command has started, so that the caller gets no status line. */
_Noreturn void fail(const char *what);

/* Before a signal to the whole group: ends its other members first, where that
   signal can miss one. */
void platform_empty_group(void);

/* Prepares this process to watch the tree it is about to start. */
void platform_init(void);
/* One reading: records the own CPU time of each process of the tree, and
   returns the second count in nanoseconds, 0 where there is none. */
uint64_t platform_read(struct table *table);
/* Stops what still runs of the tree, before the status line is written. */
void platform_clear(struct table *table);
/* The last step, after the status line. */
void platform_leave(void);

#endif
