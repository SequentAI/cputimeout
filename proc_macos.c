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

/* proc_list gives them all */
void proc_add_group(struct pids *out) { (void)out; }

/* sysctl's, which unlike proc_pid_rusage answers for every process */
static uint64_t start_us(const struct kinfo_proc *info) {
    struct timeval start = info->kp_proc.p_starttime;
    return (uint64_t)start.tv_sec * 1000000u + (uint64_t)start.tv_usec;
}

bool proc_read(pid_t pid, struct usage *out) {
    struct rusage_info_v2 usage;
    struct kinfo_proc info;
    if (proc_pid_rusage(pid, RUSAGE_INFO_V2, (rusage_info_t *)&usage) != 0 ||
        !process(pid, &info))
        return false;
    /* in Mach time units, not ns */
    uint64_t own = usage.ri_user_time + usage.ri_system_time;
    uint64_t reaped =
        usage.ri_child_user_time + usage.ri_child_system_time;
    *out = (struct usage){
        .pid = pid,
        .parent = info.kp_eproc.e_ppid,
        .started = start_us(&info),
        .zombie = info.kp_proc.p_stat == SZOMB,
        .own_ns = own * timebase.numer / timebase.denom,
        /* The kernel adds a discarded child to these twice, and a process may
           discard between two readings only: half is all that is sure.  Where
           one that discards is below another, not even that. */
        .reaped_min_ns = reaped * timebase.numer / timebase.denom / 2,
        .reaped_max_ns = UINT64_MAX,
    };
    return true;
}

bool proc_running(pid_t pid) {
    struct kinfo_proc info;
    return process(pid, &info) && info.kp_proc.p_stat != SZOMB;
}

bool proc_exists(pid_t pid, uint64_t started) {
    struct kinfo_proc info;
    return process(pid, &info) && start_us(&info) == started;
}
