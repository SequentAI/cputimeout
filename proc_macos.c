#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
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

/* What the kernel says of [pid], zombies and other users' processes included;
   false when it is gone. */
static bool process(pid_t pid, struct kinfo_proc *out) {
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    size_t size = sizeof *out;
    return sysctl(name, 4, out, &size, NULL, 0) == 0 && size == sizeof *out;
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
            struct kinfo_proc info;
            pid_t parent =
                process(found.at[i], &info) ? info.kp_eproc.e_ppid : 0;
            if (!pids_has(&found, parent) || pids_has(out, parent))
                added = pids_add(out, found.at[i]);
        }
    }
    free(found.at);
}

/* Whether one of [listed] ignores SIGCHLD or has SA_NOCLDWAIT. */
static bool any_discards_children(const struct pids *listed) {
    struct kinfo_proc info;
    for (size_t i = 0; i < listed->len; i++)
        if (process(listed->at[i], &info) &&
            (info.kp_proc.p_flag & P_NOCLDWAIT))
            return true;
    return false;
}

/* What a process seen so far used itself, as last read. */
struct own {
    pid_t pid;
    uint64_t started, ticks;
};

static struct own *seen;
static size_t seen_len;

/* Keeps the own time [usage] says of [pid]; a reused pid started at another
   time. */
static void remember(pid_t pid, const struct rusage_info_v2 *usage) {
    size_t i = 0;
    while (i < seen_len && (seen[i].pid != pid ||
                            seen[i].started != usage->ri_proc_start_abstime))
        i++;
    if (i == seen_len) {
        seen = realloc(seen, ++seen_len * sizeof *seen);
        if (!seen)
            abort();
        seen[i] = (struct own){pid, usage->ri_proc_start_abstime, 0};
    }
    seen[i].ticks = usage->ri_user_time + usage->ri_system_time;
}

uint64_t proc_cpu_ns(const struct pids *listed) {
    /* The kernel adds a child that such a process discards to its child times
       twice, and they pass on to its parent with the rest.  So once one is
       seen, the count is each process's own time, ended ones included. */
    static bool doubled;
    doubled = doubled || any_discards_children(listed);
    uint64_t ticks = 0; /* Mach time units, not ns */
    for (size_t i = 0; i < listed->len; i++) {
        struct rusage_info_v2 usage;
        if (proc_pid_rusage(listed->at[i], RUSAGE_INFO_V2,
                            (rusage_info_t *)&usage) != 0)
            continue;
        remember(listed->at[i], &usage);
        ticks += usage.ri_user_time + usage.ri_system_time +
                 usage.ri_child_user_time + usage.ri_child_system_time;
    }
    if (doubled) {
        ticks = 0;
        for (size_t i = 0; i < seen_len; i++)
            ticks += seen[i].ticks;
    }
    return ticks * timebase.numer / timebase.denom;
}

static bool all_ended(const struct pids *listed) {
    struct kinfo_proc info;
    for (size_t i = 0; i < listed->len; i++)
        if (process(listed->at[i], &info) && info.kp_proc.p_stat != SZOMB)
            return false;
    return true;
}

/* A process that left the group and lost its parent cannot be found, so the
   stop ends once every process listed has ended.  That has to hold twice in a
   row: the second list is then taken after all were seen to have ended, and
   shows what one of them forked just before. */
bool proc_stopped(const struct pids *listed, bool no_children, bool found_new) {
    (void)no_children;
    static bool ended_before;
    bool ended = all_ended(listed);
    bool stopped = ended && ended_before && !found_new;
    ended_before = ended;
    return stopped;
}
