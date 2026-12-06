"""Tests for the format and check commands of CodeFormat.py: which tool results count as a difference and which as a
failure. The tools are replaced, so no built binary and no clang-format are needed.
Usage: python -I tests/test_codeformat_py.py"""
import contextlib
import importlib.util
import io
import pathlib
import subprocess
import sys
import tempfile
from unittest import mock

SCRIPT = pathlib.Path(__file__).resolve().parents[2] / "CodeFormat.py"
specification = importlib.util.spec_from_file_location("codeformat_script", SCRIPT)
script = importlib.util.module_from_spec(specification)
specification.loader.exec_module(script)

CRASH_EXIT_CODE = -1073741819  # what Windows reports for an access violation
VIOLATION = b"a.cpp:1:4: error: code should be clang-formatted [-Wclang-format-violations]\n"
failures = 0


def Expect(name, condition):
    global failures
    print(("ok   " if condition else "FAIL ") + name)
    failures += 0 if condition else 1


def FormatWith(results, check, opted_in):
    """Runs format or check on one file. `results` are what the tool calls answer, in order: (exit code, stderr), or an
    exception to raise. Returns the command's exit code and the argument lists of the calls made."""
    calls = []
    pending = list(results)

    def Answer(command, **options):
        calls.append([str(part) for part in command])
        result = pending.pop(0)
        if isinstance(result, BaseException):
            raise result
        code, stderr = result
        if options.get("check") and code != 0:
            raise subprocess.CalledProcessError(code, command)
        empty = "" if options.get("text") else b""
        return subprocess.CompletedProcess(command, code, empty, stderr.decode() if options.get("text") else stderr)

    with tempfile.TemporaryDirectory() as folder:
        source = pathlib.Path(folder) / "a.cpp"
        source.write_bytes(b"int   x;\n")
        marker = pathlib.Path(folder) / ".codeformat"
        if opted_in:
            marker.write_text("Version: 1\n", encoding="utf-8")
        with mock.patch.object(script.subprocess, "run", Answer), contextlib.redirect_stdout(io.StringIO()):
            try:
                code = script.format_files([str(source)], check)
            except Exception as error:  # a traceback is not an answer: report it as no exit code
                code = repr(error)
    return code, calls


for check, command in ((True, "check"), (False, "format")):
    code, _ = FormatWith([(CRASH_EXIT_CODE, b"")], check, opted_in=True)
    Expect(command + ": a codeformat crash without output is a failure", code == 2)
    code, _ = FormatWith([(1, b"error: cannot read a.cpp\n")], check, opted_in=False)
    Expect(command + ": a clang-format error is a failure, not a difference", code == 2)
    code, _ = FormatWith([FileNotFoundError("clang-format")], check, opted_in=False)
    Expect(command + ": a missing clang-format is a failure", code == 2)

code, _ = FormatWith([(1, b"")], True, opted_in=True)
Expect("check: codeformat's exit code 1 means the file would change", code == 1)
code, _ = FormatWith([(1, b"")], False, opted_in=True)
Expect("format: codeformat's exit code 1 is a failure", code == 2)
code, calls = FormatWith([(1, VIOLATION)], True, opted_in=False)
Expect("check: a clang-format violation means the file would change", code == 1 and len(calls) == 1)
code, calls = FormatWith([(1, VIOLATION), (0, b"")], False, opted_in=False)
Expect("format: a clang-format violation rewrites the file", code == 0 and len(calls) == 2 and "-i" in calls[1])
code, _ = FormatWith([(1, VIOLATION), (1, b"error: cannot write a.cpp\n")], False, opted_in=False)
Expect("format: a failing clang-format -i is a failure", code == 2)
sys.exit(1 if failures else 0)
