# Contributing

Before you commit a change, build it, run the check script and format the files you touched.
All commands run from the repository root.

## Build

1. Install the prerequisites and clone with `git clone --recursive`; [BUILDING.md](BUILDING.md) has the steps for each platform.
2. See which compilers the scripts find:

   ```powershell
   python -I Tools/Toolchains.py list
   ```

Every build goes through a preset of [CMakePresets.json](../CMakePresets.json) into `Build/<PresetFolder>`.

## Check your change

[`Tools/Check.py`](../Tools/Check.py) configures, builds and tests, starts the editor headless, and runs the format and lint checks.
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
`--compilers all` runs every preset of [`Tools/Toolchains.py`](../Tools/Toolchains.py) except `zig`, which you run by name (`--compilers zig`).
The Android and OpenHarmony/HarmonyOS presets only build, because their tests are off, and the sanitizer presets run through [`Tools/Sanitize.py`](../Tools/Sanitize.py).
A preset whose toolchain is not installed fails as `MISSING`; name it in `--allow-missing a,b` to skip it, or pass `--skip-missing` to skip whatever is missing.
`--compilers all` also requires a GPU, DXC and the VS Code extension tests unless you pass `--require none`.
[TESTING.md](TESTING.md) explains the flags, the result table, single tests with CTest, golden images and sanitizers.

## Format

The `format` step of `Check.py` runs `clang-format`, then `CodeFormat`, in check mode.
It fails on a difference; pass `--no-enforce-format` to report differences as warnings.

To check or format single files, use [`Tools/Format.py`](../Tools/Format.py):

```powershell
python -IB Tools/Format.py --file Source/Editor/Main.cpp            # format a file in place
python -IB Tools/Format.py --all --check                            # list the files that need formatting; exit code 1 when there are any
```

You can also run `CodeFormat` yourself.
`Check.py` builds it with MSVC into `Tools/CodeFormat/Formatter/Build/MSVC/Release` (without MSVC it builds with GCC into another folder):

```powershell
$CodeFormat = "Tools/CodeFormat/Formatter/Build/MSVC/Release/CodeFormat.exe"
& $CodeFormat --check --clang-format Source/Editor/Main.cpp   # exit code 1 when the file would change
& $CodeFormat -i --clang-format Source/Editor/Main.cpp        # format in place
```

Format only the files you change.
The rules are in the [coding standard](Style/README.md), and [TOOLS.md](TOOLS.md) describes the formatter.

## Hot modules

All of [`Source/`](../Source) keeps its data in flat arrays and dense tables.
Outside the test and benchmark folders, the lint step of `Check.py` rejects:

- `std::map`, `std::multimap`, `std::unordered_map`, `std::set`, `std::multiset`, `std::unordered_set`: use a sorted flat array, `core::FlatMap`, or a table indexed by handle.
- `std::function`:
  use a function pointer with a context pointer, or a template parameter.
- `std::shared_ptr`: use a generational handle or a single owner.
- `std::mutex` and the other mutex types:
  give each worker its own data and merge at a join point, or use the job system.

The few existing cold uses are capped per file in `[hot_containers] max_uses` in [Tools/LintRules.toml](../Tools/LintRules.toml).
A cap may only shrink: `Tools/CheckRepository.py --rule lint-caps` fails the lint step when one is higher than at the merge base with `main`.
`Tools/CheckRepository.py --rule allocations` does the same for the counted `operator new` budgets of the allocation tests (`Source/*/Tests/*AllocationTests.cpp`), and a budget must not be deleted.

The per-file rules (containers, function length, nesting, local types, acronyms, regex rules) live in that file too.
[Tools/Lint.py](../Tools/Lint.py) runs them: `python -IB Tools/Lint.py` (`--only acronyms`, `--selftest`).
The layer, integration, include-cap and natvis checks have their own files (see [TOOLS.md](TOOLS.md)).

Per-frame or per-edit work in these modules does not allocate: reuse member buffers or take scratch memory from `core::ScratchScope`.

## Commits

A commit that changes the code of a module changes that module's tests too, or its message ends with a `Test: <what ran>` trailer (`Test: none, comment only` is allowed).
Run `git config core.hooksPath .githooks` once per clone: [`.githooks/commit-msg`](../.githooks/commit-msg) then warns when the trailer is missing, and the checks of [`.githooks/pre-commit`](../.githooks/pre-commit) run too.
`git config prismlab.enforceTestTrailer true` makes the hook refuse the commit, and `python -I Tools/CheckRepository.py --rule test-trailer --range <base>..HEAD` checks a branch.

- One change per commit, and every commit builds.
- The subject says what changed, in plain words.
  For example, `Cut shortened canvas titles on a UTF-8 character boundary`.
- When the reason is not obvious from the subject, a short body says why.

## CI and releases

The workflows in [`.github/workflows`](../.github/workflows) run build, test and lint jobs on every pull request and build the release archives on a tag.
[TESTING.md](TESTING.md#ci-and-releases) also covers testing the workflows offline with `act` and a self-hosted GPU runner; the VS Code and Zed setup is in [BUILDING.md](BUILDING.md#10-editor-setup-vs-code-and-zed).
