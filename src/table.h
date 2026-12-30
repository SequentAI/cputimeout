#ifndef TABLE_H
#define TABLE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* A process seen, with its own CPU time (never its children's) as last read. */
struct seen {
    pid_t pid;
    uint64_t start;
    uint64_t own_ns;
    unsigned long reading;
};

/* Every process ever seen. Entries stay when a process ends. */
struct table {
    struct seen *seen;
    size_t n, cap;
    unsigned long reading;
};

/* A process to visit: a listed one with the parent it was listed under (0 when
   its group listed it), a remembered one with the start time it was seen with. */
struct listed_pid {
    pid_t pid;
    pid_t parent;
    uint64_t start;
};

struct pid_list {
    struct listed_pid *items;
    size_t n, cap;
};

/* The entry of this process, or NULL if this reading has visited it. */
struct seen *table_visit(struct table *table, pid_t pid, uint64_t start);
uint64_t table_total(const struct table *table);
void pid_list_add(struct pid_list *list, struct listed_pid item);

#endif
