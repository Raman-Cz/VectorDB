"""What the machine does: memory and processor time of a process, sizes of folders, and quiet times."""
import ctypes
import os
import pathlib
import platform
import resource
import shutil
import subprocess
import sys
import time
from collections.abc import Callable

import psutil

QUIET_PERCENT = 15.0  # processor use of all other programs together, in percent of the whole machine


def processor_seconds(pid: int) -> float:
    """Time on all cores together, for the process."""
    times = psutil.Process(pid).cpu_times()
    return times.user + times.system


def memory(pid: int) -> dict:
    """`rss` counts all pages in memory, also pages of files that the system can drop at any time.
    `footprint` is what macOS charges to the process: pages that cannot simply be dropped."""
    return {"rss": psutil.Process(pid).memory_info().rss, "footprint": _footprint(pid)}


def _footprint(pid: int) -> int | None:
    if sys.platform != "darwin":
        return None
    # struct rusage_info_v0 of <sys/resource.h>: 16 bytes, then numbers of 64 bits. Number 7 is ri_phys_footprint.
    buffer = (ctypes.c_uint64 * 64)()
    if ctypes.CDLL("/usr/lib/libproc.dylib").proc_pid_rusage(pid, 0, ctypes.byref(buffer)) != 0:
        return None
    return buffer[2 + 7]


def folder_bytes(folder: pathlib.Path) -> dict:
    """`used` is the space on the disk. `length` is the sum of the file lengths, which can be larger if files have holes."""
    files = [path.stat() for path in pathlib.Path(folder).rglob("*") if path.is_file()]
    return {"used": sum(file.st_blocks * 512 for file in files), "length": sum(file.st_size for file in files), "files": len(files)}


def stop_if_disk_is_nearly_full(folder: pathlib.Path, needed: int = 10 * 2**30) -> None:
    """A full disk would change the results, and it harms all other programs of this machine."""
    free = shutil.disk_usage(folder).free
    if free < needed:
        raise RuntimeError(f"only {free / 2**30:.1f} GiB are free on the disk of {folder}. Nothing was started")


def wait_until_settled(pid: int, ready: Callable[[], bool], timeout: float = 7200.0) -> float:
    """Waits until the product says `ready` and its process has been idle for 3 s, both without a break.
    Returns the moment when this quiet time began, so the 3 s are not in the result."""
    end = time.monotonic() + timeout
    quiet_since = time.monotonic()
    before = processor_seconds(pid)
    while time.monotonic() < end:
        time.sleep(0.25)
        now = processor_seconds(pid)
        busy = now - before > 0.25 * 0.05  # more than 5% of one core
        before = now
        if busy or not ready():
            quiet_since = time.monotonic()
        elif time.monotonic() - quiet_since >= 3.0:
            return quiet_since
    raise RuntimeError(f"process {pid} still works after {timeout} s")


def other_use_percent(seconds: float = 3.0) -> float:
    return psutil.cpu_percent(interval=seconds)


def wait_for_quiet(timeout: float = 900.0) -> float:
    """A number that was measured under load is wrong. So this raises an error if the machine stays busy."""
    end = time.monotonic() + timeout
    while (use := other_use_percent()) > QUIET_PERCENT:
        if time.monotonic() > end:
            raise RuntimeError(f"other programs use {use:.0f}% of the processor. Nothing was measured")
        time.sleep(5)
    return use


class OtherPrograms:
    """How much of the processor other programs used while a measurement ran, in percent of the whole machine.

    It takes the time of all processes, and subtracts our own time and that of our ended child processes.
    So it costs nothing during the measurement. It is a mean: a short burst of work can hide in it."""

    def __init__(self) -> None:
        self.start = self._now()

    def percent(self) -> float:
        wall, all_, ours = (after - before for before, after in zip(self.start, self._now()))
        return max(0.0, 100 * (all_ - ours) / (wall * (psutil.cpu_count() or 1)))

    @staticmethod
    def _now() -> tuple[float, float, float]:
        times = psutil.cpu_times()
        own = [resource.getrusage(who) for who in (resource.RUSAGE_SELF, resource.RUSAGE_CHILDREN)]
        return time.monotonic(), sum(times) - times.idle, sum(use.ru_utime + use.ru_stime for use in own)


def clone_folder(source: pathlib.Path, target: pathlib.Path) -> None:
    """A copy that shares its blocks with the original (`cp -c`), so it needs almost no space. A normal copy
    writes the holes of a file out: a damaged index of 16 MB that claims 404 GB filled our disk."""
    subprocess.run(["cp", "-cR", str(source), str(target)], check=True)


def without_private_paths(text: str, folders: dict[str, pathlib.Path]) -> str:
    """Result files go into git, so they must not show where a user keeps his files."""
    for name, folder in folders.items():
        for path in {str(folder), str(folder.absolute()), str(folder.resolve())} - {"."}:
            text = text.replace(path, f"<{name}>")
    return text.replace(str(pathlib.Path.home()), "~")


def commit_of(repository: pathlib.Path) -> str:
    """The commit of our own code. A `+` means that files were changed after it."""
    command = ["git", "-C", str(repository), "describe", "--always", "--exclude=*", "--dirty=+"]
    return subprocess.run(command, capture_output=True, text=True, check=True).stdout.strip()


def facts() -> dict:
    """The machine and its state, for the head of a result file."""

    def output(*command: str) -> str:
        return subprocess.run(command, capture_output=True, text=True, check=False).stdout.strip()

    return {
        "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "system": platform.platform(),
        "processor": output("sysctl", "-n", "machdep.cpu.brand_string") or platform.processor(),
        "cores": os.cpu_count(),
        "memory_bytes": psutil.virtual_memory().total,
        "load_average": os.getloadavg(),
        "power": output("pmset", "-g", "batt").split("\n")[0],
        "thermal": output("pmset", "-g", "therm"),
        "python": platform.python_version(),
    }
