/* The tree is what descends from this process, which is the reaper of its
   orphans. The second count adds each process's reaped children. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "platform.h"

struct proc_stat {
    char state;
    pid_t parent;
    pid_t pgrp;
    uint64_t reaped_ticks;
    uint64_t start;
};

static uint64_t tick_ns;
/* CPU of children reaped before this program was executed */
static uint64_t inherited_ns;

static bool gone(int error)
{
    return error == ENOENT || error == ESRCH;
}

static uint64_t reaped_ns(void)
{
    struct rusage usage;
    if (getrusage(RUSAGE_CHILDREN, &usage) != 0)
        fail("getrusage");
    uint64_t seconds = (uint64_t)usage.ru_utime.tv_sec + (uint64_t)usage.ru_stime.tv_sec;
    uint64_t micros = (uint64_t)usage.ru_utime.tv_usec + (uint64_t)usage.ru_stime.tv_usec;
    return seconds * 1000000000 + micros * 1000;
}

static int open_pidfd(pid_t pid)
{
    return (int)syscall(SYS_pidfd_open, pid, 0);
}

void platform_init(void)
{
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0)
        fail("prctl(PR_SET_CHILD_SUBREAPER)");
    char children[64];
    snprintf(children, sizeof children, "/proc/self/task/%d/children", (int)getpid());
    if (access(children, R_OK) != 0)
        fail(children);
    int self = open_pidfd(getpid());
    if (self < 0)
        fail("pidfd_open");
    close(self);
    tick_ns = 1000000000 / (uint64_t)sysconf(_SC_CLK_TCK);
    inherited_ns = reaped_ns();
}

/* False if the process has ended, or isn't ours to read. */
static bool read_stat(pid_t pid, struct proc_stat *stat)
{
    char path[64], text[1024];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t length = fd < 0 ? -1 : read(fd, text, sizeof text - 1);
    int error = errno;
    if (fd >= 0)
        close(fd);
    if (length <= 0) {
        if (length == 0 || gone(error) || error == EACCES || error == EPERM)
            return false;
        errno = error;
        fail(path);
    }
    text[length] = '\0';
    /* the command name, in parentheses, may hold anything */
    const char *rest = strrchr(text, ')');
    long user, system;
    unsigned long long start;
    int parent, pgrp;
    if (!rest || sscanf(rest + 1,
                        " %c %d %d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %ld %ld %*d %*d "
                        "%*d %*d %llu",
                        &stat->state, &parent, &pgrp, &user, &system, &start) != 6)
        fail(path);
    stat->parent = parent;
    stat->pgrp = pgrp;
    stat->reaped_ticks = (uint64_t)user + (uint64_t)system;
    stat->start = start;
    return true;
}

/* Appends the children of every thread of a process. */
static void add_children(struct pid_list *list, pid_t pid)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/task", (int)pid);
    DIR *threads = opendir(path);
    if (!threads) {
        if (gone(errno))
            return;
        fail(path);
    }
    struct dirent *thread;
    while ((thread = readdir(threads))) {
        if (thread->d_name[0] == '.')
            continue;
        char children[360];
        snprintf(children, sizeof children, "%s/%s/children", path, thread->d_name);
        FILE *file = fopen(children, "re");
        if (!file) {
            if (gone(errno))
                continue;
            fail(children);
        }
        int child;
        while (fscanf(file, "%d", &child) == 1)
            pid_list_add(list, (struct listed_pid){.pid = child, .parent = pid});
        fclose(file);
    }
    closedir(threads);
}

static bool read_own_cpu(pid_t pid, uint64_t *ns)
{
    clockid_t clock;
    struct timespec used;
    int error = clock_getcpuclockid(pid, &clock);
    if (!error && clock_gettime(clock, &used) != 0)
        error = errno;
    if (error) {
        if (error == ESRCH || error == EINVAL)
            return false;
        errno = error;
        fail("CPU clock of a process");
    }
    *ns = (uint64_t)used.tv_sec * 1000000000 + (uint64_t)used.tv_nsec;
    return true;
}

/* A parent is read before its children, so that time it reaps during the
   reading isn't counted twice. */
uint64_t platform_read(struct table *table)
{
    static struct pid_list queue;
    uint64_t sum = reaped_ns() - inherited_ns;
    table->reading++;
    queue.n = 0;
    add_children(&queue, getpid());
    for (size_t i = 0; i < queue.n; i++) {
        pid_t pid = queue.items[i].pid;
        struct proc_stat stat;
        /* a listed pid may since have gone to an unrelated process */
        if (!read_stat(pid, &stat) ||
            (stat.parent != queue.items[i].parent && stat.parent != getpid()))
            continue;
        struct seen *entry = table_visit(table, pid, stat.start);
        uint64_t own;
        if (!entry || !read_own_cpu(pid, &own))
            continue;
        size_t queued = queue.n;
        add_children(&queue, pid);
        /* the clock and the children are looked up by pid too */
        struct proc_stat after;
        if (!read_stat(pid, &after) || after.start != stat.start) {
            queue.n = queued;
            continue;
        }
        entry->own_ns = own;
        /* X: a parent is reaping it, and may already hold its time */
        if (stat.state != 'X')
            sum += own + stat.reaped_ticks * tick_ns;
    }
    return sum;
}

/* Signals the process with this pid and start time through a pidfd, which a
   reused pid can't take over. True if it was still running. */
static bool kill_process(pid_t pid, uint64_t start)
{
    int fd = open_pidfd(pid);
    if (fd < 0) {
        /* EINVAL: the pid now names a thread */
        if (gone(errno) || errno == EINVAL)
            return false;
        fail("pidfd_open");
    }
    struct proc_stat stat;
    bool running = read_stat(pid, &stat) && stat.start == start &&
                   syscall(SYS_pidfd_send_signal, fd, SIGKILL, NULL, 0) == 0 &&
                   stat.state != 'Z' && stat.state != 'X';
    close(fd);
    return running;
}

static bool kill_table(const struct table *table)
{
    bool killed = false;
    for (size_t i = 0; i < table->n; i++)
        killed |= kill_process(table->seen[i].pid, table->seen[i].start);
    return killed;
}

/* Members of this group, whether or not they descend from this process. */
static bool kill_group(void)
{
    DIR *processes = opendir("/proc");
    if (!processes)
        fail("/proc");
    bool killed = false;
    pid_t self = getpid();
    struct dirent *process;
    while ((process = readdir(processes))) {
        pid_t pid = atoi(process->d_name);
        struct proc_stat stat;
        if (pid > 0 && pid != self && read_stat(pid, &stat) && stat.pgrp == self)
            killed |= kill_process(pid, stat.start);
    }
    closedir(processes);
    return killed;
}

/* The kernel signals every member of a group at once, forks included. */
void platform_empty_group(void)
{
}

void platform_clear(struct table *table)
{
    bool killed, children_left;
    do {
        platform_read(table);
        killed = kill_table(table);
        killed |= kill_group();
        pid_t pid;
        while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
            ;
        /* every descendant ends up a child here, so none is left after ECHILD */
        children_left = pid == 0;
        if (killed || children_left)
            nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    } while (killed || children_left);
}

void platform_leave(void)
{
}
