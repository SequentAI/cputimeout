# cputimeout

`cputimeout` runs a command and stops it, and everything it forks, on **CPU
time**. When it ends, for whatever reason, no process of the command is left
running. Linux and macOS.

It is meant to be started by another program. The idea of a small wrapper that
limits a command comes from CoqHammer's `htimeout`, which limits elapsed time.

```
cputimeout CPU_MS WALL_MS CALLER_FD STATUS_FD COMMAND [ARG]...
cputimeout --version
```

- `CPU_MS` limits the CPU time of the command and all its descendants
  together, `WALL_MS` the elapsed time. Both are in milliseconds.
- `CALLER_FD` is the read end of a pipe whose only writer is the caller. When
  it closes, however the caller ended, everything is stopped.
- `STATUS_FD` is the write end of a pipe the caller reads. The command does
  not get it, so the pipe closes when `cputimeout` ends.
- The caller must start `cputimeout` as the leader of a new process group. The
  command runs in that group.

`--version` prints the commit it was built from.

## The status line

Before it ends, `cputimeout` writes one line to `STATUS_FD` and exits 0:

```
WHY KIND VALUE
```

| `WHY` | meaning | `KIND VALUE` |
| --- | --- | --- |
| `exited` | the command ended by itself | `exit CODE` or `signal NUMBER` |
| `cpu` | stopped at the CPU limit | the same, for the command |
| `wall` | stopped at the wall-clock limit | the same, for the command |
| `unstarted` | the command could not be started | `errno NUMBER` |

A pipe that closes with no line means `cputimeout` itself was killed; the caller should then kill the
process group. No line is written when the caller is gone. Wrong arguments
exit 2 with a message.

## How it counts and stops

Every 20 ms it adds up the user and system time of each process below it and of
the children that process has reaped, each parent before its children. A
process that has ended but has not been reaped counts like a running one. A
stop can therefore come late, by what the running processes use between two
readings and by what is lost as follows. It is never early, save for one case
on macOS below.

Linux gives the time of reaped children in whole clock ticks (10 ms), user and
system time apart. What was last read of a child that has gone is counted where
that is more. The rest can hide up to two ticks (20 ms) for each live process
that has reaped children, so with many of them a stop can come much later.

A stop kills the processes one by one, then reaps the command.

- **Linux**: `cputimeout` makes itself the reaper of orphaned descendants
  (`PR_SET_CHILD_SUBREAPER`), so none can get away from it, whatever group it
  joins. It needs a kernel with `/proc/<pid>/task/<tid>/children`
  (`CONFIG_PROC_CHILDREN`) and says so if it is missing.
- **macOS** has no such reaper. It finds its descendants and the members of its
  group. A process that has both left the group and lost its parent is neither
  counted nor stopped, and the CPU time of an orphan is lost once it ends.
  macOS counts a child twice when its parent ignores `SIGCHLD` or sets
  `SA_NOCLDWAIT`. Once `cputimeout` sees such a parent, it counts each
  process's own time as last read, ended ones included, and no child times.
  Lost then is what a process used after its last reading, and all of one that
  starts and ends between two readings. A parent that discards its children
  only between two readings is not seen: what they used counts twice, and a
  stop can be early.

## Limits

- If `cputimeout` itself is killed, the caller's kill of the process group does
  not reach a child that has left the group: it survives.
- A process that takes another user's identity (setuid) cannot be killed, and
  `cputimeout` waits until it ends.
- The CPU time of a child whose parent ignores `SIGCHLD` is lost when the child
  ends, as it is for `getrusage`; on Linux up to two ticks of it can count.

## Building and testing

```sh
make          # builds ./cputimeout with cc
make test     # needs python3 and ps
```
