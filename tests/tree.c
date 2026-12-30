/* The process trees the tests run. Each process keeps the CPU time it has used
   in a slot of the file TREE_REPORT names, which gives a total that doesn't
   come from the program under test. */
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SLOTS 65536
#define FOREVER UINT64_MAX

struct slot {
    _Atomic uint64_t cpu_us;
    _Atomic uint32_t ended;
};

struct report {
    _Atomic uint32_t joined;
    struct slot slots[SLOTS];
};

static struct report *report;
static struct slot *mine;

static void die(const char *what)
{
    perror(what);
    exit(70);
}

static uint64_t cpu_us(void)
{
    struct timespec used;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &used) != 0)
        die("clock_gettime");
    return (uint64_t)used.tv_sec * 1000000 + (uint64_t)used.tv_nsec / 1000;
}

static void note(void)
{
    if (mine)
        mine->cpu_us = cpu_us();
}

static void join(void)
{
    if (!report)
        return;
    uint32_t i = atomic_fetch_add(&report->joined, 1);
    if (i >= SLOTS)
        die("too many processes");
    mine = &report->slots[i];
    note();
}

static void open_report(void)
{
    const char *path = getenv("TREE_REPORT");
    if (!path)
        return;
    int fd = open(path, O_RDWR);
    if (fd < 0)
        die(path);
    report = mmap(NULL, sizeof *report, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (report == MAP_FAILED)
        die("mmap");
    close(fd);
    join();
}

/* fork, with a slot for the child */
static pid_t spawn(void)
{
    pid_t child = fork();
    if (child < 0)
        die("fork");
    if (child == 0)
        join();
    else
        note();
    return child;
}

static void burn(uint64_t us)
{
    while (cpu_us() < us) {
        for (volatile int i = 0; i < 20000; i++)
            ;
        note();
    }
}

static _Noreturn void finish(void)
{
    note();
    if (mine)
        mine->ended = 1;
    _exit(0);
}

static _Noreturn void compute(void)
{
    burn(FOREVER);
    finish();
}

static _Noreturn void sleep_on(void)
{
    note();
    for (;;)
        pause();
}

static pid_t worker(uint64_t ms)
{
    pid_t child = spawn();
    if (child == 0) {
        burn(ms * 1000);
        finish();
    }
    return child;
}

/* Waits for the child to end and leaves it a zombie. */
static void await_end(pid_t child)
{
    siginfo_t info;
    if (waitid(P_PID, (id_t)child, &info, WEXITED | WNOWAIT) != 0)
        die("waitid");
}

/* With SIGCHLD ignored this returns, with ECHILD, once the child has ended. */
static void await(pid_t child)
{
    waitpid(child, NULL, 0);
    note();
}

static _Noreturn void reap_workers(uint64_t ms)
{
    for (;;)
        await(worker(ms));
}

static _Noreturn void reapers(uint64_t ms)
{
    for (int i = 0; i < 4; i++)
        if (spawn() == 0)
            reap_workers(ms);
    sleep_on();
}

static _Noreturn void orphan(int new_session)
{
    pid_t child = spawn();
    if (child == 0) {
        if (spawn() == 0) {
            if (new_session)
                setsid();
            compute();
        }
        burn(30000);
        finish();
    }
    await(child);
    sleep_on();
}

static _Noreturn void ignore_children(void)
{
    signal(SIGCHLD, SIG_IGN);
    for (;;)
        await(worker(200));
}

/* A helper with workers of its own, all of whose time the kernel drops. */
static _Noreturn void ignore_helper(void)
{
    signal(SIGCHLD, SIG_IGN);
    pid_t helper = spawn();
    if (helper == 0) {
        signal(SIGCHLD, SIG_DFL);
        for (int i = 0; i < 2; i++)
            await(worker(100));
        finish();
    }
    await(helper);
    compute();
}

/* 50 processes of 200 ms, four at a time, then more computing. */
static _Noreturn void batch(void)
{
    for (int started = 0; started < 50; started++) {
        if (started >= 4 && wait(NULL) < 0)
            die("wait");
        worker(200);
    }
    while (wait(NULL) > 0)
        note();
    compute();
}

static _Noreturn void then_do(const char *then)
{
    if (!strcmp(then, "compute"))
        compute();
    if (!strcmp(then, "exit"))
        finish();
    sleep_on();
}

/* A child and its child, both inside the group. */
static void fork_twice(void)
{
    if (spawn() == 0) {
        spawn();
        sleep_on();
    }
}

/* A grandchild leaves the group; its parent ends after wait_us. */
static void escape(useconds_t wait_us)
{
    pid_t child = spawn();
    if (child == 0) {
        if (spawn() == 0) {
            setsid();
            sleep_on();
        }
        usleep(wait_us);
        finish();
    }
    await(child);
}

/* Two processes that go on forking, long enough to meet a clean-up. */
static void storm(void)
{
    for (int i = 0; i < 2; i++) {
        if (spawn() != 0)
            continue;
        for (int n = 0; n < 200; n++) {
            if (spawn() == 0)
                sleep_on();
            burn(cpu_us() + 2000);
        }
        sleep_on();
    }
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    const char *arg = argc > 2 ? argv[2] : "";
    open_report();
    if (!strcmp(mode, "compute") || !strcmp(mode, "hog"))
        compute();
    if (!strcmp(mode, "sleep"))
        sleep_on();
    if (!strcmp(mode, "exit"))
        return atoi(arg);
    if (!strcmp(mode, "signal"))
        return raise(atoi(arg));
    /* stops as a traced process: its parent is told, though it hasn't ended */
    if (!strcmp(mode, "traced")) {
        if (ptrace(PT_TRACE_ME, 0, 0, 0) != 0)
            die("ptrace");
        raise(SIGSTOP);
        sleep_on();
    }
    if (!strcmp(mode, "four")) {
        for (int i = 0; i < 3; i++)
            if (spawn() == 0)
                compute();
        compute();
    }
    if (!strcmp(mode, "reap"))
        reap_workers((uint64_t)atoi(arg));
    if (!strcmp(mode, "reapers"))
        reapers((uint64_t)atoi(arg));
    if (!strcmp(mode, "orphan"))
        orphan(0);
    if (!strcmp(mode, "orphan-session"))
        orphan(1);
    if (!strcmp(mode, "zombie")) {
        worker(60);
        compute();
    }
    if (!strcmp(mode, "unreaped")) {
        for (int i = 0; i < 3; i++)
            await_end(worker(60));
        compute();
    }
    if (!strcmp(mode, "ignore"))
        ignore_children();
    if (!strcmp(mode, "ignore-helper"))
        ignore_helper();
    if (!strcmp(mode, "batch"))
        batch();

    if (!strcmp(mode, "twice"))
        fork_twice();
    else if (!strcmp(mode, "leave"))
        worker(600000);
    else if (!strcmp(mode, "escape"))
        escape(0);
    else if (!strcmp(mode, "escape-seen"))
        escape(300000);
    else if (!strcmp(mode, "storm"))
        storm();
    else
        return 64;
    then_do(arg);
}
