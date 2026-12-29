#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "proc.h"

const char *proc_init(void) {
    /* orphaned descendants become children of this process, not of init */
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0)
        return "PR_SET_CHILD_SUBREAPER";
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%d/children", (int)getpid());
    if (access(path, R_OK) != 0)
        return "/proc/<pid>/task/<tid>/children (CONFIG_PROC_CHILDREN)";
    return NULL;
}

/* A process's children are listed under the thread that started each. */
static void add_children(pid_t pid, struct pids *out) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/task", (int)pid);
    DIR *tasks = opendir(path);
    if (!tasks)
        return;
    for (struct dirent *task; (task = readdir(tasks));) {
        char file[sizeof path + sizeof task->d_name + 16];
        snprintf(file, sizeof file, "%s/%s/children", path, task->d_name);
        FILE *children = fopen(file, "r");
        if (!children)
            continue;
        for (int child; fscanf(children, "%d", &child) == 1;)
            pids_add(out, child);
        fclose(children);
    }
    closedir(tasks);
}

void proc_list(struct pids *out) {
    out->len = 0;
    add_children(getpid(), out);
    for (size_t i = 0; i < out->len; i++)
        add_children(out->at[i], out);
}

/* What the last reading found of a process: its CPU time with that of the
   children it has reaped, and the latter alone. */
struct reading {
    pid_t pid, parent;
    uint64_t total_ns, reaped_ns;
};

static struct reading *last;
static size_t last_len;

/* /proc/<pid>/stat cuts the reaped children's user and system time to whole
   clock ticks.  What was last read of the children [pid] has reaped since, and
   of those reaped before, counts where it is more than the [ticks_ns] it says,
   by no more than the cut can hide. */
static uint64_t uncut_reaped_ns(pid_t pid, char state, uint64_t ticks_ns,
                                uint64_t tick_ns) {
    uint64_t seen = 0;
    for (size_t i = 0; i < last_len; i++) {
        if (last[i].pid == pid)
            seen += last[i].reaped_ns;
        /* a zombie's children are no longer its own */
        else if (state != 'Z' && last[i].parent == pid &&
                 kill(last[i].pid, 0) != 0 && errno == ESRCH)
            seen += last[i].total_ns;
    }
    uint64_t most = ticks_ns + 2 * tick_ns;
    if (seen > most)
        seen = most;
    return seen > ticks_ns ? seen : ticks_ns;
}

/* Fills [out] with what [pid] has used; false when it is gone. */
static bool read_process(pid_t pid, struct reading *out) {
    clockid_t clock;
    struct timespec own; /* not cut to clock ticks, unlike stat's */
    if (clock_getcpuclockid(pid, &clock) != 0 || clock_gettime(clock, &own) != 0)
        return false;
    char path[64], text[1024];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    FILE *stat = fopen(path, "r");
    if (!stat)
        return false;
    text[fread(text, 1, sizeof text - 1, stat)] = '\0';
    fclose(stat);
    /* the fields follow the command's name, which may hold any character */
    const char *fields = strrchr(text, ')');
    char state;
    int parent;
    unsigned long long user, system;
    if (!fields ||
        sscanf(fields + 1,
               " %c %d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %llu %llu",
               &state, &parent, &user, &system) != 4)
        return false;
    uint64_t tick_ns = 1000000000u / (uint64_t)sysconf(_SC_CLK_TCK);
    out->pid = pid;
    out->parent = parent;
    out->reaped_ns =
        uncut_reaped_ns(pid, state, (user + system) * tick_ns, tick_ns);
    out->total_ns = (uint64_t)own.tv_sec * 1000000000u + (uint64_t)own.tv_nsec +
                    out->reaped_ns;
    return true;
}

uint64_t proc_cpu_ns(const struct pids *listed) {
    struct reading *now = malloc(listed->len * sizeof *now);
    if (!now && listed->len)
        abort();
    size_t len = 0;
    uint64_t ns = 0;
    /* parents come first: a child read after its parent was not reaped then */
    for (size_t i = 0; i < listed->len; i++)
        if (read_process(listed->at[i], &now[len]))
            ns += now[len++].total_ns;
    free(last);
    last = now;
    last_len = len;
    return ns;
}

/* With this process as their reaper, no descendant can get away, so having no
   child means having no descendant. */
bool proc_stopped(const struct pids *listed, bool no_children, bool found_new) {
    (void)listed;
    (void)found_new;
    return no_children;
}
