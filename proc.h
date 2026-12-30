/* What the operating system says about the processes below this one.
   proc_linux.c and proc_macos.c implement it. */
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

/* Prepares to account for every process below this one.  Returns NULL, or
   names what the system lacks. */
const char *proc_init(void);

/* Replaces [out] with the processes to count and to stop, not this one, every
   parent before its children. */
void proc_list(struct pids *out);

/* The CPU time, in ns, that the processes of [listed] used themselves plus that
   of the children they have reaped, ended but unreaped ones included.  Where
   the system's child times cannot be trusted, it is what every process listed
   so far used itself. */
uint64_t proc_cpu_ns(const struct pids *listed);

/* Whether a round of kills over [listed] was the last one: [no_children] says
   this process has no child left, [found_new] that the round killed a process
   for the first time. */
bool proc_stopped(const struct pids *listed, bool no_children, bool found_new);

#endif
