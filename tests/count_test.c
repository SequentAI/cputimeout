/* `count_test LIMIT_MS COMMAND [ARG]...` watches the command as cputimeout does
   and prints two CPU times in ms: the largest count it read, and what had been
   reaped once it had stopped the command. */
#define main cputimeout_main
#include "../cputimeout.c"
#undef main

int main(int argc, char **argv) {
    if (argc < 3 || setpgid(0, 0) != 0 || proc_init())
        return 1;
    uint64_t limit_ms = number(argv[1], 1, UINT32_MAX);
    struct options options = {
        .caller_fd = -1, .status_fd = -1, .command = argv + 2};
    struct command command = {0};
    if (start(&options, &command))
        return 1;
    struct pids live = {0};
    uint64_t count = 0, largest = 0;
    while (!command.ended && count < limit_ms) {
        nanosleep(&(struct timespec){.tv_nsec = POLL_MS * 1000000}, NULL);
        reap(&command);
        count = cpu_used_ms(&live);
        if (count > largest)
            largest = count;
    }
    stop(&command);
    struct rusage reaped;
    getrusage(RUSAGE_CHILDREN, &reaped);
    uint64_t ns = timeval_ns(reaped.ru_utime) + timeval_ns(reaped.ru_stime);
    printf("%llu %llu\n", (unsigned long long)largest,
           (unsigned long long)(ns / 1000000u));
    return 0;
}
