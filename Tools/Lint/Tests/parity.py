# Tools/Lint/Tests/parity.py
"""Proves prismlab_lint (the C++ engine) and Tools/lint.py (the Python engine) judge the same, and times both.

Usage: python -IB Tools/Lint/Tests/parity.py [--exe PATH] [--stress] [--timing [--repeat N]]
  report   both engines' report lines for every C++-supported rule of Tools/lint_rules.toml must be identical
  rows     every function row (name, length, first line, nesting depth and line, local types), every acronym finding, every
           banned-container use and every .cpp file anonymous_namespaces counts (prismlab_lint --dump against the same rows
           computed with Tools/lint.py and the codeformat program it runs) must match
  --stress also compares rows over a much wider tree (Source, Tests, Tools, ThirdParty, Examples, Platform; nothing exempt),
           a corpus of vendored and test code the rules were never tuned on, and the full reports over that tree with tight
           limits (max_lines 30, max_depth 1, allowances naming missing functions), so every failure and note line is compared
  --timing wall time in ms of `prismlab_lint --only <rules>` and of `python -IB Tools/lint.py --python --only <rules>`
Exit code 0 when everything matches, 1 on the first mismatching check (its first differences are printed).
"""
import argparse
import importlib.util
import re
import subprocess
import sys
import tempfile
import time
import tomllib
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[3]
DEFAULT_EXE = ROOT / "Tools" / "Lint" / "build" / "msvc" / "Release" / "prismlab_lint.exe"
CPP_RULES = ("hot_containers", "function_length", "local_types", "control_nesting", "acronyms", "anonymous_namespaces")
DIFFERENCES_SHOWN = 20  # mismatching lines printed per check
STRESS_DIRS = ["Source", "Tests", "Tools", "ThirdParty", "Examples", "Platform"]
MILLISECONDS = 1000.0


def load_lint():
    spec = importlib.util.spec_from_file_location("lint", ROOT / "Tools" / "lint.py")
    lint = importlib.util.module_from_spec(spec)
    sys.modules["lint"] = lint
    spec.loader.exec_module(lint)
    return lint


def run_exe(exe, *arguments):
    result = subprocess.run([str(exe), "--root", str(ROOT), *arguments], capture_output=True, text=True, encoding="utf-8",
                            errors="replace")
    if result.returncode not in (0, 1):
        raise SystemExit(f"parity: {exe} failed (exit {result.returncode}): {result.stderr.strip()}")
    lines = result.stdout.splitlines()
    return [line for line in lines if not line.startswith(("lint: ", "benchmark: "))]


def load_check():
    """Tools/check.py (it builds and runs codeformat for Tools/lint.py's anonymous_namespaces), loaded once by path."""
    if "check" not in sys.modules:
        spec = importlib.util.spec_from_file_location("check", ROOT / "Tools" / "check.py")
        sys.modules["check"] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(sys.modules["check"])
    return sys.modules["check"]


def anonymous_rows(lint, rule):
    """N rows: the .cpp files of an [anonymous_namespaces] table that `codeformat --check --passes=<pass_name>` lists, run the
    way Tools/check.py anonymous_namespace_report runs it for Tools/lint.py."""
    check = load_check()
    state, detail, preset = check.ensure_codeformat()
    if state != "ok":
        raise SystemExit(f"parity: codeformat is not available ({state}): {detail}")
    files = [str(path) for path in lint.scan_paths(ROOT, rule["dirs"], (".cpp",), rule.get("exempt_parts", ()))]
    code, out, err = check.run_in_batches([str(check.codeformat_program(preset)), "--check", f"--passes={rule['pass_name']}"], files)
    if code not in (0, 1):
        raise SystemExit(f"parity: codeformat failed (exit {code}): {err.strip()[:300]}")
    return [f"N\t{Path(line.strip()).relative_to(ROOT).as_posix()}" for line in out.splitlines() if line.strip()]


def python_rows(lint, rules):
    """The rows prismlab_lint --dump prints, computed with the functions of Tools/lint.py."""
    rows = []
    rule = rules["function_length"]
    files = lint.read_tree(ROOT, lint.scan_paths(ROOT, rule["scan_dirs"], tuple(rule["suffixes"]), rule.get("exempt_parts", ())))
    for path, name, lines, first, local_types, (depth, offset) in lint.function_rows(files):
        rows.append(f"F\t{path}\t{name}\t{lines}\t{first}\t{depth}\t{offset}\t{','.join(local_types)}")
    rule = rules["acronyms"]
    for relative, text in lint.read_tree(ROOT, lint.scan_paths(ROOT, rule["scan_dirs"], (), rule.get("exempt_parts", ()))).items():
        rows += [f"A\t{path}\t{kind}\t{name}\t{line}\t{problem}" for path, kind, name, line, problem in
                 lint.acronym_findings(relative, text, rule)]
    rule = rules["hot_containers"]
    banned = re.compile(r"\bstd\s*::\s*(" + "|".join(map(re.escape, rule["banned"])) + r")\b")
    for path in lint.scan_paths(ROOT, rule["dirs"], tuple(rule["suffixes"]), rule.get("exempt_parts", ())):
        code = lint.blank_comments_and_literals(path.read_text(encoding="utf-8", errors="replace"))
        relative = path.relative_to(ROOT).as_posix()
        rows += [f"H\t{relative}\t{lint.line_of(code, match.start())}\t{match.group(1)}" for match in banned.finditer(code)]
    return rows + anonymous_rows(lint, rules["anonymous_namespaces"])


def compare(label, cpp, python):
    if cpp == python:
        print(f"parity {label}: identical ({len(cpp)} lines)")
        return True
    cpp_only = [line for line in cpp if line not in set(python)]
    python_only = [line for line in python if line not in set(cpp)]
    print(f"parity {label}: DIFFERENT ({len(cpp)} C++ lines, {len(python)} Python lines; "
          f"{len(cpp_only)} only in C++, {len(python_only)} only in Python)")
    for line in cpp_only[:DIFFERENCES_SHOWN]:
        print(f"  C++    {line}")
    for line in python_only[:DIFFERENCES_SHOWN]:
        print(f"  Python {line}")
    if not cpp_only and not python_only:
        print("  (same lines, different order)")
    return False


def stress_rules_text():
    """lint_rules.toml with the scanning rules widened to STRESS_DIRS and nothing exempt."""
    text = (ROOT / "Tools" / "lint_rules.toml").read_text(encoding="utf-8")
    dirs = "[" + ", ".join(f'"{folder}"' for folder in STRESS_DIRS if (ROOT / folder).is_dir()) + "]"
    text = re.sub(r"(?m)^scan_dirs = \[.*\]$", f"scan_dirs = {dirs}", text)
    text = re.sub(r"(?m)^exempt_parts = \[.*\]$", "exempt_parts = []", text)
    text = re.sub(r'(?m)^suffixes = \[".h", ".hpp", ".cpp", ".inl"\]$', 'suffixes = [".h", ".hpp", ".cpp", ".inl", ".c", ".cc"]', text)
    return re.sub(r'(?ms)^(\[hot_containers\]\ndirs = )\[.*?\]$', lambda m: m.group(1) + dirs, text)


EDITED_BASELINE_ROWS = 3  # function baseline rows lowered (a "grew to" failure each) and raised (a "shrank to" note each)


def write_tight_baselines(folder):
    """Copies of the two baselines edited so that every judgement fires: rows lowered by one line (grew), rows raised
    (shrank), a row naming no function (gone) and an acronym row naming no finding (fixed). Returns their paths."""
    function_rows = (ROOT / "Tools" / "function_length_baseline.tsv").read_text(encoding="utf-8").splitlines()
    data = [index for index, line in enumerate(function_rows) if line and not line.startswith("#")]
    for index in data[:EDITED_BASELINE_ROWS]:
        path, name, lines = function_rows[index].split("\t")
        function_rows[index] = f"{path}\t{name}\t{int(lines) - 1}"
    for index in data[EDITED_BASELINE_ROWS:2 * EDITED_BASELINE_ROWS]:
        path, name, lines = function_rows[index].split("\t")
        function_rows[index] = f"{path}\t{name}\t{int(lines) + 5}"
    function_rows.append("Source/Parity.cpp\tMissing\t500")
    acronym_rows = (ROOT / "Tools" / "acronym_baseline.tsv").read_text(encoding="utf-8").splitlines() + [
        "Source/Parity.cpp\ttype\tUiGone"]
    functions, acronyms = Path(folder) / "function_length_baseline.tsv", Path(folder) / "acronym_baseline.tsv"
    functions.write_text("\n".join(function_rows) + "\n", encoding="utf-8")
    acronyms.write_text("\n".join(acronym_rows) + "\n", encoding="utf-8")
    return functions, acronyms


def tight_rules_text(text, baselines=None):
    """The stress rules with limits that make every rule fail and note: short functions, flat control flow, allowances, and
    (when given) the edited baselines of write_tight_baselines."""
    text = re.sub(r"(?m)^max_lines = \d+$", "max_lines = 30", text)
    text = re.sub(r"(?m)^max_depth = \d+$", "max_depth = 1", text)
    allowance = 'allowed = { "Source/Parity.cpp:Missing" = { max = 2, reason = "parity" } }'
    text = re.sub(r"(?m)^allowed = \{\}$", allowance, text)
    for path in baselines or ():
        text = text.replace(f'baseline = "Tools/{path.name}"', f'baseline = "{path.as_posix()}"')
    return text


def timed(command, repeat):
    best = None
    for _ in range(repeat):
        start = time.perf_counter()
        subprocess.run(command, capture_output=True, cwd=ROOT)
        elapsed = (time.perf_counter() - start) * MILLISECONDS
        best = elapsed if best is None else min(best, elapsed)
    return best


def main():
    parser = argparse.ArgumentParser(description="C++ vs Python lint parity and timing")
    parser.add_argument("--exe", default=str(DEFAULT_EXE), help="prismlab_lint executable")
    parser.add_argument("--stress", action="store_true", help="also compare rows over a widened tree")
    parser.add_argument("--timing", action="store_true", help="time both engines (wall ms)")
    parser.add_argument("--repeat", type=int, default=3, help="timing runs per engine; the best counts")
    options = parser.parse_args()
    exe = Path(options.exe)
    lint = load_lint()
    only = ",".join(CPP_RULES)
    failed, text = lint.run_rules(only=set(CPP_RULES), engine="python")
    ok = compare("report", run_exe(exe, "--only", only), text.splitlines())
    ok &= compare("rows", run_exe(exe, "--dump"), python_rows(lint, lint.RULES))
    if options.stress:
        stress = stress_rules_text()
        with tempfile.TemporaryDirectory() as folder:
            config = Path(folder) / "lint_rules.toml"
            config.write_text(stress, encoding="utf-8")
            rules = tomllib.loads(stress)
            lint.validate_rules(rules, ROOT, lint.REQUIRED_TABLES)
            ok &= compare("stress rows", run_exe(exe, "--config", str(config), "--dump"), python_rows(lint, rules))
            tight = tight_rules_text(stress, write_tight_baselines(folder))
            config.write_text(tight, encoding="utf-8")
            rules = tomllib.loads(tight)
            _, text = lint.run_rules(ROOT, rules, only=set(CPP_RULES), engine="python")
            ok &= compare("stress report", run_exe(exe, "--config", str(config), "--only", only), text.splitlines())
    if options.timing:
        cpp_ms = timed([str(exe), "--root", str(ROOT), "--only", only], options.repeat)
        python_ms = timed([sys.executable, "-IB", str(ROOT / "Tools" / "lint.py"), "--python", "--only", only], options.repeat)
        print(f"timing (best of {options.repeat}): prismlab_lint {cpp_ms:.1f} ms, Tools/lint.py --python {python_ms:.1f} ms, "
              f"{python_ms / cpp_ms:.1f}x faster")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
