#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/proc_info.h>
#include <unistd.h>

#include "proc.h"

static mach_timebase_info_data_t timebase;

const char *proc_init(void) {
    return mach_timebase_info(&timebase) == KERN_SUCCESS ? NULL
                                                         : "mach_timebase_info";
}

/* Adds what [list] (proc_listchildpids or proc_listpgrppids) says of [of],
   without this process. */
static void add_listed(int (*list)(pid_t, void *, int), pid_t of,
                       struct pids *out) {
    pid_t *found = NULL;
    int room = 64, count;
    for (;; room *= 2) {
        found = realloc(found, (size_t)room * sizeof *found);
        if (!found)
            abort();
        count = list(of, found, room * (int)sizeof *found);
        if (count < room)
            break;
    }
    for (int i = 0; i < count; i++)
        if (found[i] != getpid())
            pids_add(out, found[i]);
    free(found);
}

static pid_t parent_of(pid_t pid) {
    struct proc_bsdshortinfo info;
    /* the argument 1 asks for zombies too */
    int size = proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &info, sizeof info);
    return size == sizeof info ? (pid_t)info.pbsi_ppid : 0;
}

/* The descendants of this process and, since nobody reaps orphans for us here,
   the members of its group with their descendants. */
void proc_list(struct pids *out) {
    struct pids found = {0};
    add_listed(proc_listchildpids, getpid(), &found);
    add_listed(proc_listpgrppids, getpgrp(), &found);
    for (size_t i = 0; i < found.len; i++)
        add_listed(proc_listchildpids, found.at[i], &found);

    out->len = 0;
    for (bool added = true; added;) {
        added = false;
        for (size_t i = 0; i < found.len; i++) {
            if (pids_has(out, found.at[i]))
                continue;
            pid_t parent = parent_of(found.at[i]);
            if (!pids_has(&found, parent) || pids_has(out, parent))
                added = pids_add(out, found.at[i]);
        }
    }
    free(found.at);
}

uint64_t proc_cpu_ns(pid_t pid) {
    struct rusage_info_v2 usage;
    if (proc_pid_rusage(pid, RUSAGE_INFO_V2, (rusage_info_t *)&usage) != 0)
        return 0;
    /* in Mach time units, not ns */
    uint64_t ticks = usage.ri_user_time + usage.ri_system_time +
                     usage.ri_child_user_time + usage.ri_child_system_time;
    return ticks * timebase.numer / timebase.denom;
}

/* A process that left the group and lost its parent cannot be found, so the
   stop ends when there is nothing left to kill that was not killed already. */
bool proc_stopped(bool no_children, bool found_new) {
    (void)no_children;
    return !found_new;
}
