# cputimeout

Run a command and stop it, and everything it forks, on CPU time. When the
caller dies, what the command started is stopped too, within the
[limits](#limits). For Linux and macOS.

```
cputimeout CPU_MS WALL_MS CALLER_FD STATUS_FD COMMAND [ARG...]
cputimeout --version
```

- `CPU_MS`, `WALL_MS`: the limit on the CPU time of the whole tree, and on
  elapsed time, in milliseconds.
- `CALLER_FD`: the read end of a pipe whose only writer is the caller. When it
  closes, however the caller ended, everything is stopped.
- `STATUS_FD`: gets one line before `cputimeout` ends. The command doesn't get
  this descriptor.

Start it as the leader of a new process group (`setsid`, or `setpgid` in the
child). The command runs in that group.

## The status line

| Line | Why it ended |
|---|---|
| `exited code N` | the command exited with status N |
| `exited signal N` | signal N ended the command |
| `cpu-limit` | the tree reached the CPU limit |
| `wall-limit` | the wall limit passed |
| `caller-gone` | the caller's pipe closed |
| `not-started N` | the command could not be started, with error number N |

A pipe that closes with no line means `cputimeout` itself died.

When the command exits by itself, what it left running is stopped too. After
the line, `cputimeout` exits with status 0 on Linux. On macOS it ends by
`SIGKILL`, together with its group. Bad arguments give exit status 2 and a
failed start-up check 1.

## Build

```
make          # needs a C compiler
make test     # needs Python 3 as well
```

Linux needs `/proc`, kernel 5.3 or later, and `/proc/<pid>/task/<tid>/children`
(`CONFIG_PROC_CHILDREN`). The program checks this at start-up.

## How CPU time is counted

About every 10 ms the program reads each process of the tree. It keeps a table
of every process it has seen, by process ID and start time, with that process's
own CPU time as last read. The count is the sum of the table. It is never above
the true total, so a stop is never early. It misses what a process used after
its last reading, and all of a process that lived and died between two
readings.

Linux has a second count, for trees of very short processes: the CPU time of
the children each process has reaped, added to its own. It misses up to two
clock ticks (20 ms) for each live process that has reaped children, and the
processes that ended during a reading. The program keeps its highest value. It
stops the command when either count reaches the limit; the two are never added.

The tree is, on Linux, everything that descends from `cputimeout`, which is the
reaper of orphaned descendants. On macOS it is the members of the process group
and the descendants of every process in the table.

## How late a stop can be

In CPU time after the limit, at no load: one interval for each running process,
plus what the better of the two counts misses, plus what the kernel spends
ending the processes. There is no single number for every tree. A busy machine
makes a stop later, since `cputimeout` waits for a processor too.

## Limits

- A child that has left the process group survives if `cputimeout` itself is
  killed.
- The command shares the group, so a signal it sends to its group (`kill 0`)
  reaches `cputimeout` as well.
- A process `cputimeout` may not signal, such as a set-user-ID program's, is
  left to end by itself. On Linux `cputimeout` waits for it.
- macOS: a process that left the group and lost its parent before any reading
  saw it isn't covered, since macOS has no reaper for orphans.
- macOS: a tree of many processes that each live only a few milliseconds can
  run past the CPU limit, up to the wall limit. So can one on Linux if whoever
  reaps them ignores `SIGCHLD`.
- macOS: at a stop, processes are killed one by one: those that left the group
  after a check of their start time, the group's members right after listing
  them. Either could in principle hit a reused process ID, if the system went
  through all its IDs in between.

## License

[BSD 3-Clause](LICENSE).
