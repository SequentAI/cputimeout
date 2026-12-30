/* The processes below this one and the CPU time they use. */
#ifndef CPUTIMEOUT_PROC_H
#define CPUTIMEOUT_PROC_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>

struct pids {
    pid_t *at;
    size_t len, cap;
};

static inline bool pids_has(const struct pids *pids, pid_t pid) {
    for (size_t i = 0; i < pids->len; i++)
        if (pids->at[i] == pid)
            return true;
    return false;
}

/* Adds [pid] unless it is there; true when it was added. */
static inline bool pids_add(struct pids *pids, pid_t pid) {
    if (pids_has(pids, pid))
        return false;
    if (pids->len == pids->cap) {
        pids->cap = pids->cap ? 2 * pids->cap : 64;
        pids->at = realloc(pids->at, pids->cap * sizeof *pids->at);
        if (!pids->at)
            abort();
    }
    pids->at[pids->len++] = pid;
    return true;
}

/* How often the processes are read, and how the systems differ in what is
   counted: macOS reports too little of a reaped child to make up for a longer
   wait, and may add one to its figure twice; on Linux the orphans come here. */
#ifdef __APPLE__
enum { POLL_MS = 5, ORPHANS_COME_HERE = 0, FIGURES_MAY_DOUBLE = 1 };
#else
enum { POLL_MS = 20, ORPHANS_COME_HERE = 1, FIGURES_MAY_DOUBLE = 0 };
#endif

/* What the system says of one process. */
struct usage {
    pid_t pid, parent;
    uint64_t started; /* tells it from a later process with its pid */
    bool zombie;
    bool discards; /* it has its children reaped for it, as they end */
    uint64_t own_ns;
    /* the least and the most the children it has reaped can have used */
    uint64_t reaped_min_ns, reaped_max_ns;
};

/* proc_linux.c and proc_macos.c implement these. */

/* Prepares to account for every process below this one.  Returns NULL, or
   names what the system lacks. */
const char *proc_init(void);

/* Replaces [out] with the processes to count, not this one, every parent before
   its children. */
void proc_list(struct pids *out);

/* Adds to [out] the other members of this process's group that proc_list does
   not give. */
void proc_add_group(struct pids *out);

/* Fills [out] for [pid], ended but unreaped ones included; false when it is
   gone. */
bool proc_read(pid_t pid, struct usage *out);

/* Whether [pid] has not ended, whoever it belongs to. */
bool proc_running(pid_t pid);

/* Whether the process with [pid] that started at [started] has not been
   reaped. */
bool proc_exists(pid_t pid, uint64_t started);

/* count.c: the CPU time, in ns, that the processes of [listed] used themselves
   plus that of the children they have reaped. */
uint64_t count_cpu_ns(const struct pids *listed);

#endif
