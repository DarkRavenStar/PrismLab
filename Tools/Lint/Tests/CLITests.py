# Tools/Lint/Tests/CLITests.py
"""Command-line tests of prismlab_lint and of its launcher Tools/Lint.py: exit codes, the report, the baseline options, the
per-phase --benchmark output, and (with --timing) the wall time of the engine and of the launcher. The judgements of every rule
are pinned by lint_tests (Tools/Lint/Tests/LintTests.cpp); this file runs the real programs the way a developer and Tools/Check.py do.

Usage: python -IB Tools/Lint/Tests/CLITests.py [--timing [--repeat N]]
  default   run the checks over this repository's tree and over small synthetic trees; exit 0 when all pass, 1 otherwise
  --timing  also print the median wall time in ms of `Tools/bin/prismlab_lint` and of `python -IB Tools/Lint.py` (N runs, default 5)
"""

import argparse
import importlib.util
import re
import statistics
import subprocess
import sys
import tempfile
import time
import tomllib
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[3]
MILLISECONDS = 1000.0
TIMEOUT_SECONDS = 600
SYNTHETIC_RULES = """
[acronyms]
preferred = ["UI"]
scan_dirs = ["Source"]
baseline = "Tools/acronym_baseline.tsv"
[function_length]
max_lines = 5
scan_dirs = ["Source"]
suffixes = [".cpp"]
baseline = "Tools/function_length_baseline.tsv"
[control_nesting]
max_depth = 3
[local_types]
[hot_containers]
dirs = ["Source"]
suffixes = [".cpp"]
banned = ["map"]
[header_comment_spacing]
dirs = ["Source"]
suffixes = [".cpp"]
[nested_anonymous_namespaces]
dirs = ["Source"]
pass_name = "move-anonymous-namespace"
max_allowed = 0
[format]
dirs = ["Source"]
suffixes = [".cpp"]
skip_folders = ["build"]
"""


def load_lint():
    """Tools/Lint.py loaded by path (isolated mode keeps its folder off sys.path)."""
    spec = importlib.util.spec_from_file_location("Lint", ROOT / "Tools" / "Lint.py")
    lint = importlib.util.module_from_spec(spec)
    sys.modules["Lint"] = lint
    spec.loader.exec_module(lint)
    return lint


LINT = load_lint()


def run(arguments, cwd=ROOT):
    return subprocess.run(arguments, cwd=cwd, capture_output=True, text=True, errors="replace", timeout=TIMEOUT_SECONDS)


def function_text(name, lines):
    """A function whose body is `lines` lines from its `{` to its `}`."""
    return f"void {name}()\n{{\n" + "\tx();\n" * (lines - 2) + "}\n"


def synthetic_tree(folder):
    root = Path(folder)
    (root / "Tools").mkdir()
    (root / "Tools" / "lint_rules.toml").write_text(SYNTHETIC_RULES, encoding="utf-8")
    (root / "Source").mkdir()
    return root


def repository_expectations(engine):
    """The checks over this repository: the launcher and the engine agree, the rules pass, the options exist."""
    direct = run([engine, "--root", str(ROOT)])
    launched = run([sys.executable, "-IB", str(ROOT / "Tools" / "Lint.py")])
    benchmark = run([engine, "--root", str(ROOT), "--benchmark"])
    cold = run([engine, "--root", str(ROOT), "--no-cache", "--benchmark"])
    only = run([sys.executable, "-IB", str(ROOT / "Tools" / "Lint.py"), "--only", "nesting"])
    unknown = run([sys.executable, "-IB", str(ROOT / "Tools" / "Lint.py"), "--only", "no-such-rule"])
    bad_option = run([sys.executable, "-IB", str(ROOT / "Tools" / "Lint.py"), "--no-such-option"])
    baseline = run([engine, "--root", str(ROOT), "--function-baseline"])
    committed = (ROOT / "Tools" / "function_length_baseline.tsv").read_bytes().replace(b"\r\n", b"\n")
    lines = direct.stdout.splitlines()
    return (
        ("the repository passes", (direct.returncode, lines[-1] if lines else ""), (0, "lint: PASS (0 failed rules)")),
        ("the launcher prints the engine's report unchanged", (launched.returncode, launched.stdout), (0, direct.stdout)),
        # the regex rules are read from lint_rules.toml, so the list never goes stale
        (
            "every enabled rule reports",
            [line.split(":")[0] for line in lines[:-1]],
            [
                "hot containers",
                "functions",
                "local types",
                "control nesting",
                "acronyms",
                "header_comment_spacing",
                *[
                    rule["id"]
                    for rule in tomllib.loads((ROOT / "Tools" / "lint_rules.toml").read_text(encoding="utf-8"))["regex_rules"]
                    if rule.get("enabled", True)
                ],
                "anonymous namespaces",
            ],
        ),
        (
            "--benchmark breaks the wall time into phases",
            [
                "phases (wall ms): config" in benchmark.stdout,
                "discovery" in benchmark.stdout,
                "nested_anonymous_namespaces" in benchmark.stdout,
                "read" in benchmark.stdout,
            ],
            [True] * 4,
        ),
        (
            "--no-cache reports the same lines as a cached run and says the cache is off",
            (cold.returncode, cold.stdout.split("benchmark:")[0], "cache: off" in cold.stdout),
            (0, direct.stdout, True),
        ),
        ("--benchmark prints the cache hits and misses", "hits (files never opened)" in benchmark.stdout, True),
        ("--only runs one rule", (only.returncode, only.stdout.splitlines()[0].split(":")[0]), (0, "control nesting")),
        ("an unknown rule is a usage error", (unknown.returncode, "unknown lint rule(s) no-such-rule" in unknown.stderr), (2, True)),
        ("an unknown option is a usage error", (bad_option.returncode, "unknown option" in bad_option.stderr), (2, True)),
        ("--function-baseline prints the committed baseline", baseline.stdout.encode("utf-8"), committed),
    )


def baseline_expectations(engine):
    """--update-baseline and --init-baseline over a synthetic tree: rows only shrink, a missing file is created only on request."""
    with tempfile.TemporaryDirectory() as folder:
        root = synthetic_tree(folder)
        lint = [engine, "--root", str(root)]
        (root / "Source" / "A.cpp").write_text(function_text("A", 8) + "struct UiBox\n{\n};\n", encoding="utf-8")
        failing = run(lint)
        refused = run([*lint, "--update-baseline"])
        refused_files = sorted(path.name for path in (root / "Tools").iterdir())
        created = run([*lint, "--init-baseline"])
        functions = root / "Tools" / "function_length_baseline.tsv"

        def rows(path):
            return [line for line in path.read_text(encoding="utf-8").splitlines() if not line.startswith("#")]

        created_rows = rows(functions), rows(root / "Tools" / "acronym_baseline.tsv")
        (root / "Source" / "A.cpp").write_text(function_text("A", 7), encoding="utf-8")
        shrunk = run([*lint, "--update-baseline"])
        shrunk_rows = rows(functions), rows(root / "Tools" / "acronym_baseline.tsv")
        (root / "Source" / "A.cpp").write_text(function_text("A", 9), encoding="utf-8")
        (root / "Source" / "B.cpp").write_text(function_text("B", 9), encoding="utf-8")
        grown = run([*lint, "--update-baseline"])
        grown_rows = rows(functions)
        scoped = run([*lint, "--update-baseline", "--file", "Source/A.cpp"])
        return (
            ("a function over the limit fails the run", failing.returncode, 1),
            ("--update-baseline refuses a missing baseline", (refused.returncode, "pass --init-baseline" in refused.stderr), (2, True)),
            ("the refusal writes nothing", refused_files, ["lint_rules.toml"]),
            (
                "--init-baseline creates both and passes",
                (created.returncode, created_rows),
                (0, (["Source/A.cpp\tA\t8"], ["Source/A.cpp\ttype\tUiBox"])),
            ),
            ("--update-baseline lowers a row and drops a fixed one", (shrunk.returncode, shrunk_rows), (0, (["Source/A.cpp\tA\t7"], []))),
            ("--update-baseline never raises a row or adds one", (grown.returncode, grown_rows), (1, ["Source/A.cpp\tA\t7"])),
            ("--update-baseline reads the whole tree", (scoped.returncode, "cannot be combined with --file" in scoped.stderr), (2, True)),
        )


def launcher_expectations():
    """The launcher's own helpers: argument quoting for os.spawnv and the staleness probe."""
    with tempfile.TemporaryDirectory() as folder:
        (Path(folder) / "inner").mkdir()
        (Path(folder) / "inner" / "a.cpp").write_text("", encoding="utf-8")
        newest = LINT.newest_source_time([Path(folder)])
    selftest_extra = run([sys.executable, "-IB", str(ROOT / "Tools" / "Lint.py"), "--selftest", "--only", "acronyms"])
    return (
        ("a plain argument is not quoted", LINT.quote("--only"), "--only"),
        ("an argument with a space is quoted", LINT.quote("a b"), '"a b"'),
        ("an empty argument is quoted", LINT.quote(""), '""'),
        ("a quote is escaped", LINT.quote('a"b'), '"a\\"b"'),
        ("a trailing backslash is doubled inside quotes", LINT.quote("C:\\my dir\\"), '"C:\\my dir\\\\"'),
        ("the staleness probe sees files in subfolders and none in no folder", (newest > 0, LINT.newest_source_time([])), (True, 0.0)),
        (
            "the report's closing line is parsed",
            (
                LINT.failed_rules("lint: FAIL (2 failed rules)"),
                LINT.failed_rules("lint: PASS (0 failed rules)"),
                LINT.failed_rules("functions: 3"),
            ),
            (2, 0, None),
        ),
        ("--selftest passes", run([sys.executable, "-IB", str(ROOT / "Tools" / "Lint.py"), "--selftest"]).returncode, 0),
        (
            "--selftest refuses another option instead of dropping it",
            (selftest_extra.returncode, "takes no other option" in selftest_extra.stderr),
            (2, True),
        ),
        ("the staleness probe sees a single build file", LINT.newest_source_time([ROOT / "Tools" / "Lint" / "CMakeLists.txt"]) > 0, True),
        ("the build files are sources of the engine", all(Path(path).exists() for path in LINT.SOURCES) and len(LINT.SOURCES) >= 6, True),
    )


def timing(engine, repeat):
    """Median wall ms over `repeat` runs: the engine cold (--no-cache), warm (cached), on one file, and the launcher (warm)."""
    single_file = "Source/UI/CanvasDraw.cpp"
    for label, arguments in (
        ("prismlab_lint --no-cache (cold)", [engine, "--root", str(ROOT), "--no-cache"]),
        ("prismlab_lint (warm, cached)", [engine, "--root", str(ROOT)]),
        (f"prismlab_lint --file {single_file}", [engine, "--root", str(ROOT), "--file", single_file]),
        ("python -IB Tools/Lint.py (warm, cached)", [sys.executable, "-IB", str(ROOT / "Tools" / "Lint.py")]),
    ):
        run([engine, "--root", str(ROOT)])  # fills the cache (and the OS file cache) before the samples
        samples = []
        for _ in range(repeat):
            start = time.perf_counter()
            run(arguments)
            samples.append((time.perf_counter() - start) * MILLISECONDS)
        print(
            f"timing: {label}: median {statistics.median(samples):.1f} ms of {repeat} runs (min {min(samples):.1f}, max {max(samples):.1f})"
        )


# One bad and one good sample per architecture rule of Tools/lint_rules.toml. A rule whose pattern stops
# matching, or starts matching good code, fails here. The real file is used with the rule caps set to 0, so one match fails.
RULE_SAMPLES = {
    "no_virtual": ("struct A\n{\n\tvirtual void F();\n};\n", "struct A\n{\n\tvoid F();\n};\n"),
    "no_inheritance": ("struct alignas(16) A : B\n{\n};\n", "enum class Mode : u8\n{\n\tA,\n};\nstruct A\n{\n\tB m_B;\n};\n"),
    "no_shared_ownership": ("std::shared_ptr<int> g_Value;\n", "std::unique_ptr<int> g_Value;\n"),
    "no_raw_threads": (
        "void F()\n{\n\tstd::thread worker(Run);\n}\n",
        "void F()\n{\n\tjobs::Submit(Run);\n\tconst u32 count = std::thread::hardware_concurrency();\n}\n",
    ),
    "no_raw_threads#sdl": ('void F()\n{\n\tSDL_CreateThread(Run, "n", nullptr);\n}\n', "void F()\n{\n\tjobs::Submit(Run);\n}\n"),
    "no_sfinae": ("template <typename T, typename = std::enable_if_t<true>>\nvoid F(T);\n", "template <typename T>\nvoid F(T);\n"),
    "todo_needs_task_id": (
        "// TODO make this faster\nvoid F();\n",
        "// TODO(ABC-12) make this faster\n// TODO: explain this ABC-12\nvoid F();\n",
    ),
    "no_disabled_code": ("#if 0\nvoid F();\n#endif\n", "#if 1\nvoid F();\n#endif\n"),
    "no_sleep": ("void F()\n{\n\tSDL_Delay(5);\n}\n", "void F()\n{\n\tWaitOnEvent();\n}\n"),
    # A braced list as a call argument on one line is the bad sample; named first, or multi-line, or empty is good.
    "braced_list_argument": (
        "void G()\n{\n\tF(a, { .m_X = 1, .m_Y = 2 });\n}\n",
        "void G()\n{\n\tconst Options options = { .m_X = 1, .m_Y = 2 };\n\tF(a, options);\n\tF(a, {});\n\tF(\n\t\ta,\n\t\t{\n\t\t\t.m_X = 1,\n\t\t}\n\t);\n}\n",
    ),
    # A return that joins operands with a call is flagged like an if; named locals, one call or plain operands are good.
    "compound_return": (
        "bool G(const Device& device)\n{\n\treturn IsReady(device) && flags != 0;\n}\n",
        "bool G(const Device& device)\n{\n\tconst bool isReady = IsReady(device);\n\n\treturn isReady && flags != 0;\n}\n"
        "bool H(bool a, bool b)\n{\n\treturn a && b;\n}\nbool I(const Device& device)\n{\n\treturn IsReady(device);\n}\n",
    ),
}


def rule_folders(node):
    """Every folder a lint_rules.toml names in a `dirs` or `scan_dirs` list, however deep in its tables."""
    folders = []
    if isinstance(node, dict):
        for key, value in node.items():
            folders += value if key in ("dirs", "scan_dirs") else rule_folders(value)
    elif isinstance(node, list):
        for value in node:
            folders += rule_folders(value)
    return folders


def rule_sample_expectations(engine):
    """Each rule of RULE_SAMPLES fails on its bad sample and passes on its good one, over a synthetic tree with the repository's rules."""
    rules_text = (ROOT / "Tools" / "lint_rules.toml").read_text(encoding="utf-8")
    zeroed = re.sub(
        r'(id = "(?:no_virtual|no_inheritance|no_shared_ownership|no_raw_threads|no_sfinae|todo_needs_task_id|no_disabled_code|no_sleep|braced|compound_return)[^"]*"\n(?:(?!\[\[)[^\n]*\n)*?)max_uses = \d+',
        r"\1max_uses = 0",
        rules_text,
    )
    results = []
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "Tools").mkdir()
        (root / "Tools" / "lint_rules.toml").write_text(zeroed, encoding="utf-8")
        for directory in rule_folders(tomllib.loads(zeroed)):
            (root / directory).mkdir(parents=True, exist_ok=True)
        for baseline in ("acronym_baseline.tsv", "function_length_baseline.tsv"):
            (root / "Tools" / baseline).write_text("", encoding="utf-8")
        sample = root / "Source" / "Sample.cpp"
        for sample_name, (bad, good) in RULE_SAMPLES.items():
            rule_id = sample_name.split("#")[0]  # "rule#variant": more than one bad sample for a rule
            sample.write_text(bad, encoding="utf-8")
            failing = run([engine, "--root", str(root), "--only", rule_id])
            sample.write_text(good, encoding="utf-8")
            passing = run([engine, "--root", str(root), "--only", rule_id])
            results.append(
                (
                    f"{sample_name} fails on its bad sample and passes on its good one",
                    (failing.returncode, "Sample.cpp" in failing.stdout, passing.returncode),
                    (1, True, 0),
                )
            )
    return tuple(results)


def main():
    parser = argparse.ArgumentParser(description="prismlab_lint and Tools/Lint.py command-line tests")
    parser.add_argument("--timing", action="store_true", help="also print the median wall time of the engine and of the launcher")
    parser.add_argument("--repeat", type=int, default=5, help="runs per timing (default 5)")
    options = parser.parse_args()
    engine, problem = LINT.find_engine()
    if engine is None:
        print(f"cli_tests: no prismlab_lint: {problem}")
        return 1
    failures = 0
    for name, found, expected in (
        *repository_expectations(engine),
        *baseline_expectations(engine),
        *rule_sample_expectations(engine),
        *launcher_expectations(),
    ):
        if found != expected:
            print(f"cli_tests failed: {name}: {found!r}, expected {expected!r}")
            failures += 1
    print("cli_tests: " + ("failed" if failures else "ok"))
    if options.timing:
        timing(engine, options.repeat)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
