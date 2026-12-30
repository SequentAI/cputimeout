/* The tree is the members of this process group and the descendants of every
   process seen. There is no second count. */
#include <libproc.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "platform.h"

/* more than a system can have processes */
#define MAX_PIDS 100000
/* at 1 ms each, far longer than killed processes take to leave the listing */
#define MAX_PASSES 1000

static mach_timebase_info_data_t timebase;
static pid_t listed[MAX_PIDS];

void platform_init(void)
{
    if (mach_timebase_info(&timebase) != KERN_SUCCESS)
        fail("mach_timebase_info");
}

/* The third argument, 1, also finds a process that has exited and isn't
   reaped. */
static bool read_info(pid_t pid, struct proc_bsdinfo *info)
{
    return proc_pidinfo(pid, PROC_PIDTBSDINFO, 1, info, sizeof *info) == (int)sizeof *info;
}

static uint64_t start_of(const struct proc_bsdinfo *info)
{
    return info->pbi_start_tvsec * 1000000 + info->pbi_start_tvusec;
}

static void add_listed(struct pid_list *list, int count, pid_t parent)
{
    for (int i = 0; i < count; i++)
        pid_list_add(list, (struct listed_pid){.pid = listed[i], .parent = parent});
}

/* A queued pid may since have gone to an unrelated process. */
static bool still_listed(const struct proc_bsdinfo *info, struct listed_pid queued)
{
    if (queued.start)
        return start_of(info) == queued.start;
    return (pid_t)info->pbi_ppid == queued.parent || (pid_t)info->pbi_pgid == getpid();
}

/* Visits the queued processes and, through the queue, their descendants. */
static void walk(struct table *table, struct pid_list *queue)
{
    for (size_t i = 0; i < queue->n; i++) {
        pid_t pid = queue->items[i].pid;
        struct proc_bsdinfo info;
        if (pid == getpid() || !read_info(pid, &info) || !still_listed(&info, queue->items[i]))
            continue;
        struct seen *entry = table_visit(table, pid, start_of(&info));
        if (!entry)
            continue;
        struct rusage_info_v2 usage;
        bool used = proc_pid_rusage(pid, RUSAGE_INFO_V2, (rusage_info_t *)&usage) == 0;
        size_t queued = queue->n;
        add_listed(queue, proc_listchildpids(pid, listed, sizeof listed), pid);
        /* the usage and the children are looked up by pid too */
        struct proc_bsdinfo after;
        if (!read_info(pid, &after) || start_of(&after) != start_of(&info)) {
            queue->n = queued;
            continue;
        }
        /* in the machine's time units, not nanoseconds */
        if (used)
            entry->own_ns = (usage.ri_user_time + usage.ri_system_time) * timebase.numer /
                            timebase.denom;
    }
}

uint64_t platform_read(struct table *table)
{
    static struct pid_list queue;
    table->reading++;
    queue.n = 0;
    add_listed(&queue, proc_listpgrppids(getpid(), listed, sizeof listed), 0);
    add_listed(&queue, proc_listchildpids(getpid(), listed, sizeof listed), getpid());
    walk(table, &queue);
    /* processes seen earlier that left the group and lost their parent */
    for (size_t i = 0; i < table->n; i++) {
        struct seen entry = table->seen[i];
        if (entry.reading == table->reading)
            continue;
        queue.n = 0;
        pid_list_add(&queue, (struct listed_pid){.pid = entry.pid, .start = entry.start});
        walk(table, &queue);
    }
    return 0;
}

/* XNU signals a group's members one by one, from a list that a child forked
   meanwhile isn't on: kill them until only this process is listed. */
void platform_empty_group(void)
{
    bool found = true;
    /* bounded: a zombie whose parent is outside the group stays listed */
    for (int pass = 0; found && pass < MAX_PASSES; pass++) {
        found = false;
        int count = proc_listpgrppids(getpid(), listed, sizeof listed);
        for (int i = 0; i < count; i++) {
            if (listed[i] == getpid())
                continue;
            kill(listed[i], SIGKILL);
            found = true;
        }
        /* the command's zombie is this process's to reap */
        waitpid(-1, NULL, WNOHANG);
        if (found)
            nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
}

/* Kills what left the group, then the group's other members. */
void platform_clear(struct table *table)
{
    platform_read(table);
    for (size_t i = 0; i < table->n; i++) {
        struct seen entry = table->seen[i];
        struct proc_bsdinfo info;
        if (read_info(entry.pid, &info) && start_of(&info) == entry.start &&
            (pid_t)info.pbi_pgid != getpid())
            kill(entry.pid, SIGKILL);
    }
    platform_empty_group();
}

void platform_leave(void)
{
    kill(0, SIGKILL);
}
