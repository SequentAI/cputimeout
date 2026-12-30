/* The CPU time of the processes below this one, from one reading to the next.
   What is gone between two readings was reaped, so what was last read of it is
   a lower bound of what it added to the reaped children of those above it. */
#include <time.h>
#include <unistd.h>

#include "proc.h"

/* What is known of a process at a reading. */
struct reading {
    struct usage usage; /* as last read */
    uint64_t gone_ns;   /* read of the children gone since the reading before */
    bool gone_marked;   /* one of those was marked */
    /* its figure for reaped children may hold one of them twice over, and so
       the figure of whoever reaps it may hold it four times */
    bool marked;
    uint64_t seen_ns;   /* read of all the children it has reaped */
    uint64_t figure_ns; /* of the system's figure for them, what is trusted */
};

static struct reading *last;
static size_t last_len;

static struct reading *find(struct reading *in, size_t len, pid_t pid) {
    for (size_t i = 0; i < len; i++)
        if (in[i].usage.pid == pid)
            return &in[i];
    return NULL;
}

/* The reading in [in] of the process [usage] is of, not a later one with its
   pid. */
static struct reading *find_same(struct reading *in, size_t len,
                                 const struct usage *usage) {
    struct reading *found = find(in, len, usage->pid);
    return found && found->usage.started == usage->started ? found : NULL;
}

static uint64_t total_ns(const struct reading *reading) {
    uint64_t seen = reading->seen_ns, figure = reading->figure_ns;
    return reading->usage.own_ns + (seen > figure ? seen : figure);
}

/* The one of [now] to count a gone child of [parent] for, or NULL. */
static struct reading *heir(pid_t parent, struct reading *now, size_t len) {
    for (size_t above = 0; above < last_len; above++) {
        const struct reading *was = find(last, last_len, parent);
        if (!was)
            return NULL;
        struct reading *left = find_same(now, len, &was->usage);
        if (ORPHANS_COME_HERE)
            /* this process reaps those of an ended parent, and counts them */
            return left && !left->usage.zombie ? left : NULL;
        /* nothing counted here reaps an orphan: the nearest one left above */
        if (left)
            return left;
        parent = was->usage.parent;
    }
    return NULL;
}

/* Completes [now], which has what was read of it and of its gone children.
   [unread_ns] is the most that children never read can have added to the least
   its figure can mean. */
static void account(struct reading *now, uint64_t unread_ns) {
    const struct reading *found = find_same(last, last_len, &now->usage);
    struct reading was = found ? *found : (struct reading){0};
    now->seen_ns = was.seen_ns + now->gone_ns;
    if (now->seen_ns > now->usage.reaped_max_ns)
        now->seen_ns = now->usage.reaped_max_ns;
    /* exec starts the figure again on macOS */
    uint64_t grown =
        now->usage.reaped_min_ns > was.usage.reaped_min_ns
            ? now->usage.reaped_min_ns - was.usage.reaped_min_ns
            : 0;
    /* A marked child may be gone a reading before its parent's figure shows
       it. */
    bool doubtful = now->usage.discards || was.usage.discards ||
                    now->gone_marked || was.gone_marked;
    now->marked = was.marked || now->usage.discards || now->gone_marked;
    /* Growth beyond what the children can have used holds one of them over
       twice: then only what was read of them is sure. */
    if (FIGURES_MAY_DOUBLE &&
        grown > now->gone_ns + (doubtful ? 0 : unread_ns)) {
        grown = now->gone_ns;
        now->marked = true;
    }
    now->figure_ns = was.figure_ns + grown;
}

static uint64_t clock_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

/* The listed processes, and those read before that are not reaped yet, with
   nothing but what was read of them; [len] gets their number. */
static struct reading *read_all(const struct pids *listed, size_t *len) {
    struct reading *now = calloc(listed->len + last_len, sizeof *now);
    if (!now && listed->len + last_len)
        abort();
    *len = 0;
    /* parents come first: a child read after its parent was not reaped then */
    for (size_t i = 0; i < listed->len; i++)
        if (proc_read(listed->at[i], &now[*len].usage))
            ++*len;
    /* a last reading stands until its process is reaped */
    for (size_t i = 0; i < last_len; i++)
        if (!find_same(now, *len, &last[i].usage) &&
            proc_exists(last[i].usage.pid, last[i].usage.started))
            now[(*len)++].usage = last[i].usage;
    return now;
}

/* Adds what was last read of each process that is gone to its heir in [now].
   Only once all of [now] is read, so that a child reaped meanwhile is not
   lost. */
static void hand_up_gone(struct reading *now, size_t len) {
    for (size_t i = 0; i < last_len; i++) {
        if (find_same(now, len, &last[i].usage))
            continue;
        struct reading *to = heir(last[i].usage.parent, now, len);
        if (to) {
            to->gone_ns += total_ns(&last[i]);
            to->gone_marked = to->gone_marked || last[i].marked;
        }
    }
}

uint64_t count_cpu_ns(const struct pids *listed) {
    static uint64_t read_before_ns;
    uint64_t read_ns = clock_ns();
    size_t len;
    struct reading *now = read_all(listed, &len);
    hand_up_gone(now, len);
    /* half of what all processors could have run, since the least a figure can
       mean is half of it */
    uint64_t unread_ns =
        read_before_ns ? (clock_ns() - read_before_ns) *
                             (uint64_t)sysconf(_SC_NPROCESSORS_ONLN) / 2
                       : 0;
    read_before_ns = read_ns;
    uint64_t ns = 0;
    for (size_t i = 0; i < len; i++) {
        account(&now[i], unread_ns);
        ns += total_ns(&now[i]);
    }
    free(last);
    last = now;
    last_len = len;
    return ns;
}
