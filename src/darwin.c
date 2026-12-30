/* The tree is the members of this process group and the descendants of every
   process seen. There is no second count. */
#include <libproc.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <unistd.h>

#include "platform.h"

/* more than a system can have processes */
#define MAX_PIDS 100000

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

static void add_listed(struct pid_list *list, int count)
{
    for (int i = 0; i < count; i++)
        pid_list_add(list, listed[i]);
}

/* Visits the queued processes and, through the queue, their descendants. */
static void walk(struct table *table, struct pid_list *queue)
{
    for (size_t i = 0; i < queue->n; i++) {
        pid_t pid = queue->pids[i];
        struct proc_bsdinfo info;
        if (pid == getpid() || !read_info(pid, &info))
            continue;
        struct seen *entry = table_visit(table, pid, start_of(&info));
        if (!entry)
            continue;
        struct rusage_info_v2 usage;
        /* in the machine's time units, not nanoseconds */
        if (proc_pid_rusage(pid, RUSAGE_INFO_V2, (rusage_info_t *)&usage) == 0)
            entry->own_ns = (usage.ri_user_time + usage.ri_system_time) * timebase.numer /
                            timebase.denom;
        add_listed(queue, proc_listchildpids(pid, listed, sizeof listed));
    }
}

uint64_t platform_read(struct table *table)
{
    static struct pid_list queue;
    table->reading++;
    queue.n = 0;
    add_listed(&queue, proc_listpgrppids(getpid(), listed, sizeof listed));
    add_listed(&queue, proc_listchildpids(getpid(), listed, sizeof listed));
    walk(table, &queue);
    /* processes seen earlier that left the group and lost their parent */
    for (size_t i = 0; i < table->n; i++) {
        struct seen entry = table->seen[i];
        struct proc_bsdinfo info;
        if (entry.reading == table->reading || !read_info(entry.pid, &info) ||
            start_of(&info) != entry.start)
            continue;
        queue.n = 0;
        pid_list_add(&queue, entry.pid);
        walk(table, &queue);
    }
    return 0;
}

/* Kills what left the group; the group itself gets one signal at the end. */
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
}

void platform_leave(void)
{
    kill(0, SIGKILL);
}
