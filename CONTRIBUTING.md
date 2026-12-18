# Contributing

This page is the short route from a change to a commit.
The commands run from the repository root, and the linked pages have the detail.

## Build

Install the [prerequisites](Docs/BUILDING.md#prerequisites), clone with `git clone --recursive`, and see which compilers are found:

```powershell
python -I Tools/toolchains.py list
```

Every build goes through a preset of [CMakePresets.json](CMakePresets.json) into `build/<preset>`.
[Docs/BUILDING.md](Docs/BUILDING.md) has the commands for each platform.

## Test

```powershell
python -I Tools/check.py --fast                 # while working: one compiler, msvc on Windows and linux-gcc elsewhere
python -I Tools/check.py --compilers all        # before a commit
```

`check.py` configures, builds and tests, starts the editor headless and runs the lint checks.
Its exit code is the number of failed steps.
With `--compilers all` a preset whose toolchain is not installed fails as `MISSING`; name it in `--allow-missing a,b` to skip it.
It also requires a GPU and DXC on the Windows presets unless you pass `--require none`.
[Docs/TESTING.md](Docs/TESTING.md) explains the flags, the result table, single tests with CTest, golden images and sanitizers.

## CI and releases

GitHub Actions runs `check`-style jobs on every pull request and builds the release archives on a tag; [Docs/CI.md](Docs/CI.md) also covers testing the workflows offline with `act`, a self-hosted GPU runner, and the VS Code and Zed setup.

## Format check

The `format` step of `check.py` runs `clang-format`, then `codeformat`, in check mode.
It fails on a difference by default; pass `--no-enforce-format` to report differences as warnings.

To check or format single files, use `codeformat`, which `check.py` builds with MSVC into `Tools/CodeFormat/Formatter/build/msvc/Release` ([without MSVC](Docs/TOOLS.md#codeformat-the-formatter) it builds with GCC into another folder):

```powershell
$codeformat = "Tools/CodeFormat/Formatter/build/msvc/Release/codeformat.exe"
& $codeformat --check --clang-format Source/Editor/main.cpp   # exit code 1 when the file would change
& $codeformat -i --clang-format Source/Editor/main.cpp        # format in place
```

Format only the files you change.
The rules are in the [coding standard](Docs/Style/README.md), and [Docs/TOOLS.md](Docs/TOOLS.md#codeformat-the-formatter) describes the formatter.

## Hot modules

`Source/Render`, `Source/Core`, `Source/Graph`, `Source/Scene`, `Source/UI`, `Source/Undo` and `Source/Reflect` keep their data in flat arrays and dense tables.
Outside their test folders, the lint step of `check.py` rejects:

- `std::map`, `std::multimap`, `std::unordered_map`, `std::set`, `std::multiset`, `std::unordered_set`: use a sorted flat array, `core::FlatMap`, or a table indexed by handle.
- `std::function`: use a function pointer with a context pointer, or a template parameter.
- `std::shared_ptr`: use a generational handle or a single owner.
- `std::mutex` and the other mutex types: give each worker its own data and merge at a join point, or use the job system.

The few existing cold uses are capped per file in `[hot_containers] max_uses` in [Tools/lint_rules.toml](Tools/lint_rules.toml); the caps may shrink, never grow.
Every lint policy lives in that file and runs through [Tools/lint.py](Tools/lint.py) (`python -IB Tools/lint.py`, `--only acronyms`, `--selftest`).
Per-frame or per-edit work in these modules does not allocate: reuse member buffers or take scratch memory from `core::ScratchScope`.

## Commits

- One change per commit, and every commit builds.
- The subject is `type: subject` in plain words, with `fix`, `feat`, `perf`, `test` or `docs` as the type.
  For example, `fix: keep clip planes and shadow around moved draws`.
- When the reason is not obvious from the subject, a short body says why.
