# Contributing

This page is the short route from a change to a commit.
The commands run from the repository root, and the linked pages have the detail.

## Build

Install the [prerequisites](docs/BUILDING.md#prerequisites), clone with `git clone --recursive`, and see which compilers are found:

```powershell
python -I tools/toolchains.py list
```

Every build goes through a preset of [CMakePresets.json](CMakePresets.json) into `build/<preset>`.
[docs/BUILDING.md](docs/BUILDING.md) has the commands for each platform.

## Test

```powershell
python -I tools/check.py --fast                 # while working: one compiler, msvc on Windows and linux-gcc elsewhere
python -I tools/check.py --compilers all        # before a commit
```

`check.py` configures, builds and tests, starts the editor headless and runs the lint checks.
Its exit code is the number of failed steps.
With `--compilers all` a preset whose toolchain is not installed fails as `MISSING`; name it in `--allow-missing a,b` to skip it.
It also requires a GPU and DXC on the Windows presets unless you pass `--require none`.
[docs/TESTING.md](docs/TESTING.md) explains the flags, the result table, single tests with CTest, golden images and sanitizers.

## Format check

The `format` step of `check.py` runs `clang-format`, then `codeformat`, in check mode.
It only warns about a difference unless you pass `--enforce-format`.

To check or format single files, use `codeformat`, which `check.py` builds with MSVC into `tools/CodeFormat/formatter/build/msvc/Release` ([without MSVC](docs/TOOLS.md#codeformat-the-formatter) it builds with GCC into another folder):

```powershell
$codeformat = "tools/CodeFormat/formatter/build/msvc/Release/codeformat.exe"
& $codeformat --check --clang-format Source/Editor/main.cpp   # exit code 1 when the file would change
& $codeformat -i --clang-format Source/Editor/main.cpp        # format in place
```

Format only the files you change.
The rules are in the [coding standard](docs/style/README.md), and [docs/TOOLS.md](docs/TOOLS.md#codeformat-the-formatter) describes the formatter.

## Commits

- One change per commit, and every commit builds.
- The subject is `type: subject` in plain words, with `fix`, `feat`, `perf`, `test` or `docs` as the type.
  For example, `fix: keep clip planes and shadow around moved draws`.
- When the reason is not obvious from the subject, a short body says why.
