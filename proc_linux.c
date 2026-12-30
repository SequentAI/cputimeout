#include <dirent.h>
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

struct stat_fields {
    char state;
    int parent;
    unsigned long long reaped_ticks, started;
};

/* Fills [out] from /proc/<pid>/stat; false when [pid] is gone. */
static bool read_stat(pid_t pid, struct stat_fields *out) {
    char path[64], text[1024];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    FILE *stat = fopen(path, "r");
    if (!stat)
        return false;
    text[fread(text, 1, sizeof text - 1, stat)] = '\0';
    fclose(stat);
    /* the fields follow the command's name, which may hold any character */
    const char *fields = strrchr(text, ')');
    unsigned long long user, system;
    if (!fields ||
        sscanf(fields + 1,
               " %c %d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %llu %llu"
               " %*d %*d %*d %*d %llu",
               &out->state, &out->parent, &user, &system, &out->started) != 5)
        return false;
    out->reaped_ticks = user + system;
    return true;
}

bool proc_read(pid_t pid, struct usage *out) {
    clockid_t clock;
    struct timespec own; /* not cut to clock ticks, unlike stat's */
    struct stat_fields stat;
    if (clock_getcpuclockid(pid, &clock) != 0 ||
        clock_gettime(clock, &own) != 0 || !read_stat(pid, &stat))
        return false;
    uint64_t tick_ns = 1000000000u / (uint64_t)sysconf(_SC_CLK_TCK);
    /* stat cuts the children's user and system time to whole ticks each */
    uint64_t reaped_ns = stat.reaped_ticks * tick_ns;
    *out = (struct usage){
        .pid = pid,
        .parent = stat.parent,
        .started = stat.started,
        .zombie = stat.state == 'Z',
        .own_ns = (uint64_t)own.tv_sec * 1000000000u + (uint64_t)own.tv_nsec,
        .reaped_min_ns = reaped_ns,
        .reaped_max_ns = reaped_ns + 2 * tick_ns,
    };
    return true;
}

/* The descendants and, once none is listed, any other member of the group,
   which the caller may have put there.  Finding those means going through all
   of /proc, which must not delay the kill of the descendants. */
void proc_list_stop(struct pids *out) {
    proc_list(out);
    if (out->len)
        return;
    DIR *proc = opendir("/proc");
    if (!proc)
        abort();
    for (struct dirent *entry; (entry = readdir(proc));) {
        pid_t pid = atoi(entry->d_name); /* 0 for what is not a process */
        if (pid > 0 && pid != getpid() && getpgid(pid) == getpgrp())
            pids_add(out, pid);
    }
    closedir(proc);
}

bool proc_running(pid_t pid) {
    struct stat_fields stat;
    return read_stat(pid, &stat) && stat.state != 'Z' && stat.state != 'X';
}
