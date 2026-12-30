/* The CPU time of the processes below this one, from one reading to the next.
   What is gone between two readings was reaped, so what was last read of it is
   a lower bound of what it added to its parent's reaped children. */
#include <errno.h>
#include <signal.h>

#include "proc.h"

/* What a reading found of a process. */
struct reading {
    struct usage usage;
    uint64_t reaped_ns; /* of the children it has reaped */
    uint64_t total_ns;  /* that and its own */
    /* a child of it or below it may have been added to the system's count more
       than once over, at any depth */
    bool discarded;
};

static struct reading *last;
static size_t last_len;

static bool is_gone(pid_t pid) { return kill(pid, 0) != 0 && errno == ESRCH; }

static struct reading reconcile(const struct usage *now) {
    struct reading out = {.usage = *now, .discarded = now->discards};
    uint64_t seen = 0;
    for (size_t i = 0; i < last_len; i++) {
        const struct reading *was = &last[i];
        if (was->usage.pid == now->pid && was->usage.started == now->started) {
            seen += was->reaped_ns;
        } else if (was->usage.parent == now->pid && is_gone(was->usage.pid)) {
            /* a zombie's children are no longer its own to reap */
            if (!now->zombie)
                seen += was->total_ns;
        } else {
            continue;
        }
        out.discarded = out.discarded || was->discarded;
    }
    uint64_t least = out.discarded ? 0 : now->reaped_min_ns;
    if (seen > now->reaped_max_ns)
        seen = now->reaped_max_ns;
    out.reaped_ns = seen > least ? seen : least;
    out.total_ns = now->own_ns + out.reaped_ns;
    return out;
}

uint64_t count_cpu_ns(const struct pids *listed) {
    struct reading *now = malloc(listed->len * sizeof *now);
    if (!now && listed->len)
        abort();
    size_t len = 0;
    uint64_t ns = 0;
    /* parents come first: a child read after its parent was not reaped then */
    for (size_t i = 0; i < listed->len; i++) {
        struct usage usage;
        if (!proc_read(listed->at[i], &usage))
            continue;
        now[len] = reconcile(&usage);
        ns += now[len++].total_ns;
    }
    free(last);
    last = now;
    last_len = len;
    return ns;
}
