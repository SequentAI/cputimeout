/* cputimeout: runs a command and stops it, and everything it forks, on CPU
   time.  See README.md. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "proc.h"

/* replaced by the commit in a source archive made by git (.gitattributes) */
#ifndef CPUTIMEOUT_COMMIT
#define CPUTIMEOUT_COMMIT "$Format:%H$"
#endif

struct options {
    uint64_t cpu_ms, wall_ms;
    int caller_fd, status_fd;
    char **command;
};

struct command {
    pid_t pid;
    int failure_fd; /* says the errno when the exec failed */
    int status;     /* as waitpid gives it, once ended */
    bool ended;
};

enum end { EXITED, CPU_STOP, WALL_STOP, CALLER_GONE };

static const char *const end_names[] = {
    [EXITED] = "exited", [CPU_STOP] = "cpu", [WALL_STOP] = "wall"};

static _Noreturn void usage(const char *problem) {
    fprintf(stderr,
            "cputimeout: %s\n"
            "usage: cputimeout CPU_MS WALL_MS CALLER_FD STATUS_FD "
            "COMMAND [ARG]...\n"
            "       cputimeout --version\n",
            problem);
    exit(2);
}

static uint64_t number(const char *text, uint64_t min, uint64_t max) {
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (errno || *text < '0' || *text > '9' || *end || value < min ||
        value > max)
        usage(text);
    return value;
}

/* A descriptor the caller passed: kept from the command's program. */
static int descriptor(const char *text) {
    int fd = (int)number(text, 3, INT_MAX);
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)
        usage("a descriptor is not open");
    return fd;
}

static struct options parse(int argc, char **argv) {
    if (argc < 6)
        usage("too few arguments");
    struct options options = {
        .cpu_ms = number(argv[1], 1, UINT32_MAX),
        .wall_ms = number(argv[2], 1, UINT32_MAX),
        .caller_fd = descriptor(argv[3]),
        .status_fd = descriptor(argv[4]),
        .command = argv + 5,
    };
    if (getpgrp() != getpid())
        usage("not started as the leader of a process group");
    return options;
}

/* Forks the command into this process's group, without waiting for its exec,
   which may block.  Returns 0, or the errno of what kept it from forking. */
static int start(const struct options *options, struct command *command) {
    int failure[2];
    if (pipe(failure) != 0)
        return errno;
    fcntl(failure[0], F_SETFD, FD_CLOEXEC);
    fcntl(failure[1], F_SETFD, FD_CLOEXEC);
    command->pid = fork();
    if (command->pid == 0) {
        /* at once, not only at exec: the caller learns of our death by the
           status pipe closing */
        close(options->caller_fd);
        close(options->status_fd);
        execvp(options->command[0], options->command);
        int error = errno;
        (void)!write(failure[1], &error, sizeof error);
        _exit(127);
    }
    int error = command->pid < 0 ? errno : 0;
    close(failure[1]);
    command->failure_fd = failure[0];
    return error;
}

/* The errno of a failed exec, or 0.  Only for an ended command: no write end
   of the pipe is open then, so this does not block. */
static int exec_error(const struct command *command) {
    int error;
    return read(command->failure_fd, &error, sizeof error) == sizeof error ? error
                                                                          : 0;
}

/* Reaps every child that has ended; true when no child is left. */
static bool reap(struct command *command) {
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid <= 0)
            return pid < 0;
        if (pid == command->pid && !command->ended) {
            command->status = status;
            command->ended = true;
        }
    }
}

static uint64_t timeval_ns(struct timeval time) {
    return (uint64_t)time.tv_sec * 1000000000u + (uint64_t)time.tv_usec * 1000u;
}

/* The CPU time of the command and all it forked.  The reaped children come
   first and then every parent before its children, so that a process reaped
   in between is missed once rather than counted twice. */
static uint64_t cpu_used_ms(struct pids *live) {
    struct rusage reaped;
    getrusage(RUSAGE_CHILDREN, &reaped);
    uint64_t ns = timeval_ns(reaped.ru_utime) + timeval_ns(reaped.ru_stime);
    proc_list(live);
    return (ns + count_cpu_ns(live)) / 1000000u;
}

static uint64_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

/* Waits up to [ms] for the caller's end of the pipe to close. */
static bool caller_gone(int fd, int ms) {
    struct pollfd caller = {.fd = fd, .events = POLLIN};
    char data[64];
    return poll(&caller, 1, ms) > 0 && read(fd, data, sizeof data) <= 0;
}

/* Watches until there is a reason to stop. */
static enum end watch(const struct options *options, struct command *command) {
    uint64_t started = now_ms();
    struct pids live = {0};
    for (int wait_ms = 0;;) {
        if (caller_gone(options->caller_fd, wait_ms))
            return CALLER_GONE;
        reap(command);
        if (command->ended)
            return EXITED;
        if (cpu_used_ms(&live) >= options->cpu_ms)
            return CPU_STOP;
        uint64_t elapsed = now_ms() - started;
        if (elapsed >= options->wall_ms)
            return WALL_STOP;
        uint64_t left = options->wall_ms - elapsed;
        wait_ms = left < POLL_MS ? (int)left : POLL_MS;
    }
}

static bool any_running(const struct pids *listed) {
    for (size_t i = 0; i < listed->len; i++)
        if (proc_running(listed->at[i]))
            return true;
    return false;
}

/* Kills each of [listed]; true when one had not been killed before. */
static bool kill_each(const struct pids *listed, struct pids *killed) {
    bool found_new = false;
    for (size_t i = 0; i < listed->len; i++) {
        kill(listed->at[i], SIGKILL);
        found_new = pids_add(killed, listed->at[i]) || found_new;
    }
    return found_new;
}

/* Kills, one by one, everything the command left or still runs, and reaps the
   command.  Never the group as a whole: this process is in it. */
static void stop(struct command *command) {
    struct pids live = {0}, killed = {0};
    /* Done when a round finds nothing running and nothing new, and its list is
       empty or was taken after all had been seen to end. */
    for (bool quiet_before = false;;) {
        proc_list(&live);
        bool found_new = kill_each(&live, &killed);
        /* looked for after those kills, which it must not delay */
        proc_add_group(&live);
        found_new = kill_each(&live, &killed) || found_new;
        bool quiet = reap(command) && !any_running(&live);
        if (quiet && !found_new && (quiet_before || !live.len))
            break;
        quiet_before = quiet;
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    if (!command->ended &&
        waitpid(command->pid, &command->status, 0) == command->pid)
        command->ended = true;
}

/* The one line the caller gets: why it ended, and the command's exit status
   or the errno that kept it from starting. */
static int report(int fd, const char *why, const char *kind, int value) {
    signal(SIGPIPE, SIG_IGN);
    return dprintf(fd, "%s %s %d\n", why, kind, value) < 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        const char *commit = CPUTIMEOUT_COMMIT;
        printf("cputimeout %s\n",
               strncmp(commit, "$Format", 7) == 0 ? "unknown" : commit);
        return 0;
    }
    struct options options = parse(argc, argv);
    /* an ignored SIGCHLD would lose the exit statuses and the CPU times */
    signal(SIGCHLD, SIG_DFL);
    const char *missing = proc_init();
    if (missing) {
        fprintf(stderr, "cputimeout: this system lacks %s\n", missing);
        return report(options.status_fd, "unstarted", "errno", ENOSYS);
    }
    struct command command = {0};
    int error = start(&options, &command);
    if (error)
        return report(options.status_fd, "unstarted", "errno", error);
    enum end end = watch(&options, &command);
    stop(&command);
    if (end == CALLER_GONE)
        return 1;
    error = exec_error(&command);
    if (error)
        return report(options.status_fd, "unstarted", "errno", error);
    bool signalled = WIFSIGNALED(command.status);
    return report(options.status_fd, end_names[end],
                  signalled ? "signal" : "exit",
                  signalled ? WTERMSIG(command.status)
                            : WEXITSTATUS(command.status));
}
