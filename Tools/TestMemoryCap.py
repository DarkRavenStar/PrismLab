# Tools/TestMemoryCap.py
# Test launcher: runs one test command inside a Windows Job Object that caps the commit of every process it starts.
"""Usage:
  python -I Tools/TestMemoryCap.py [--limit-mb N] [--report FILE] -- <test command...>

Options:
  --limit-mb N
      The cap. Default 1 GB (DEFAULT_LIMIT_MB).

  --report FILE
      Appends the failure line to FILE. Check.py reads it to name the offending test.

Why:
  A runaway test can commit tens of gigabytes and grow the pagefile until the machine stalls.
  No test may commit more than 1 GB.

Who calls it:
  Check.py hands this script to CMake as CMAKE_TEST_LAUNCHER, so every ctest test target runs through it.
  CMake adds that launcher only to tests that run a target.
      So a CMakeLists.txt that registers a test of another program (`cmake -P`, a Python lint)
      puts ${CMAKE_TEST_LAUNCHER} in front of its command.
  Check.py names the tests that run without it.

How it works:
  The cap is JOB_OBJECT_LIMIT_PROCESS_MEMORY, so an allocation past it fails inside the test, and the test fails by itself.
  In any case the peak commit of the heaviest process is read back after the run.
  The launcher enters the job before it starts the test.
      So the test and everything it starts are inside from their first instruction.
  Standard library (ctypes) only. On other systems the command just runs.

Over the cap:
  A peak above the cap, or a nonzero exit while the peak is within 5 percent of the cap, counts.
  The launcher then prints "memory cap exceeded" with the command and exits EXIT_MEMORY_CAP.

Cap refused:
  When Windows refuses the job, the test does not run.
  The launcher prints "memory cap not applied", appends that line to FILE and exits EXIT_CAP_NOT_APPLIED.

Exit code: the test's exit code, EXIT_MEMORY_CAP (98) or EXIT_CAP_NOT_APPLIED (99).
"""

import argparse
import os
import subprocess
import sys

DEFAULT_LIMIT_MB = 1024
EXIT_MEMORY_CAP = 98
EXIT_CAP_NOT_APPLIED = 99
NEAR_CAP_FRACTION = 0.95  # a failing test whose peak reached this share of the cap is blamed on the cap
JOB_OBJECT_LIMIT_PROCESS_MEMORY = 0x00000100
JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS = 9


class CapNotApplied(Exception):
    """Windows did not create, limit or enter the job, so a command would run without the cap."""


def run_capped(command, limit_bytes):
    """Runs `command` under the cap. Returns (exit code, peak commit bytes of the heaviest process, or None when unmeasured).
    Raises CapNotApplied, without running the command, when the cap cannot be put in force."""

    if os.name != "nt":
        return subprocess.run(command).returncode, None

    import ctypes
    from ctypes import wintypes

    class BasicLimits(ctypes.Structure):
        _fields_ = [
            ("PerProcessUserTimeLimit", ctypes.c_int64),
            ("PerJobUserTimeLimit", ctypes.c_int64),
            ("LimitFlags", wintypes.DWORD),
            ("MinimumWorkingSetSize", ctypes.c_size_t),
            ("MaximumWorkingSetSize", ctypes.c_size_t),
            ("ActiveProcessLimit", wintypes.DWORD),
            ("Affinity", ctypes.c_size_t),
            ("PriorityClass", wintypes.DWORD),
            ("SchedulingClass", wintypes.DWORD),
        ]

    class IoCounters(ctypes.Structure):
        _fields_ = [(name, ctypes.c_uint64) for name in ("ReadOps", "WriteOps", "OtherOps", "ReadBytes", "WriteBytes", "OtherBytes")]

    class ExtendedLimits(ctypes.Structure):
        _fields_ = [
            ("BasicLimitInformation", BasicLimits),
            ("IoInfo", IoCounters),
            ("ProcessMemoryLimit", ctypes.c_size_t),
            ("JobMemoryLimit", ctypes.c_size_t),
            ("PeakProcessMemoryUsed", ctypes.c_size_t),
            ("PeakJobMemoryUsed", ctypes.c_size_t),
        ]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateJobObjectW.restype = wintypes.HANDLE
    kernel32.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    kernel32.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    kernel32.QueryInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p]
    kernel32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.GetCurrentProcess.restype = wintypes.HANDLE
    job = kernel32.CreateJobObjectW(None, None)
    limits = ExtendedLimits()
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY
    limits.ProcessMemoryLimit = limit_bytes

    # The launcher itself enters the job: every process it starts is inside from the start (a process assigned after it started
    # could already have started children of its own, which would stay outside).
    is_capped = (
        job
        and kernel32.SetInformationJobObject(job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS, ctypes.byref(limits), ctypes.sizeof(limits))
        and kernel32.AssignProcessToJobObject(job, kernel32.GetCurrentProcess())
    )

    if not is_capped:
        error = ctypes.get_last_error()

        if job:
            kernel32.CloseHandle(job)

        raise CapNotApplied(f"Windows error {error}")

    code = subprocess.run(command).returncode
    peak = None
    info = ExtendedLimits()

    if kernel32.QueryInformationJobObject(job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS, ctypes.byref(info), ctypes.sizeof(info), None):
        peak = info.PeakProcessMemoryUsed

    kernel32.CloseHandle(job)

    return code, peak


def report_line(line, report):
    """Prints a failure of the cap and appends it to the report file Check.py reads."""

    print(line, file=sys.stderr)

    if report:
        with open(report, "a", encoding="utf-8") as handle:
            handle.write(line + "\n")


def main():
    arguments = sys.argv[1:]

    if "--" not in arguments:
        sys.exit(__doc__)

    split = arguments.index("--")
    parser = argparse.ArgumentParser()
    parser.add_argument("--limit-mb", type=int, default=DEFAULT_LIMIT_MB)
    parser.add_argument("--report", default="")
    options = parser.parse_args(arguments[:split])
    command = arguments[split + 1 :]
    limit = options.limit_mb * 1024 * 1024

    try:
        code, peak = run_capped(command, limit)
    except CapNotApplied as error:
        report_line(f"memory cap not applied ({error}), test not run: {' '.join(command)}", options.report)

        return EXIT_CAP_NOT_APPLIED

    if peak is not None and (peak > limit or (code != 0 and peak >= limit * NEAR_CAP_FRACTION)):
        line = f"memory cap exceeded: peak commit {peak / 2**20:.0f} MB > {options.limit_mb} MB: {' '.join(command)}"
        report_line(line, options.report)

        return EXIT_MEMORY_CAP

    if code != 0 and peak is not None:
        # A single request larger than the cap fails without the peak getting near it; say that the cap was in force.
        print(f"(test ran under a {options.limit_mb} MB per-process commit cap; peak {peak / 2**20:.0f} MB)", file=sys.stderr)

    return code


if __name__ == "__main__":
    sys.exit(main())
