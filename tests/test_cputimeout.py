"""Tests of the built program on the process trees of tests/tree.c."""

import contextlib
import ctypes
import os
import select
import signal
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from collections.abc import Iterator
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PROGRAM = ROOT / "cputimeout"
TREE = ROOT / "tests" / "tree"
LINUX = sys.platform == "linux"
# the layout of struct report in tree.c
SLOT = struct.Struct("=QI4x")
HEADER_SIZE = 8
SLOTS = 65536
FAR_MS = 600_000
DEADLINE_S = 120


@dataclass(frozen=True)
class Totals:
    """What the tree's processes themselves said they used."""

    cpu_ms: float
    ended: int


class Report:
    def __init__(self, directory: str) -> None:
        self.path = Path(directory) / "report"
        with self.path.open("wb") as file:
            file.truncate(HEADER_SIZE + SLOTS * SLOT.size)

    def totals(self) -> Totals:
        data = self.path.read_bytes()
        (joined,) = struct.unpack_from("=I", data)
        slots = [
            SLOT.unpack_from(data, HEADER_SIZE + i * SLOT.size) for i in range(joined)
        ]
        return Totals(
            sum(cpu for cpu, _ in slots) / 1000, sum(ended for _, ended in slots)
        )


def read_to_end(fd: int, what: str, timeout_s: float = DEADLINE_S) -> bytes:
    data = b""
    deadline = time.monotonic() + timeout_s
    while True:
        ready, _, _ = select.select([fd], [], [], max(0.0, deadline - time.monotonic()))
        if not ready:
            raise AssertionError(f"{what} is still open after {timeout_s} s")
        chunk = os.read(fd, 4096)
        if not chunk:
            return data
        data += chunk


def assert_no_survivors(lifeline: int) -> None:
    """Every process of a run holds the write end of the lifeline."""
    ready, _, _ = select.select([lifeline], [], [], 10)
    if not ready or os.read(lifeline, 1):
        raise AssertionError("a process of the tree survived")


def own_cpu_ms(pid: int) -> float:
    clock = ctypes.c_int()
    error = ctypes.CDLL(None).clock_getcpuclockid(pid, ctypes.byref(clock))
    if error:
        raise OSError(error, "clock_getcpuclockid")
    return time.clock_gettime(clock.value) * 1000


@dataclass
class Run:
    """A started cputimeout and this side of its pipes."""

    process: subprocess.Popen[bytes]
    caller: int
    status: int
    lifeline: int
    report: Report

    def line(self) -> str:
        return read_to_end(self.status, "the status pipe").decode()

    def waited_total_ms(self) -> float:
        """Linux: the CPU of everything the program reaped, without its own."""
        os.waitid(os.P_PID, self.process.pid, os.WEXITED | os.WNOWAIT)
        own = own_cpu_ms(self.process.pid)
        _, status, usage = os.wait4(self.process.pid, 0)
        self.process.returncode = os.waitstatus_to_exitcode(status)
        return (usage.ru_utime + usage.ru_stime) * 1000 - own


@contextmanager
def started(
    *command: str, cpu_ms: int = FAR_MS, wall_ms: int = FAR_MS
) -> Iterator[Run]:
    with tempfile.TemporaryDirectory() as directory:
        report = Report(directory)
        caller_r, caller_w = os.pipe()
        status_r, status_w = os.pipe()
        life_r, life_w = os.pipe()
        process = subprocess.Popen(
            [
                PROGRAM,
                str(cpu_ms),
                str(wall_ms),
                str(caller_r),
                str(status_w),
                *command,
            ],
            pass_fds=(caller_r, status_w, life_w),
            start_new_session=True,
            env=os.environ | {"TREE_REPORT": str(report.path)},
        )
        for fd in (caller_r, status_w, life_w):
            os.close(fd)
        run = Run(process, caller_w, status_r, life_r, report)
        try:
            yield run
        finally:
            if process.returncode is None:
                # first let the program stop what has left its group
                if run.caller >= 0:
                    os.close(run.caller)
                    run.caller = -1
                # the pipe closes as the program ends; unreaped, it still
                # holds its group's ID
                with contextlib.suppress(AssertionError):
                    read_to_end(status_r, "the status pipe", timeout_s=10)
                kill_group(process.pid)
                process.wait()
            for fd in (run.caller, status_r, life_r):
                if fd >= 0:
                    os.close(fd)


def kill_group(pid: int) -> None:
    try:
        os.killpg(pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        # macOS refuses a group that holds only exited processes
        pass


def tree(*arguments: str) -> list[str]:
    return [str(TREE), *arguments]


@contextmanager
def hogs(count: int) -> Iterator[None]:
    running = [subprocess.Popen(tree("hog")) for _ in range(count)]
    try:
        yield
    finally:
        for hog in running:
            hog.kill()
            hog.wait()


@dataclass(frozen=True)
class Shape:
    arguments: tuple[str, ...]
    # four or more processes compute at once
    many: bool = False
    # the kernel drops the time of an ignored child, so only the tree knows it
    ignores_sigchld: bool = False
    linux_only: bool = False


SHAPES = (
    Shape(("compute",)),
    Shape(("four",), many=True),
    Shape(("reap", "50")),
    Shape(("orphan",)),
    Shape(("zombie",)),
    Shape(("unreaped",)),
    Shape(("reapers", "50"), many=True),
    Shape(("ignore",), ignores_sigchld=True),
    Shape(("ignore-helper",), ignores_sigchld=True),
    Shape(("reap", "5"), linux_only=True),
    Shape(("reapers", "5"), many=True, linux_only=True),
    Shape(("orphan-session",), linux_only=True),
)
BATCH = Shape(("batch",), many=True)


class CpuStops(unittest.TestCase):
    def check(self, shape: Shape, limit_ms: int, load: int) -> None:
        with started(*tree(*shape.arguments), cpu_ms=limit_ms) as run:
            self.assertEqual(run.line(), "cpu-limit\n")
            # on macOS the program dies with its group, before anyone can reap the tree
            waited = run.waited_total_ms() if LINUX else run.process.wait()
            assert_no_survivors(run.lifeline)
            said = run.report.totals()
            total = waited if LINUX and not shape.ignores_sigchld else said.cpu_ms
        late = total - limit_ms
        print(
            f"lateness {' '.join(shape.arguments)}: limit {limit_ms} ms, {load} hogs, "
            f"{late:.1f} ms late, {said.ended} ended",
            flush=True,
        )
        self.assertGreaterEqual(total, limit_ms, "stopped early")
        if not load:
            allowed = (150 if shape.many else 50) + (0 if LINUX else 15 * said.ended)
            self.assertLessEqual(late, allowed)

    def check_shapes(self, limit_ms: int, load: int) -> None:
        for shape in SHAPES:
            if shape.linux_only and not LINUX:
                continue
            with self.subTest(shape=shape.arguments), hogs(load):
                self.check(shape, limit_ms, load)

    def test_at_no_load(self) -> None:
        self.check_shapes(1000, load=0)

    def test_beside_four_hogs(self) -> None:
        self.check_shapes(1000, load=4)

    def test_a_limit_of_0_3_s(self) -> None:
        self.check_shapes(300, load=0)

    def test_fifty_processes_at_0_3_s(self) -> None:
        self.check(BATCH, 300, load=0)

    def test_fifty_processes_at_10_s(self) -> None:
        self.check(BATCH, 10_000, load=0)


class StatusLine(unittest.TestCase):
    def line_of(self, *command: str, **limits: int) -> str:
        with started(*command, **limits) as run:
            line = run.line()
            assert_no_survivors(run.lifeline)
            return line

    def test_exit_codes(self) -> None:
        for code in (0, 1, 2, 126, 127):
            with self.subTest(code=code):
                self.assertEqual(
                    self.line_of(*tree("exit", str(code))), f"exited code {code}\n"
                )

    def test_death_by_signal(self) -> None:
        self.assertEqual(self.line_of(*tree("signal", "15")), "exited signal 15\n")

    def test_a_stopped_command_has_not_exited(self) -> None:
        self.assertEqual(self.line_of(*tree("traced"), wall_ms=500), "wall-limit\n")

    def test_a_command_that_cannot_start(self) -> None:
        self.assertEqual(self.line_of("/nonexistent"), "not-started 2\n")

    def test_a_sleeping_command_is_stopped_at_the_wall_limit(self) -> None:
        begin = time.monotonic()
        self.assertEqual(self.line_of(*tree("sleep"), wall_ms=500), "wall-limit\n")
        self.assertGreaterEqual(time.monotonic() - begin, 0.5)

    def test_the_caller_closing_its_pipe(self) -> None:
        with started(*tree("sleep")) as run:
            os.close(run.caller)
            run.caller = -1
            self.assertEqual(run.line(), "caller-gone\n")
            assert_no_survivors(run.lifeline)

    def test_the_command_does_not_get_the_status_descriptor(self) -> None:
        check = "import os, sys; os.fstat(int(sys.argv[1]))"
        with tempfile.TemporaryFile() as status:
            caller_r, caller_w = os.pipe()
            done = subprocess.run(
                [
                    PROGRAM,
                    "1000",
                    "10000",
                    str(caller_r),
                    str(status.fileno()),
                    sys.executable,
                    "-c",
                    check,
                    str(status.fileno()),
                ],
                pass_fds=(caller_r, status.fileno()),
                start_new_session=True,
                capture_output=True,
                check=False,
            )
            os.close(caller_r)
            os.close(caller_w)
            status.seek(0)
            self.assertEqual(status.read(), b"exited code 1\n", done.stderr)


# The caller of its own: it holds the only writer of the caller's pipe and the
# only reader of the status pipe.
CALLER = """
import os, subprocess, sys, time
caller_r, caller_w = os.pipe()
status_r, status_w = os.pipe()
life = int(sys.argv[1])
subprocess.Popen(
    [sys.argv[2], "600000", "600000", str(caller_r), str(status_w), *sys.argv[3:]],
    pass_fds=(caller_r, status_w, life),
    start_new_session=True,
)
os.close(caller_r)
os.close(status_w)
print("started", flush=True)
time.sleep(600)
"""

STRUCTURES = ("twice", "leave", "escape-seen", "storm") + (("escape",) if LINUX else ())


class Survivors(unittest.TestCase):
    def kill_the_caller(self, delay_s: float, *command: str) -> None:
        life_r, life_w = os.pipe()
        caller = subprocess.Popen(
            [sys.executable, "-c", CALLER, str(life_w), PROGRAM, *command],
            pass_fds=(life_w,),
            stdout=subprocess.PIPE,
        )
        os.close(life_w)
        try:
            self.assertEqual(
                caller.stdout.readline() if caller.stdout else b"", b"started\n"
            )
            time.sleep(delay_s)
        finally:
            caller.kill()
            caller.wait()
            if caller.stdout:
                caller.stdout.close()
        try:
            assert_no_survivors(life_r)
        finally:
            os.close(life_r)

    def test_the_caller_killed_during_start_up(self) -> None:
        for delay_s in (0, 0.001, 0.005, 0.02):
            for command in (tree("sleep"), tree("twice", "sleep")):
                with self.subTest(delay_s=delay_s, command=command[1:]):
                    self.kill_the_caller(delay_s, *command)

    def test_the_caller_killed(self) -> None:
        for structure in STRUCTURES:
            with self.subTest(structure=structure):
                self.kill_the_caller(0.6, *tree(structure, "sleep"))

    def test_a_cpu_stop(self) -> None:
        for structure in STRUCTURES:
            with (
                self.subTest(structure=structure),
                started(*tree(structure, "compute"), cpu_ms=600) as run,
            ):
                self.assertEqual(run.line(), "cpu-limit\n")
                assert_no_survivors(run.lifeline)

    def test_the_command_exiting(self) -> None:
        for structure in STRUCTURES:
            with (
                self.subTest(structure=structure),
                started(*tree(structure, "exit")) as run,
            ):
                self.assertEqual(run.line(), "exited code 0\n")
                assert_no_survivors(run.lifeline)

    def test_the_program_killed_closes_the_status_pipe_without_a_line(self) -> None:
        for delay_s in (0, 0.001, 0.005, 0.3):
            with self.subTest(delay_s=delay_s), started(*tree("sleep")) as run:
                time.sleep(delay_s)
                run.process.kill()
                self.assertEqual(run.line(), "")


class CommandLine(unittest.TestCase):
    def test_version_names_the_commit(self) -> None:
        commit = subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        )
        version = subprocess.check_output([PROGRAM, "--version"], text=True)
        self.assertEqual(version, f"cputimeout {commit}")

    def test_bad_arguments_are_refused(self) -> None:
        for arguments in (
            ["0", "1000", "0", "1", "true"],
            ["1s", "1000", "3", "4", "true"],
        ):
            with self.subTest(arguments=arguments):
                done = subprocess.run(
                    [PROGRAM, *arguments],
                    start_new_session=True,
                    capture_output=True,
                    check=False,
                )
                self.assertEqual(done.returncode, 2)
                self.assertIn(b"usage:", done.stderr)

    def test_a_program_that_does_not_lead_its_group_is_refused(self) -> None:
        caller_r, caller_w = os.pipe()
        status_r, status_w = os.pipe()
        done = subprocess.run(
            [PROGRAM, "1000", "1000", str(caller_r), str(status_w), "true"],
            pass_fds=(caller_r, status_w),
            capture_output=True,
            check=False,
        )
        for fd in (caller_r, caller_w, status_r, status_w):
            os.close(fd)
        self.assertEqual(done.returncode, 2)
        self.assertIn(b"leader of a new process group", done.stderr)


if __name__ == "__main__":
    unittest.main()
