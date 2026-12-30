"""Trees of processes for the tests: `tree.py SHAPE SLOTS`.

Each process keeps its pid and the CPU it has used in its own slot of the
shared file SLOTS, so a test can tell what the tree really used up to the
moment it was killed."""

import contextlib
import itertools
import mmap
import os
import signal
import struct
import sys
import time
from collections.abc import Callable
from functools import partial

SLOT = struct.Struct("qq")
SLOTS = 256


class Slots:
    def __init__(self, path: str) -> None:
        with open(path, "r+b") as file:
            self.memory = mmap.mmap(file.fileno(), 0)

    def record(self, slot: int) -> None:
        self.put(slot, os.getpid(), time.process_time_ns())

    def put(self, slot: int, pid: int, ns: int) -> None:
        # in one copy: pack_into zeroes the slot first, and a process killed
        # between the two loses what it had recorded
        at = slot * SLOT.size
        self.memory[at : at + SLOT.size] = SLOT.pack(pid, ns)

    def reap(self, slot: int, pid: int) -> None:
        """Reaps [pid] and records all it used, its exit included."""
        usage = os.wait4(pid, 0)[2]
        self.put(slot, pid, round((usage.ru_utime + usage.ru_stime) * 1e9))


def spin(slots: Slots, slot: int, seconds: float = float("inf")) -> None:
    """Computes for [seconds] of CPU."""
    slots.record(slot)
    while time.process_time() < seconds:
        slots.record(slot)


def wait_for_ever(slots: Slots, slot: int) -> None:
    slots.record(slot)
    while True:
        signal.pause()


def fork(body: Callable[[], None]) -> int:
    pid = os.fork()
    if pid == 0:
        body()
        os._exit(0)
    return pid


def fork_reap(slots: Slots, seconds: float = 0.1) -> None:
    """Forks one child after another, reaping each."""
    for slot in itertools.count(1):
        slots.reap(slot, fork(partial(spin, slots, slot, seconds)))
        slots.record(0)


def short_workers(slots: Slots) -> None:
    """Children that live about as long as one interval between readings."""
    fork_reap(slots, 0.01)


def reap_one(slots: Slots, slot: int) -> None:
    os.waitpid(fork(partial(spin, slots, slot, 0.1)), 0)


def wrapped(slots: Slots) -> None:
    """Each child that computes is reaped by a wrapper that then ends."""
    for slot in itertools.count(1):
        # the wrapper's total, its child's included, replaces the child's record
        slots.reap(slot, fork(partial(reap_one, slots, slot)))
        slots.record(0)


def fork_reap_and_exit(slots: Slots) -> None:
    for slot in (1, 2, 3):
        slots.reap(slot, fork(partial(spin, slots, slot, 0.1)))
    slots.record(0)


def orphan(slots: Slots) -> None:
    """A grandchild computes after its parent has ended."""

    def middle() -> None:
        fork(lambda: spin(slots, 2))

    slots.reap(1, fork(middle))
    wait_for_ever(slots, 0)


def zombie(slots: Slots) -> None:
    """A child ends and is never reaped while its parent computes."""
    fork(lambda: spin(slots, 1, 0.3))
    spin(slots, 0)


def unreaped(slots: Slots) -> None:
    """Children compute one after another and end; none is reaped."""
    for slot in (1, 2, 3, 4):
        ended, running = os.pipe()
        fork(partial(spin, slots, slot, 0.15))
        os.close(running)
        os.read(ended, 1)  # at the end of the child
        os.close(ended)
    spin(slots, 0)


def discarded(slots: Slots) -> None:
    """A child computes while its parent discards its children's statuses."""
    signal.signal(signal.SIGCHLD, signal.SIG_IGN)
    ended, running = os.pipe()
    fork(partial(spin, slots, 1, 0.3))
    os.close(running)
    os.read(ended, 1)
    time.sleep(0.5)


def discards_beside(slots: Slots) -> None:
    """One child discards its children's statuses while its parent forks and
    reaps."""

    def discarder() -> None:
        signal.signal(signal.SIGCHLD, signal.SIG_IGN)
        wait_for_ever(slots, SLOTS - 1)

    fork(discarder)
    fork_reap(slots)


def ends_discarded(body: Callable[[], None]) -> None:
    """Runs [body] in a child and discards it, but only for the moment in which
    it ends."""
    done, computing = os.pipe()
    ending, end = os.pipe()

    def child() -> None:
        body()
        os.write(computing, b"x")
        os.read(ending, 1)

    pid = fork(child)
    os.close(computing)
    os.read(done, 1)
    signal.signal(signal.SIGCHLD, signal.SIG_IGN)
    os.write(end, b"x")
    # its descriptors close before the system looks whether it is discarded
    with contextlib.suppress(ProcessLookupError):
        while True:
            os.kill(pid, 0)
            time.sleep(0.001)
    signal.signal(signal.SIGCHLD, signal.SIG_DFL)


def discards_briefly(slots: Slots) -> None:
    ends_discarded(partial(spin, slots, 1, 0.3))
    time.sleep(0.5)


def discards_nested(slots: Slots) -> None:
    """Two processes, one below the other, each discard their child briefly."""
    ends_discarded(partial(ends_discarded, partial(spin, slots, 1, 0.3)))
    time.sleep(0.5)


def discards_then_short(slots: Slots) -> None:
    """Short children after a child that discarded has ended."""

    def discarder() -> None:
        signal.signal(signal.SIGCHLD, signal.SIG_IGN)
        time.sleep(0.1)

    slots.reap(SLOTS - 1, fork(discarder))
    short_workers(slots)


def four(slots: Slots) -> None:
    for slot in (1, 2, 3):
        fork(partial(spin, slots, slot))
    spin(slots, 0)


def twice(slots: Slots) -> None:
    def child() -> None:
        fork(lambda: wait_for_ever(slots, 2))
        wait_for_ever(slots, 1)

    fork(child)
    wait_for_ever(slots, 0)


def escape(slots: Slots) -> None:
    """A child leaves the group and ends at once, orphaning its own child."""

    def child() -> None:
        os.setsid()
        fork(lambda: wait_for_ever(slots, 1))

    os.waitpid(fork(child), 0)
    wait_for_ever(slots, 0)


def leave(slots: Slots) -> None:
    """The command ends while its child still computes."""
    fork(lambda: spin(slots, 1))
    spin(slots, 0, 0.1)


SHAPES = {
    shape.__name__: shape
    for shape in (
        fork_reap,
        fork_reap_and_exit,
        short_workers,
        wrapped,
        orphan,
        zombie,
        unreaped,
        discarded,
        discards_beside,
        discards_briefly,
        discards_nested,
        discards_then_short,
        four,
        twice,
        escape,
        leave,
    )
}

if __name__ == "__main__":
    SHAPES[sys.argv[1]](Slots(sys.argv[2]))
