#include <stdlib.h>

#include "platform.h"
#include "table.h"

static void *grown(void *items, size_t *cap, size_t size)
{
    *cap = *cap ? *cap * 2 : 64;
    void *bigger = realloc(items, *cap * size);
    if (!bigger)
        fail("realloc");
    return bigger;
}

struct seen *table_visit(struct table *table, pid_t pid, uint64_t start)
{
    for (size_t i = table->n; i-- > 0;) {
        struct seen *entry = &table->seen[i];
        if (entry->pid != pid || entry->start != start)
            continue;
        if (entry->reading == table->reading)
            return NULL;
        entry->reading = table->reading;
        return entry;
    }
    if (table->n == table->cap)
        table->seen = grown(table->seen, &table->cap, sizeof *table->seen);
    struct seen *entry = &table->seen[table->n++];
    *entry = (struct seen){.pid = pid, .start = start, .reading = table->reading};
    return entry;
}

uint64_t table_total(const struct table *table)
{
    uint64_t total = 0;
    for (size_t i = 0; i < table->n; i++)
        total += table->seen[i].own_ns;
    return total;
}

void pid_list_add(struct pid_list *list, pid_t pid, pid_t parent)
{
    if (list->n == list->cap)
        list->items = grown(list->items, &list->cap, sizeof *list->items);
    list->items[list->n++] = (struct listed_pid){.pid = pid, .parent = parent};
}
