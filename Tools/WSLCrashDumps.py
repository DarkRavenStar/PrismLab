# Tools/WSLCrashDumps.py
# Crash dumps a Linux test step leaves in %TEMP%/wsl-crashes: fail the step, name them, delete them.
"""Usage: python -I Tools/WSLCrashDumps.py --selftest    # synthetic dump files in a temporary folder, no WSL needed

Called by: Tools/Check.py, around the Linux test and smoke steps it runs through WSL and around its sanitizer step.
WSL writes one dump per crashed Linux process to %TEMP%/wsl-crashes, named
    wsl-crash-<time>-<pid>-<executable path with '_' for '/'>-<signal>.dmp
and the step that caused it can still report success (a test that expects a child to crash), so the dumps pile up unseen.
A step lists the folder before it starts (list_dumps) and judges the new files afterwards (judge_step):
  - a new dump of a program below the step's build folder fails the step, is reported with program, pid, signal and size,
    and is deleted;
  - any other new file (another project crashing in WSL at the same time) is reported and kept;
  - files that were there before the step are never touched.
Exit code (--selftest): 0 ok, 1 a check failed, 2 bad usage.
"""

import os
import re
import sys
import tempfile
import time
from pathlib import Path

DUMP_FOLDER_NAME = "wsl-crashes"
DUMP_NAME = re.compile(r"^wsl-crash-\d+-(?P<pid>\d+)-(?P<program>.+)-(?P<signal>\d+)\.dmp$")
BYTES_PER_MEGABYTE = 1024 * 1024


def dump_folder():
    """%TEMP%/wsl-crashes: where WSL on Windows writes its dumps."""

    return Path(os.environ.get("TEMP") or tempfile.gettempdir()) / DUMP_FOLDER_NAME


def scan_dumps(folder):
    """(names of the files in the dump folder, why it could not be read or ""). A folder that does not exist is empty and
    fine: no process has crashed yet."""

    try:
        with os.scandir(folder) as entries:
            return {entry.name for entry in entries if entry.is_file()}, ""
    except FileNotFoundError:
        return set(), ""
    except OSError as error:
        return set(), str(error)


def list_dumps(folder):
    """The names of scan_dumps; empty also when the folder cannot be read (judge_step says so)."""

    return scan_dumps(folder)[0]


def program_prefix(wsl_build_folder):
    """How the program part of a dump name starts for every executable below `wsl_build_folder` (a /mnt/... path)."""

    return wsl_build_folder.rstrip("/").replace("/", "_") + "_"


def size_text(path):
    try:
        return f"{path.stat().st_size / BYTES_PER_MEGABYTE:.1f} MB"
    except OSError:
        return "size unknown"


def judge_step(folder, before, prefixes, code, label, reported=None, noted=None):
    """Judges the files that appeared in `folder` since `before` (list_dumps).

    Arguments:
      - `prefixes`: one program_prefix, or a tuple of them for a step that uses several build folders.
        They tell the step's own programs apart.
      - `before`: the names judged here are added to it, so a later call with the same set reports only newer files.
      - `reported`: when given, the names reported as the step's own are also added to it.
      - `noted`: a kept file whose name is in it is left out of the note. The names the note lists are added to it.

    Returns (code, failure text, note):
      - The code is non-zero when the step's own programs left a dump. Those files are deleted.
      - It is also non-zero when the folder could not be read, so nothing was checked.
      - The failure text starts with '---' like Check.py's other failure blocks.
      - The note lists the new files that were kept.
      - Either text is empty when there is nothing to say."""

    prefixes = (prefixes,) if isinstance(prefixes, str) else tuple(prefixes)
    own, kept = [], []
    names, unreadable = scan_dumps(folder)
    time.sleep(1)  # WSL may publish the dump just after the process exits.
    later_names, later_unreadable = scan_dumps(folder)
    names.update(later_names)
    unreadable = unreadable or later_unreadable
    new = names - before
    before.update(new)

    for name in sorted(new):
        path = Path(folder) / name
        size = size_text(path)
        match = DUMP_NAME.match(name)
        prefix = None if match is None else next((p for p in prefixes if match["program"].startswith(p)), None)

        if prefix is None:
            if noted is None or name not in noted:
                kept.append(f"{name} ({size})")

            if noted is not None:
                noted.add(name)

            continue

        try:
            path.unlink()
            state = "deleted"
        except OSError as error:
            state = f"NOT deleted: {error}"

        program = match["program"][len(prefix) :]
        own.append(f"{program} (pid {match['pid']}, signal {match['signal']}, {size}, {state})")

        if reported is not None:
            reported.add(name)

    failure, note = "", ""

    if own:
        code = code or 1
        failure = f"--- {label}: {len(own)} WSL crash dump(s) from this step in {folder}:\n" + "\n".join(own)

    if kept:
        note = f"{label}: {len(kept)} new file(s) in {folder} from other programs, kept: " + ", ".join(kept)

    if unreadable:  # nothing was listed, so there is no other text to keep
        code = code or 1
        failure = f"--- {label}: {folder} could not be read, crash dumps were not checked: {unreadable}"

    return code, failure, note


def selftest():
    failures = []

    def expect(condition, what):
        if not condition:
            failures.append(what)

    prefix = program_prefix("/mnt/c/work/repo/Build/LinuxClang")
    old_dump = "wsl-crash-100-1-_mnt_c_work_repo_Build_LinuxClang_Bin_Debug_crash_child-6.dmp"
    own_dump = "wsl-crash-200-42-_mnt_c_work_repo_Build_LinuxClang_Bin_Debug_crash_child-11.dmp"
    other_preset = "wsl-crash-200-43-_mnt_c_work_repo_Build_LinuxClangASanUBSan_Bin_Debug_crash_child-11.dmp"
    other_project = "wsl-crash-200-44-_home_someone_other_project_engine-11.dmp"

    with tempfile.TemporaryDirectory() as temporary:
        folder = Path(temporary) / DUMP_FOLDER_NAME
        expect(list_dumps(folder) == set(), "a missing folder lists as empty")
        expect(judge_step(folder, set(), prefix, 0, "step") == (0, "", ""), "a missing folder passes the step")
        folder.mkdir()
        (folder / old_dump).write_bytes(b"old")

        before = list_dumps(folder)
        (folder / own_dump).write_bytes(b"x" * (2 * BYTES_PER_MEGABYTE))  # appears while the step runs
        code, failure, note = judge_step(folder, before, prefix, 0, "linux-clang test")
        expect(code != 0, "a new dump of the step fails it")
        expect(failure.startswith("--- linux-clang test:"), "the failure block names the step")

        for part in ("Bin_Debug_crash_child", "pid 42", "signal 11", "2.0 MB", "deleted"):
            expect(part in failure, f"the failure block says {part!r}")

        expect(note == "", "no note without kept files")
        expect(not (folder / own_dump).exists(), "the step's dump is deleted")
        expect((folder / old_dump).exists(), "a dump from before the step stays")

        before = list_dumps(folder)
        (folder / other_preset).write_bytes(b"preset")
        (folder / other_project).write_bytes(b"project")
        code, failure, note = judge_step(folder, before, prefix, 0, "linux-clang test")
        expect(code == 0 and failure == "", "other programs' dumps do not fail the step")
        expect(other_preset in note and other_project in note, "other programs' dumps are reported")
        expect((folder / other_preset).exists() and (folder / other_project).exists(), "other programs' dumps stay")

        noted = {other_preset}
        code, failure, note = judge_step(folder, set(), "/nothing_", 0, "late", noted=noted)
        expect(other_preset not in note and other_project in note, "a file already noted is not listed again")
        expect(other_project in noted, "the listed names are collected")
        expect(judge_step(folder, set(), "/nothing_", 0, "late", noted=noted) == (0, "", ""), "a second look is quiet")

        expect(judge_step(folder, list_dumps(folder), prefix, 0, "step") == (0, "", ""), "nothing new, nothing to say")
        expect(judge_step(folder, list_dumps(folder), prefix, 8, "step")[0] == 8, "a failed step keeps its exit code")

        sanitizer = program_prefix("/mnt/c/work/repo/Build/LinuxClangASanUBSan")
        before = list_dumps(folder) - {other_preset}
        reported = set()
        code, failure, note = judge_step(folder, before, (prefix, sanitizer), 0, "sanitizers", reported)
        expect(code != 0 and "Bin_Debug_crash_child" in failure, "any of several build folders counts as the step's own")
        expect(reported == {other_preset}, "only the names reported as the step's own are collected")

        expect(judge_step(folder, before, (prefix, sanitizer), 0, "again") == (0, "", ""), "a file is judged only once")

        not_a_folder = Path(temporary) / "a-file"
        not_a_folder.write_bytes(b"file")
        expect(list_dumps(not_a_folder) == set(), "an unreadable folder lists as empty")
        code, failure, note = judge_step(not_a_folder, set(), prefix, 0, "step")
        expect(code != 0 and failure.startswith("--- step:") and "could not be read" in failure, "an unreadable folder fails the step")
        expect(judge_step(not_a_folder, set(), prefix, 8, "step")[0] == 8, "an unreadable folder keeps a failed step's code")

    for failure in failures:
        print("selftest failed:", failure)

    print("wsl_crash_dumps selftest: " + ("failed" if failures else "ok"))

    return 1 if failures else 0


def main():
    if sys.argv[1:] != ["--selftest"]:
        print("usage: python -I Tools/WSLCrashDumps.py --selftest")

        return 2

    return selftest()


if __name__ == "__main__":
    sys.exit(main())
