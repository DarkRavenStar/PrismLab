# tools/test_memory_cap.py
# Test launcher: runs one test command inside a Windows Job Object that caps the commit of every process it starts.
"""Usage: python -I tools/test_memory_cap.py [--limit-mb N] [--report FILE] -- <test command...>

check.py hands this script to CMake as CMAKE_TEST_LAUNCHER, so every ctest test target runs through it.
Why: on 2026-11-18 two pool tests committed 20 GB and 36 GB and grew the pagefile by 24 GB. No test may commit more than
1 GB (DEFAULT_LIMIT_MB). The cap is JOB_OBJECT_LIMIT_PROCESS_MEMORY, so an allocation past it fails inside the test (the
test then fails by itself) and, in any case, the peak commit of the heaviest process is read back after the run:
a peak above the cap, or a nonzero exit while the peak is within 5 percent of the cap, makes this launcher print
"memory cap exceeded" with the command and exit EXIT_MEMORY_CAP. With --report the same line is appended to FILE, which
check.py reads to name the offending test. Standard library (ctypes) only; on other systems the command just runs.
Exit code = the test's exit code, or EXIT_MEMORY_CAP (98).
"""
import argparse
import os
import subprocess
import sys

DEFAULT_LIMIT_MB = 1024
EXIT_MEMORY_CAP = 98
NEAR_CAP_FRACTION = 0.95  # a failing test whose peak reached this share of the cap is blamed on the cap
JOB_OBJECT_LIMIT_PROCESS_MEMORY = 0x00000100
JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS = 9


def run_capped(command, limit_bytes):
    """Runs `command` under the cap. Returns (exit code, peak commit bytes of the heaviest process, or None when unmeasured)."""
    if os.name != "nt":
        return subprocess.run(command).returncode, None
    import ctypes
    from ctypes import wintypes

    class BasicLimits(ctypes.Structure):
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
                    ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
                    ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD), ("SchedulingClass", wintypes.DWORD)]

    class IoCounters(ctypes.Structure):
        _fields_ = [(name, ctypes.c_uint64) for name in ("ReadOps", "WriteOps", "OtherOps", "ReadBytes", "WriteBytes", "OtherBytes")]

    class ExtendedLimits(ctypes.Structure):
        _fields_ = [("BasicLimitInformation", BasicLimits), ("IoInfo", IoCounters), ("ProcessMemoryLimit", ctypes.c_size_t),
                    ("JobMemoryLimit", ctypes.c_size_t), ("PeakProcessMemoryUsed", ctypes.c_size_t),
                    ("PeakJobMemoryUsed", ctypes.c_size_t)]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateJobObjectW.restype = wintypes.HANDLE
    kernel32.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    kernel32.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    kernel32.QueryInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p]
    kernel32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    job = kernel32.CreateJobObjectW(None, None)
    limits = ExtendedLimits()
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY
    limits.ProcessMemoryLimit = limit_bytes
    capped = bool(job) and kernel32.SetInformationJobObject(job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS,
                                                            ctypes.byref(limits), ctypes.sizeof(limits))
    process = subprocess.Popen(command)
    if capped:
        # The test may touch memory before it is in the job; the first allocations are far below the cap, and children
        # it starts later inherit the job.
        capped = bool(kernel32.AssignProcessToJobObject(job, wintypes.HANDLE(int(process._handle))))
    code = process.wait()
    peak = None
    if capped:
        info = ExtendedLimits()
        if kernel32.QueryInformationJobObject(job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS, ctypes.byref(info),
                                              ctypes.sizeof(info), None):
            peak = info.PeakProcessMemoryUsed
    if job:
        kernel32.CloseHandle(job)
    return code, peak


def main():
    arguments = sys.argv[1:]
    if "--" not in arguments:
        sys.exit(__doc__)
    split = arguments.index("--")
    parser = argparse.ArgumentParser()
    parser.add_argument("--limit-mb", type=int, default=DEFAULT_LIMIT_MB)
    parser.add_argument("--report", default="")
    options = parser.parse_args(arguments[:split])
    command = arguments[split + 1:]
    limit = options.limit_mb * 1024 * 1024
    code, peak = run_capped(command, limit)
    if peak is not None and (peak > limit or (code != 0 and peak >= limit * NEAR_CAP_FRACTION)):
        line = f"memory cap exceeded: peak commit {peak / 2**20:.0f} MB > {options.limit_mb} MB: {' '.join(command)}"
        print(line, file=sys.stderr)
        if options.report:
            with open(options.report, "a", encoding="utf-8") as handle:
                handle.write(line + "\n")
        return EXIT_MEMORY_CAP
    if code != 0 and peak is not None:
        # A single request larger than the cap fails without the peak getting near it; say that the cap was in force.
        print(f"(test ran under a {options.limit_mb} MB per-process commit cap; peak {peak / 2**20:.0f} MB)", file=sys.stderr)
    return code


if __name__ == "__main__":
    sys.exit(main())
