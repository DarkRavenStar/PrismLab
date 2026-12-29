# PrismLabLint

`PrismLabLint` is the C++ engine of the rules in [`Tools/LintRules.toml`](../../Tools/LintRules.toml).
[`Tools/Lint.py`](../../Tools/Lint.py) builds it when needed and passes every option on to it.

Rules it runs:

- `hot_containers`
- `function_length`
- `local_types`
- `control_nesting`
- `acronyms`
- `header_comment_spacing`
- `nested_anonymous_namespaces`
- `[[regex_rules]]`

Contents: [use](#use), [incremental cache](#incremental-cache), [baselines](#baselines), [exit codes and file selection](#exit-codes-and-file-selection), [regex dialect](#regex-dialect), [build and test](#build-and-test), [layout](#layout).

## How it works

- Each file is read once, and the files are processed on all cores.
- Newline, brace and literal bytes are found with SSE2 / AVX2 / NEON lanes; type keywords with a first/last-byte sequence search.
- `nested_anonymous_namespaces` runs codeformat's own `move-anonymous-namespace` pass in check mode, linked in from `codeformat_core` (`../CodeFormat/Formatter`).
  A structural pre-filter first rules out files with no `namespace` keyword or no anonymous namespace inside a named one.
- `acronyms` checks the names of files and folders as well as C++ declarations.
  An acronym of `preferred` keeps its capitals (`CLI`, `DXC`); a name that spells it in title case (`Cli`, `Dxc`) fails.
  A file or folder name is reported with kind `file` or `folder`, and a folder once, with the first file below it.
  `check_filenames = false` turns off both name checks; the files and folders are those of `scan_dirs`, whatever their suffix.
- `[header_comment_spacing]` checks the initial block of `//` lines, accepts LF and CRLF, and requires a blank line or end of file.
  Its `dirs`, `suffixes`, `exempt_parts`, `enabled` and shrinking `max_uses` configure the scan and its allowance.
- A `[[regex_rules]]` table has exactly one of `pattern`, `first_line` or `scanner`.
  `scanner = "compound_condition"` and `scanner = "compound_return"` use balanced C++ expression ranges, sharing one token scan
  per file. They ignore comments, literals and preprocessor directives, handle template and indirect calls, and retain the
  normal table's file selection, exemptions, `enabled`, `--only`, cache and shrinking `max_uses` cap.
  The condition starts after an `if` initializer's semicolon and ends at its matching parenthesis; a return ends at its
  statement semicolon, skipping nested delimiters. Calls and joins anywhere in that range count, including call arguments.
  Plain operands, casts, `sizeof`, `alignof`, `decltype`, and `CORE_` / `MARK_` invocations alone are exempt.
  This is a lexical scanner: it does not expand macros, resolve types or evaluate conditional compilation. Ambiguous
  template/comparison syntax and user-defined C-style casts require type information; both preprocessor branches are scanned.
  `first_line = "// {path}"` requires the first line of every scanned file to be that text,
  `{path}` being the file's path from the repository root; a `#!` line before it is skipped, and a file that does not comply is one finding on the line that should hold it.
  `path_header_slashes` and `path_header_hash` use it: every C++, shader, script, TOML and CMake source file in `Source`, `Tests` and `Tools` starts with its own path, except vendored code, test data and the `CodeFormat`, `Metagen` and `Common` folders.

## Use

With `python -IB Tools/Lint.py [options]`:

- It runs `PRISMLAB_LINT_EXE` when set, else `Tools/Bin/PrismLabLint(.exe)`.
  That git-ignored copy comes from the tools archive of a release, which is the [recommended way](../TOOLS.md#toolsbin-the-built-tools), or from a Release build.
- It first builds that copy with CMake when it is missing or was built from other sources than those of the checkout.
  `PrismLabLint --source-hash` prints the hash of its sources, and [ToolSources.txt](../../Tools/Common/ToolSources.txt) lists them; the dates of the files do not matter.
- `--selftest` takes no other option; the launcher refuses one.

Directly (from anywhere in the repository):

```powershell
Tools\Lint\Build\MSVC\Release\PrismLabLint.exe                          # every rule it runs
Tools\Lint\Build\MSVC\Release\PrismLabLint.exe --only acronyms,nesting  # some rules (aliases of Tools/Lint.py work)
Tools\Lint\Build\MSVC\Release\PrismLabLint.exe --staged                 # only the files staged in git, as staged
Tools\Lint\Build\MSVC\Release\PrismLabLint.exe --file Source\UI\A.cpp   # only these files
Tools\Lint\Build\MSVC\Release\PrismLabLint.exe --changed              # only files git reports as changed against HEAD, plus untracked ones
Tools\Lint\Build\MSVC\Release\PrismLabLint.exe --benchmark              # also print wall ms and files/s
Tools\Lint\Build\MSVC\Release\PrismLabLint.exe --config other.toml --root C:\path\to\repo
```

### Exit codes and file selection

- Exit code `0`: every rule passed.
- Exit code `1`: a rule failed.
- Exit code `2`:
  a configuration or usage error (an unknown or misspelt key, a missing folder, an unknown rule, an unreadable file).
- `--file`, `--staged` and `--changed` runs judge only those files and skip baseline notes about other files; a regex rule's `max_uses` then counts only their matches, and no note says that it can go down.
- `--staged` judges the texts in the git index, as `git show :<path>` prints them.
  The files are those of `git diff --cached --name-only --diff-filter=ACM --no-renames -z`.
  An unstaged edit therefore cannot hide a staged violation, and a rename counts as its new path.
- `--changed` judges the files `git diff --name-only --diff-filter=ACMR HEAD` and `git ls-files --others --exclude-standard` list, and cannot be combined with `--update-baseline` or `--init-baseline`.
- `--file`, `--staged` and `--changed` exclude each other.

## Incremental cache

`Tools/Bin/.lint_cache.bin` (git-ignored; written only when `Tools/Bin` exists) makes a warm run read nothing.

- What it holds:
  for every analysed file, the findings the rules extracted from it.
  These are function rows with their nesting and local types, banned container uses, acronym findings, regex match lines and the anonymous-namespace verdict.
- The key is `(path, mtime_ns, size)`.
  The directory walk reads `(mtime, size)` of every file from the directory listing itself, one task per directory on a small worker pool.
  On Windows it uses `FindFirstFileExW` with `FindExInfoBasic` + `FIND_FIRST_EX_LARGE_FETCH`.
  A file whose stamp is unchanged is therefore never opened, read or parsed: its record is decoded.
- Only new or changed files are read and analysed (on all cores).
- The file is rewritten, through a temporary file renamed over it, only when a run changed it (a file analysed anew or gone), so repeated warm runs write nothing.
- The header carries:
  - a magic, the cache format version and `PROTOCOL_VERSION`;
  - FNV-1a hashes of [`Tools/LintRules.toml`](../../Tools/LintRules.toml) and of every `.codeformat` the run can find (those in the walked folders and above them, by path and bytes);
  - a stamp of the engine binary and the hash of its sources.
  Any difference drops the whole cache.
- A record that does not decode, or a truncated file, is a miss, never an error.
- The cache serves whole-selection runs on the files on disk:
  - `--only` and `--staged` ignore it;
  - `--file` reads it but never rewrites it;
  - `--no-cache` neither reads nor writes it (a true cold run);
  - `--benchmark` prints the hits (files never opened) and misses.

## Baselines

Baselines only shrink.

- `--update-baseline` lowers a row and drops a fixed one, never adds or raises one, and refuses a missing baseline file.
- `--init-baseline` also creates a missing one holding every current violation.
- Both read the whole tree (no `--file` / `--staged`).
- `--function-baseline` prints the function-length baseline text.
- `--benchmark` prints the wall time of each phase (config, discovery, analysis, judge) and the time summed over workers for read, rules and `nested_anonymous_namespaces`.

## Regex dialect

Custom `[[regex_rules]]` patterns are compiled with `std::regex` (ECMAScript).
Python-only syntax (look-behind `(?<=x)`, named groups `(?P<x>)`, inline flags `(?i)`) is reported as an invalid pattern of that rule.

## Build and test

```powershell
cd Tools\Lint
cmake --preset msvc; cmake --build --preset msvc     # Release, /W4 /WX; clang-cl and gcc presets too
Build\MSVC\Release\LintTests.exe                     # doctest: SIMD vs scalar, TOML schema, every rule
cd ..\..                                            # the repository root
python -IB Tools\Lint\Tests\CLITests.py --timing      # the real programs; median wall ms
```

- `-DPRISMLINT_AVX2=ON` builds 32-byte lanes (needs an AVX2 CPU); the default SSE2 build runs on every x64 machine.
- doctest comes from [`ThirdParty/doctest`](../../ThirdParty/doctest).
- `Tests/LintTests.cpp` pins every rule's judgement, the SIMD scans against their scalar references, the anonymous-namespace pre-filter and the baseline options.
- `Tests/CLITests.py` runs the engine and the launcher over this repository and over small synthetic trees (exit codes, report, baseline options, `--benchmark` phases).

## Layout

- `../Common/SIMDScan.h`: the byte scans (`FindFirstOf`, `CollectPositions`, `CountByte`, `FindSequence`).
  - `../Common/FastRead.h`: one-call file read.
    Both have one `Lanes` struct per instruction set, a scalar reference and a scalar tail.
- `Src/TOMLLite.*`: the strict TOML subset reader.
  - `Src/LintConfig.*`: the schema of [`Tools/LintRules.toml`](../../Tools/LintRules.toml) as data.
- `Src/CppText.*`:
  a file as structure of arrays (text, blanked code, directive-blanked code, newline and `{}();` offsets).
- `Src/CppHeads.*`, `Src/TextMatch.h`: what the text before `{` / `;` opens.
- `Src/CppRules.*`: per-file findings.
  - `Src/LintEngine.*`: file gathering, the parallel pass, judging and the report.
- `Src/AnonymousNamespaces.*`:
  `nested_anonymous_namespaces`, codeformat's pass on a file's stored bytes (`Exclude:` of `.codeformat` honoured).

When a judgement or report line changes, bump `PROTOCOL_VERSION` in `Src/LintEngine.h` together with `ENGINE_PROTOCOL` in [`Tools/Lint.py`](../../Tools/Lint.py).
An older binary then refuses the run until it is rebuilt.
