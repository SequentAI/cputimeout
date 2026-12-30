"""Tests of the built ./cputimeout through its command line and pipes, and of
the count it takes through tests/count_test."""

import contextlib
import fcntl
import os
import select
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from collections.abc import Iterator
from dataclasses import dataclass

from tree import SLOT, SLOTS

TESTS = os.path.dirname(os.path.abspath(__file__))
PROGRAM = os.path.join(os.path.dirname(TESTS), "cputimeout")
COUNT_TEST = os.path.join(TESTS, "count_test")
LINUX = sys.platform == "linux"
FAR = 600_000  # ms: a limit no test reaches
# A process that ended unreaped used this little more than it could record.
EXIT_MS = 5


@dataclass(frozen=True)
class Status:
    why: str
    kind: str
    value: int


class Tree:
    """A shape of tree.py with a slots file of its own."""

    def __init__(self, directory: str, shape: str) -> None:
        self.slots = os.path.join(directory, f"slots-{shape}-{time.monotonic_ns()}")
        with open(self.slots, "wb") as file:
            file.truncate(SLOTS * SLOT.size)
        self.command = [
            sys.executable,
            os.path.join(TESTS, "tree.py"),
            shape,
            self.slots,
        ]

    def used(self) -> dict[int, int]:
        """CPU ns by pid, as each process last recorded it."""
        with open(self.slots, "rb") as file:
            return {pid: ns for pid, ns in SLOT.iter_unpack(file.read()) if pid}

    def used_ms(self) -> float:
        return sum(self.used().values()) / 1e6

    def alive(self) -> list[str]:
        """The processes, zombies aside, whose command line names the slots."""
        listing = subprocess.run(
            ["ps", "-A", "-ww", "-o", "pid=,stat=,args="],
            capture_output=True,
            text=True,
            check=True,
        ).stdout
        return [
            line
            for line in listing.splitlines()
            if self.slots in line and not line.split()[1].startswith("Z")
        ]


class Run:
    """cputimeout started as its caller would start it."""

    def __init__(
        self,
        command: list[str],
        cpu_ms: int = FAR,
        wall_ms: int = FAR,
        own_session: bool = True,
    ) -> None:
        caller_read, self.caller = os.pipe()
        self.status, status_write = os.pipe()
        self.started = time.monotonic()
        self.process = subprocess.Popen(
            [
                PROGRAM,
                str(cpu_ms),
                str(wall_ms),
                str(caller_read),
                str(status_write),
                *command,
            ],
            pass_fds=(caller_read, status_write),
            start_new_session=own_session,
            process_group=None if own_session else 0,
        )
        os.close(caller_read)
        os.close(status_write)

    def read_status(self, timeout: float = 30) -> bytes:
        """All the status pipe says until it closes."""
        said = b""
        while True:
            if not select.select([self.status], [], [], timeout)[0]:
                raise AssertionError(f"status pipe still open, said {said!r}")
            data = os.read(self.status, 100)
            if not data:
                return said
            said += data

    def finish(self) -> tuple[Status, float]:
        """The status line and the CPU ms wait4 gives for the program."""
        line = self.read_status().decode()
        _, code, usage = os.wait4(self.process.pid, 0)
        self.process.returncode = os.waitstatus_to_exitcode(code)
        os.close(self.caller)
        os.close(self.status)
        assert self.process.returncode == 0, self.process.returncode
        assert line.endswith("\n") and line.count("\n") == 1, line
        why, kind, value = line.split()
        return (
            Status(why, kind, int(value)),
            (usage.ru_utime + usage.ru_stime) * 1000,
        )


@contextlib.contextmanager
def hogs(count: int) -> Iterator[None]:
    running = [
        subprocess.Popen([sys.executable, "-c", "while True: pass"])
        for _ in range(count)
    ]
    try:
        yield
    finally:
        for hog in running:
            hog.kill()
            hog.wait()


class Case(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = directory.name

    def tree(self, shape: str) -> Tree:
        return Tree(self.directory, shape)

    def assert_gone(self, tree: Tree) -> None:
        deadline = time.monotonic() + 5
        while alive := tree.alive():
            if time.monotonic() > deadline:
                for line in alive:
                    os.kill(int(line.split()[0]), signal.SIGKILL)
                self.fail(f"still running: {alive}")
            time.sleep(0.01)


class CpuStop(Case):
    def check(self, shape: str, limit_ms: int, late_ms: int, load: int) -> None:
        with hogs(load):
            tree = self.tree(shape)
            status, waited_ms = Run(tree.command, cpu_ms=limit_ms).finish()
        used_ms = tree.used_ms()
        print(
            f"{shape} limit={limit_ms} hogs={load}:"
            f" tree recorded {used_ms:.0f}, wait4 {waited_ms:.0f}",
            file=sys.stderr,
        )
        self.assertEqual((status.why, status.value), ("cpu", signal.SIGKILL))
        self.assertGreaterEqual(used_ms, limit_ms - EXIT_MS)
        # Only Linux, where the program reaps every process of the tree, has
        # all of it in wait4's total.
        if LINUX:
            self.assertGreaterEqual(waited_ms, limit_ms)
        if not load:
            self.assertLessEqual(used_ms, limit_ms + late_ms)
        self.assert_gone(tree)

    def both(self, shape: str, late_ms: int = 50) -> None:
        for load in (0, 4):
            with self.subTest(hogs=load):
                self.check(shape, 1000, late_ms, load)

    def test_forks_and_reaps(self) -> None:
        self.both("fork_reap")

    def test_orphaned_child(self) -> None:
        self.both("orphan")

    def test_zombie_child(self) -> None:
        self.both("zombie")

    def test_unreaped_children(self) -> None:
        self.both("unreaped")

    def test_four_computing_at_once(self) -> None:
        self.both("four", late_ms=150)

    def test_short_limit(self) -> None:
        self.check("fork_reap", 300, 50, 0)

    def test_short_lived_children(self) -> None:
        # macOS counts half of what it cannot be sure of
        self.check("short_workers", 500, 50 if LINUX else 550, 0)

    def test_beside_a_child_that_discards_its_own(self) -> None:
        self.check("discards_beside", 1000, 50, 0)

    def test_reaped_by_wrappers_that_end(self) -> None:
        self.check("wrapped", 1000, 50, 0)

    def test_after_a_child_that_discarded_its_own(self) -> None:
        self.check("discards_then_short", 500, 50 if LINUX else 550, 0)


class Count(Case):
    def test_never_exceeds_what_wait4_gives(self) -> None:
        for shape, limit_ms in (
            ("fork_reap_and_exit", FAR),
            ("fork_reap", 1000),
            ("wrapped", 1000),
            ("orphan", 1000),
            ("zombie", 1000),
            ("unreaped", 1000),
            ("four", 1000),
        ):
            with self.subTest(shape=shape):
                tree = self.tree(shape)
                output = subprocess.run(
                    [COUNT_TEST, str(limit_ms), *tree.command],
                    capture_output=True,
                    text=True,
                    check=True,
                ).stdout
                counted, reaped = map(int, output.split())
                # Linux reaps every process of the tree; elsewhere the orphaned
                # ones are only in the tree's own records.
                total = reaped if LINUX else max(reaped, tree.used_ms() + EXIT_MS)
                self.assertLessEqual(counted, total)
                self.assertGreaterEqual(counted, min(limit_ms, 280))


class Ending(Case):
    def status_of(self, command: list[str], wall_ms: int = FAR) -> Status:
        return Run(command, wall_ms=wall_ms).finish()[0]

    def test_exit_statuses(self) -> None:
        for code in (0, 1, 2, 127):
            with self.subTest(code=code):
                status = self.status_of(["sh", "-c", f"exit {code}"])
                self.assertEqual(
                    (status.why, status.kind, status.value), ("exited", "exit", code)
                )

    def test_ended_by_a_signal(self) -> None:
        status = self.status_of(["sh", "-c", "kill -TERM $$"])
        self.assertEqual(
            (status.why, status.kind, status.value),
            ("exited", "signal", signal.SIGTERM),
        )

    def test_could_not_be_started(self) -> None:
        status = self.status_of([os.path.join(self.directory, "missing")])
        self.assertEqual(
            (status.why, status.kind, status.value), ("unstarted", "errno", 2)
        )

    def test_wall_stop(self) -> None:
        run = Run(["sleep", "30"], wall_ms=300)
        status, _ = run.finish()
        self.assertEqual((status.why, status.value), ("wall", signal.SIGKILL))
        self.assertGreaterEqual(time.monotonic() - run.started, 0.3)
        self.assertLess(time.monotonic() - run.started, 5)

    def test_discarded_child_counts_once(self) -> None:
        tree = self.tree("discarded")
        status, _ = Run(tree.command, cpu_ms=500).finish()
        self.assertEqual((status.why, status.kind, status.value), ("exited", "exit", 0))

    def test_briefly_discarded_child_counts_once(self) -> None:
        # macOS counts one discard inside another twice: README
        nested = ("discards_nested",) if LINUX else ()
        for shape in ("discards_briefly", *nested):
            with self.subTest(shape=shape):
                tree = self.tree(shape)
                status, _ = Run(tree.command, cpu_ms=500).finish()
                self.assertEqual(
                    (status.why, status.kind, status.value), ("exited", "exit", 0)
                )

    def test_stops_others_in_the_group(self) -> None:
        # not one of the command's: the caller's own, put in the group
        run = Run(["sleep", "30"], wall_ms=500, own_session=False)
        other = subprocess.Popen(["sleep", "30"], process_group=run.process.pid)
        self.addCleanup(other.kill)
        self.assertEqual(run.finish()[0].why, "wall")
        self.assertEqual(other.wait(timeout=5), -signal.SIGKILL)

    @unittest.skipUnless(
        os.environ.get("GITHUB_ACTIONS"), "needs a CI runner's passwordless sudo"
    )
    def test_waits_for_what_it_cannot_kill(self) -> None:
        run = Run(["sh", "-c", "sudo -n sleep 2 & sleep 0.5"], own_session=False)
        # the rest of the group is stopped while it waits
        other = subprocess.Popen(["sleep", "30"], process_group=run.process.pid)
        self.addCleanup(other.kill)
        self.assertEqual(other.wait(timeout=1.5), -signal.SIGKILL)
        self.assertEqual(run.finish()[0].why, "exited")
        self.assertGreaterEqual(time.monotonic() - run.started, 1.9)

    def test_exit_leaves_nothing(self) -> None:
        tree = self.tree("leave")
        self.assertEqual(Run(tree.command).finish()[0].why, "exited")
        self.assert_gone(tree)

    def test_must_lead_its_group(self) -> None:
        caller_read, caller_write = os.pipe()
        status_read, status_write = os.pipe()
        result = subprocess.run(
            [PROGRAM, "1", "1", str(caller_read), str(status_write), "true"],
            check=False,
            pass_fds=(caller_read, status_write),
            capture_output=True,
            text=True,
        )
        for fd in (caller_read, caller_write, status_read, status_write):
            os.close(fd)
        self.assertEqual(result.returncode, 2)
        self.assertIn("leader of a process group", result.stderr)


@unittest.skipUnless(LINUX, "holds up the exec with a Linux file lease")
class SlowStart(Case):
    """The command's exec blocks, as on a stalled network file system."""

    F_SETLEASE = 1024

    def setUp(self) -> None:
        super().setUp()
        self.command = os.path.join(self.directory, "held")
        with open(self.command, "w") as file:
            file.write("#!/bin/sh\n")
        os.chmod(self.command, 0o755)
        # the lease holder is told of the exec by SIGIO, and keeps the lease
        self.addCleanup(signal.signal, signal.SIGIO, signal.getsignal(signal.SIGIO))
        signal.signal(signal.SIGIO, signal.SIG_IGN)
        held = os.open(self.command, os.O_RDONLY)
        self.addCleanup(os.close, held)
        fcntl.fcntl(held, self.F_SETLEASE, fcntl.F_WRLCK)

    def test_wall_stop(self) -> None:
        run = Run([self.command], wall_ms=300)
        status, _ = run.finish()
        self.assertEqual((status.why, status.value), ("wall", signal.SIGKILL))

    def test_caller_gone(self) -> None:
        run = Run([self.command])
        time.sleep(0.1)
        os.close(run.caller)
        self.assertEqual(run.read_status(timeout=5), b"")
        os.close(run.status)
        self.assertEqual(run.process.wait(), 1)


class CallerKilled(Case):
    # 0 is during start-up, before the first reading
    DELAYS = (0, 0.001, 0.003, 0.01, 0.03, 0.5)

    def kill_caller(self, tree: Tree, delay: float) -> None:
        """Forks a caller that starts the program, and SIGKILLs it."""
        ready_read, ready_write = os.pipe()
        caller = os.fork()
        if caller == 0:
            _run = Run(tree.command)  # held: it owns the pipes
            os.write(ready_write, b"x")
            while True:
                signal.pause()
        os.close(ready_write)
        self.assertEqual(os.read(ready_read, 1), b"x")
        os.close(ready_read)
        time.sleep(delay)
        os.kill(caller, signal.SIGKILL)
        os.waitpid(caller, 0)

    def check(self, shape: str, processes: int) -> None:
        for delay in self.DELAYS:
            with self.subTest(delay=delay):
                tree = self.tree(shape)
                self.kill_caller(tree, delay)
                self.assert_gone(tree)
        self.assertEqual(len(tree.used()), processes, "the tree never grew")

    def test_forks_twice(self) -> None:
        self.check("twice", 3)

    @unittest.skipUnless(
        LINUX,
        "macOS has no child subreaper: a process that left the group and lost"
        " its parent is not covered",
    )
    def test_child_that_left_the_group(self) -> None:
        self.check("escape", 2)


class ProgramKilled(Case):
    def test_status_pipe_closes_with_no_line(self) -> None:
        # 0 is during start-up; by the last the command surely runs
        for delay in (0, 0.001, 0.003, 0.01, 0.5):
            with self.subTest(delay=delay):
                tree = self.tree("twice")
                run = Run(tree.command)
                time.sleep(delay)
                run.process.kill()
                try:
                    self.assertEqual(run.read_status(timeout=5), b"")
                    if delay == 0.5:
                        self.assertTrue(tree.alive(), "the command never ran")
                finally:
                    # as its caller does then
                    with contextlib.suppress(ProcessLookupError):
                        os.killpg(run.process.pid, signal.SIGKILL)
                    run.process.wait()
                    os.close(run.caller)
                    os.close(run.status)
                self.assert_gone(tree)


if __name__ == "__main__":
    unittest.main()
