# Contributing

This page is for anyone who wants to change PrismLab.
It is the short route from a change to a commit: build, check, format, follow the rules for the hot modules, and write the commit.
Run the commands from the repository root; the linked pages have the detail.

## Build

1. Install the prerequisites and clone with `git clone --recursive`; [BUILDING.md](BUILDING.md) has the steps for each platform.
2. See which compilers the scripts find:

   ```powershell
   python -I Tools/Toolchains.py list
   ```

Every build goes through a preset of [CMakePresets.json](../CMakePresets.json) into `build/<preset>`.

## Check your change

`Tools/Check.py` configures, builds and tests, starts the editor headless, and runs the format and lint checks.
Use it in two steps:

1. While you work, run it on one compiler (`msvc` on Windows, `linux-gcc` elsewhere):

   ```powershell
   python -I Tools/Check.py --fast
   ```

2. Before you commit, run it on every compiler:

   ```powershell
   python -I Tools/Check.py --compilers all
   ```

The exit code is the number of failed steps.
With `--compilers all` (every preset of `Tools/Toolchains.py` except `zig`, which you run by name: `--compilers zig`; the sanitizer presets run through `Tools/Sanitize.py`; the Android and OpenHarmony presets build with tests off, so they only build), a preset whose toolchain is not installed fails as `MISSING`; name it in `--allow-missing a,b` to skip it.
`--compilers all` also requires a GPU, DXC and the VS Code extension tests unless you pass `--require none`.
[TESTING.md](TESTING.md) explains the flags, the result table, single tests with CTest, golden images and sanitizers.

## Format

The `format` step of `Check.py` runs `clang-format`, then `codeformat`, in check mode.
It fails on a difference; pass `--no-enforce-format` to report differences as warnings.

To check or format single files, use `Tools/Format.py`:

```powershell
python -IB Tools/Format.py --file Source/Editor/main.cpp            # format a file in place
python -IB Tools/Format.py --all --check                            # list the files that need formatting; exit code 1 when there are any
```

You can also run `codeformat` yourself.
`Check.py` builds it with MSVC into `Tools/CodeFormat/Formatter/build/msvc/Release` (without MSVC it builds with GCC into another folder):

```powershell
$codeformat = "Tools/CodeFormat/Formatter/build/msvc/Release/codeformat.exe"
& $codeformat --check --clang-format Source/Editor/main.cpp   # exit code 1 when the file would change
& $codeformat -i --clang-format Source/Editor/main.cpp        # format in place
```

Format only the files you change.
The rules are in the [coding standard](Style/README.md), and [TOOLS.md](TOOLS.md) describes the formatter.

## Hot modules

All of `Source/` keeps its data in flat arrays and dense tables.
Outside the test and benchmark folders, the lint step of `Check.py` rejects:

- `std::map`, `std::multimap`, `std::unordered_map`, `std::set`, `std::multiset`, `std::unordered_set`: use a sorted flat array, `core::FlatMap`, or a table indexed by handle.
- `std::function`:
  use a function pointer with a context pointer, or a template parameter.
- `std::shared_ptr`: use a generational handle or a single owner.
- `std::mutex` and the other mutex types:
  give each worker its own data and merge at a join point, or use the job system.

The few existing cold uses are capped per file in `[hot_containers] max_uses` in [Tools/lint_rules.toml](../Tools/lint_rules.toml); the caps may shrink, never grow.
`Tools/CheckLintCaps.py` checks that: a cap higher than at the merge base with `main` fails the lint step.
`Tools/CheckAllocationBudgets.py` does the same for the counted `operator new` budgets of the allocation tests (`Source/*/Tests/*AllocationTests.cpp`): a budget may shrink, never grow, and is not deleted.
The per-file rules (containers, function length, nesting, local types, acronyms, regex rules) live in that file and run through [Tools/Lint.py](../Tools/Lint.py); the layer, integration, include-cap and natvis checks have their own files (see [TOOLS.md](TOOLS.md)); run Lint.py with `python -IB Tools/Lint.py` (`--only acronyms`, `--selftest`).
Per-frame or per-edit work in these modules does not allocate: reuse member buffers or take scratch memory from `core::ScratchScope`.

## Commits

A commit that changes the code of a module changes that module's tests too, or its message ends with a `Test: <what ran>` trailer (`Test: none, comment only` is allowed and is a decision written down).
`.githooks/commit-msg` warns when it is missing, after `git config core.hooksPath .githooks` once per clone (which also turns on the checks of `.githooks/pre-commit`); `git config prismlab.enforceTestTrailer true` makes it refuse, and `python -I Tools/CheckTestTrailer.py --range <base>..HEAD` checks a branch.

- One change per commit, and every commit builds.
- The subject says what changed, in plain words.
  Many subjects start with a type (`fix`, `feat`, `perf`, `test` or `docs`), sometimes with the module in brackets.
  For example, `fix(ui): cut shortened canvas titles on a UTF-8 character boundary`.
- When the reason is not obvious from the subject, a short body says why.

## CI and releases

The workflows in `.github/workflows` run build, test and lint jobs on every pull request and build the release archives on a tag.
[TESTING.md](TESTING.md#ci-and-releases) also covers testing the workflows offline with `act` and a self-hosted GPU runner; the VS Code and Zed setup is in [BUILDING.md](BUILDING.md#10-editor-setup-vs-code-and-zed).
