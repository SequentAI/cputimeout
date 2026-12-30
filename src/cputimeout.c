/* Runs a command and stops it, and everything it forks, on CPU time. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "platform.h"

/* replaced in source archives by git's export-subst */
#ifndef CPUTIMEOUT_COMMIT
#define CPUTIMEOUT_COMMIT "$Format:%H$"
#endif

#define USAGE "usage: cputimeout CPU_MS WALL_MS CALLER_FD STATUS_FD COMMAND [ARG...]\n"
#define INTERVAL_MS 10
#define NS_PER_MS UINT64_C(1000000)
#define MAX_MS UINT64_C(1000000000000)

struct options {
    uint64_t cpu_ns;
    uint64_t wall_ns;
    int caller_fd;
    int status_fd;
    char **command;
};

enum why { EXITED, CPU_LIMIT, WALL_LIMIT, CALLER_GONE, NOT_STARTED };

/* value is the wait status of EXITED and the errno of NOT_STARTED */
struct end {
    enum why why;
    int value;
};

static bool command_started;

_Noreturn void fail(const char *what)
{
    fprintf(stderr, "cputimeout: %s: %s\n", what, strerror(errno));
    if (command_started) {
        platform_empty_group();
        kill(0, SIGKILL);
    }
    exit(1);
}

static _Noreturn void refuse(const char *problem, const char *value)
{
    fprintf(stderr, "cputimeout: %s, not '%s'\n" USAGE, problem, value);
    exit(2);
}

static uint64_t parse_number(const char *text, uint64_t min, uint64_t max, const char *expected)
{
    char *rest;
    errno = 0;
    uintmax_t value = strtoumax(text, &rest, 10);
    if (text[0] < '0' || text[0] > '9' || *rest || errno || value < min || value > max)
        refuse(expected, text);
    return value;
}

static int parse_fd(const char *text)
{
    const char *expected = "a descriptor must be an open one, 3 or higher";
    int fd = (int)parse_number(text, 3, 1 << 20, expected);
    if (fcntl(fd, F_GETFD) < 0)
        refuse(expected, text);
    return fd;
}

static struct options parse_options(int argc, char **argv)
{
    if (argc < 6) {
        fputs(USAGE, stderr);
        exit(2);
    }
    const char *limit = "a limit must be a whole number of milliseconds, at least 1";
    struct options options = {
        .cpu_ns = parse_number(argv[1], 1, MAX_MS, limit) * NS_PER_MS,
        .wall_ns = parse_number(argv[2], 1, MAX_MS, limit) * NS_PER_MS,
        .caller_fd = parse_fd(argv[3]),
        .status_fd = parse_fd(argv[4]),
        .command = argv + 5,
    };
    if (options.caller_fd == options.status_fd)
        refuse("the two descriptors must differ", argv[4]);
    return options;
}

static uint64_t now_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        fail("clock_gettime");
    return (uint64_t)now.tv_sec * 1000 * NS_PER_MS + (uint64_t)now.tv_nsec;
}

/* Starts the command in this process group; the command writes errno to
   exec_errors if it can't be run. */
static pid_t start(const struct options *options, int exec_errors[2])
{
    if (pipe(exec_errors) != 0 || fcntl(exec_errors[0], F_SETFD, FD_CLOEXEC) != 0 ||
        fcntl(exec_errors[1], F_SETFD, FD_CLOEXEC) != 0)
        fail("pipe");
    pid_t command = fork();
    if (command != 0)
        return command;
    close(options->caller_fd);
    close(options->status_fd);
    execvp(options->command[0], options->command);
    int error = errno;
    _exit(write(exec_errors[1], &error, sizeof error) < 0 ? 126 : 127);
}

/* Waits up to timeout_ms; true once the caller's end of its pipe is closed. */
static bool caller_gone(int fd, int timeout_ms)
{
    struct pollfd caller = {.fd = fd, .events = POLLIN};
    int ready = poll(&caller, 1, timeout_ms);
    if (ready < 0 && errno != EINTR)
        fail("poll");
    if (ready <= 0)
        return false;
    char byte;
    ssize_t got = read(fd, &byte, 1);
    if (got < 0 && errno != EINTR && errno != EAGAIN)
        fail("read of the caller's descriptor");
    return got == 0;
}

/* Reaps what has ended; true if the command is among it. */
static bool reap(pid_t command, int *command_status)
{
    bool ended = false;
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        /* a traced child is reported when it merely stops, too */
        if (pid == command && (WIFEXITED(status) || WIFSIGNALED(status))) {
            *command_status = status;
            ended = true;
        }
    }
    return ended;
}

static struct end watch(const struct options *options, pid_t command, struct table *table)
{
    uint64_t started = now_ns();
    uint64_t second_count = 0;
    for (;;) {
        uint64_t elapsed = now_ns() - started;
        uint64_t left = elapsed < options->wall_ns ? options->wall_ns - elapsed : 0;
        int wait_ms = left < INTERVAL_MS * NS_PER_MS ? (int)((left + NS_PER_MS - 1) / NS_PER_MS)
                                                     : INTERVAL_MS;
        if (caller_gone(options->caller_fd, wait_ms))
            return (struct end){.why = CALLER_GONE};
        uint64_t reading = platform_read(table);
        /* the second count can fall, the true total can't: keep the highest */
        if (reading > second_count)
            second_count = reading;
        int status;
        if (reap(command, &status))
            return (struct end){.why = EXITED, .value = status};
        if (table_total(table) >= options->cpu_ns || second_count >= options->cpu_ns)
            return (struct end){.why = CPU_LIMIT};
        if (now_ns() - started >= options->wall_ns)
            return (struct end){.why = WALL_LIMIT};
    }
}

static void report(int fd, struct end end)
{
    char line[64];
    int length = 0;
    switch (end.why) {
    case EXITED:
        length = WIFEXITED(end.value)
                     ? snprintf(line, sizeof line, "exited code %d\n", WEXITSTATUS(end.value))
                     : snprintf(line, sizeof line, "exited signal %d\n", WTERMSIG(end.value));
        break;
    case CPU_LIMIT:
        length = snprintf(line, sizeof line, "cpu-limit\n");
        break;
    case WALL_LIMIT:
        length = snprintf(line, sizeof line, "wall-limit\n");
        break;
    case CALLER_GONE:
        length = snprintf(line, sizeof line, "caller-gone\n");
        break;
    case NOT_STARTED:
        length = snprintf(line, sizeof line, "not-started %d\n", end.value);
        break;
    }
    /* EPIPE: the caller has ended, and there is nobody left to tell */
    if (write(fd, line, (size_t)length) != length && errno != EPIPE)
        fail("write of the status line");
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        printf("cputimeout %s\n", CPUTIMEOUT_COMMIT);
        return 0;
    }
    struct options options = parse_options(argc, argv);
    /* a stop may signal the whole group, so it must hold nobody else */
    if (getpgrp() != getpid()) {
        fputs("cputimeout: must be started as the leader of a new process group\n", stderr);
        return 2;
    }
    /* an ignored SIGCHLD would lose the CPU time of what this program reaps */
    signal(SIGCHLD, SIG_DFL);
    platform_init();

    struct table table = {0};
    int exec_errors[2];
    pid_t command = start(&options, exec_errors);
    struct end end = {.why = NOT_STARTED, .value = errno};
    close(exec_errors[1]);
    signal(SIGPIPE, SIG_IGN);
    if (command > 0) {
        command_started = true;
        end = watch(&options, command, &table);
    }
    platform_clear(&table);
    int error;
    if (end.why == EXITED && read(exec_errors[0], &error, sizeof error) == sizeof error)
        end = (struct end){.why = NOT_STARTED, .value = error};
    report(options.status_fd, end);
    platform_leave();
    return 0;
}
