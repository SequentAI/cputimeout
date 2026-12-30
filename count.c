/* The CPU time of the processes below this one, from one reading to the next.
   What is gone between two readings was reaped, so what was last read of it is
   a lower bound of what it added to the reaped children of those above it. */
#include "proc.h"

/* What is known of a process at a reading. */
struct reading {
    struct usage usage; /* as last read */
    bool fresh;         /* read at this reading */
    uint64_t gone_ns;   /* read of the children gone since the reading before */
    uint64_t reaped_ns; /* counted for the children it has reaped */
    /* the most that has been counted above the least its figure meant */
    uint64_t ahead_ns;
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
    return reading->usage.own_ns + reading->reaped_ns;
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
   Its reaped children count for what they did at the reading before plus what
   was read of those gone since, or, where that is more, for what the system's
   figure has grown since an earlier reading on top of what was counted before
   that one. */
static void account(struct reading *now) {
    const struct reading *found = find_same(last, last_len, &now->usage);
    struct reading was = found ? *found : (struct reading){0};
    now->reaped_ns = was.reaped_ns + now->gone_ns;
    if (now->reaped_ns > now->usage.reaped_max_ns)
        now->reaped_ns = now->usage.reaped_max_ns;
    uint64_t least_ns = now->usage.reaped_min_ns;
    now->ahead_ns = was.ahead_ns;
    /* What was counted above an exact figure is in the next one anyway.  An old
       figure says nothing of what has been reaped since it was read. */
    if (FIGURES_ARE_HALVED && now->fresh &&
        was.reaped_ns > least_ns + now->ahead_ns)
        now->ahead_ns = was.reaped_ns - least_ns;
    if (now->reaped_ns < least_ns + now->ahead_ns)
        now->reaped_ns = least_ns + now->ahead_ns;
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
            now[(*len)++].fresh = true;
    /* One that went while the others were read may be in its parent's figure
       already: it is gone at this reading, not only at the next. */
    size_t read = *len;
    *len = 0;
    for (size_t i = 0; i < read; i++)
        if (proc_exists(now[i].usage.pid, now[i].usage.started))
            now[(*len)++] = now[i];
    /* a last reading stands until its process is reaped */
    for (size_t i = 0; i < last_len; i++)
        if (!find_same(now, *len, &last[i].usage) &&
            proc_exists(last[i].usage.pid, last[i].usage.started))
            now[(*len)++] = (struct reading){.usage = last[i].usage};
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
        if (to)
            to->gone_ns += total_ns(&last[i]);
    }
}

uint64_t count_cpu_ns(const struct pids *listed) {
    size_t len;
    struct reading *now = read_all(listed, &len);
    hand_up_gone(now, len);
    uint64_t ns = 0;
    for (size_t i = 0; i < len; i++) {
        account(&now[i]);
        ns += total_ns(&now[i]);
    }
    free(last);
    last = now;
    last_len = len;
    return ns;
}
