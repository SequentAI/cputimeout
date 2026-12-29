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

/* The CPU time of the children [pid] has reaped; its own time is read from
   its CPU clock, which is not cut to clock ticks. */
static uint64_t reaped_children_ns(pid_t pid) {
    char path[64], text[1024];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    FILE *stat = fopen(path, "r");
    if (!stat)
        return 0;
    text[fread(text, 1, sizeof text - 1, stat)] = '\0';
    fclose(stat);
    /* the fields follow the command's name, which may hold any character */
    const char *fields = strrchr(text, ')');
    unsigned long long user, system;
    if (!fields ||
        sscanf(fields + 1,
               " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %llu %llu",
               &user, &system) != 2)
        return 0;
    return (user + system) * (1000000000u / (uint64_t)sysconf(_SC_CLK_TCK));
}

uint64_t proc_cpu_ns(pid_t pid) {
    clockid_t clock;
    struct timespec own;
    if (clock_getcpuclockid(pid, &clock) != 0 || clock_gettime(clock, &own) != 0)
        return 0;
    return (uint64_t)own.tv_sec * 1000000000u + (uint64_t)own.tv_nsec +
           reaped_children_ns(pid);
}

/* With this process as their reaper, no descendant can get away, so having no
   child means having no descendant. */
bool proc_stopped(bool no_children, bool found_new) {
    (void)found_new;
    return no_children;
}
