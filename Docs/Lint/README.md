# prismlab_lint

The C++ engine of the lint rules in [`Tools/lint_rules.toml`](../../Tools/lint_rules.toml): `hot_containers`, `function_length`,
`local_types`, `control_nesting`, `acronyms`, `header_comment_spacing`, `nested_anonymous_namespaces` and `[[regex_rules]]`. It is the only implementation:
[`Tools/lint.py`](../../Tools/lint.py) is a pass-through launcher. One pass per file on all cores reads each file once; newline, brace and
literal bytes are found with SSE2 / AVX2 / NEON lanes, type keywords with a first/last-byte sequence search. `nested_anonymous_namespaces`
runs codeformat's own `move-anonymous-namespace` pass in check mode, linked in from `codeformat_core` (`../CodeFormat/Formatter`),
only on files a structural pre-filter cannot rule out (no `namespace` keyword, or no anonymous namespace inside a named one).

`[header_comment_spacing]` checks the initial block of `//` lines, accepts LF and CRLF, and requires a blank line or end of file.
Its `dirs`, `suffixes`, `exempt_parts`, `enabled` and shrinking `max_uses` configure the scan and its allowance.

## Use

`python -IB Tools/lint.py [options]` forwards every option to the engine. It runs `PRISMLAB_LINT_EXE` when set, else
`Tools/bin/prismlab_lint(.exe)` (the copy every Release build writes; git-ignored), which it first builds with CMake when it is
missing or older than `Tools/Lint/Src`, `Tools/Common`, `Tools/CodeFormat/Formatter/Src` or the CMake files that build it
(`Tools/Lint/CMakeLists.txt`, `Tools/Lint/CMakePresets.json`, `Tools/CodeFormat/Formatter/CMakeLists.txt`). `--selftest` takes no
other option (the launcher refuses one instead of dropping it).

### Incremental cache

`Tools/bin/.lint_cache.bin` (git-ignored; written only when `Tools/bin` exists) holds, for every analysed file, the findings the
rules extracted from it (function rows with their nesting and local types, banned container uses, acronym findings, regex match
lines, the anonymous-namespace verdict), keyed by `(path, mtime_ns, size)`. The directory walk reads `(mtime, size)` of every file
from the directory listing itself (Windows: `FindFirstFileExW` with `FindExInfoBasic` + `FIND_FIRST_EX_LARGE_FETCH`, one task per
directory on a small worker pool), so a file whose stamp is unchanged is **never opened, read or parsed**: its record is decoded.
Only new or changed files are read and analysed (on all cores). The file is rewritten, through a temporary file renamed over it, only
when a run changed it (a file analysed anew or gone), so repeated warm runs write nothing.

The header carries a magic, the cache format version, `PROTOCOL_VERSION`, FNV-1a hashes of `Tools/lint_rules.toml` and of every
`.codeformat` the run can find (those in the walked folders and above them, by path and bytes), and a stamp of the engine binary: any
difference drops the whole cache. A record that does not decode, or a truncated file, is a miss, never an error. The cache serves
whole-selection runs on the files on disk: `--only` and `--staged` ignore it, and `--file` reads it but never rewrites it.
`--no-cache` neither reads nor writes it (a true cold run); `--benchmark` prints the hits (files never opened) and misses.

Baselines only shrink: `--update-baseline` lowers a row and drops a fixed one, never adds or raises one, and refuses a missing
baseline file; `--init-baseline` also creates a missing one holding every current violation. Both read the whole tree (no `--file`
/ `--staged`). `--function-baseline` prints the function-length baseline text. `--benchmark` prints the wall time of each phase
(config, discovery, analysis, judge) and the time summed over workers for read, rules and `nested_anonymous_namespaces`.

Directly (from anywhere in the repository):

```powershell
Tools\Lint\build\msvc\Release\prismlab_lint.exe                          # every rule it runs
Tools\Lint\build\msvc\Release\prismlab_lint.exe --only acronyms,nesting  # some rules (aliases of Tools/lint.py work)
Tools\Lint\build\msvc\Release\prismlab_lint.exe --staged                 # only the files staged in git, as staged
Tools\Lint\build\msvc\Release\prismlab_lint.exe --file Source\UI\A.cpp   # only these files
Tools\Lint\build\msvc\Release\prismlab_lint.exe --benchmark              # also print wall ms and files/s
Tools\Lint\build\msvc\Release\prismlab_lint.exe --config other.toml --root C:\path\to\repo
```

Exit codes:
`0` every rule passed, `1` a rule failed, `2` a configuration or usage error (an unknown or misspelt key, a missing
folder, an unknown rule, an unreadable file). `--file` / `--staged` runs judge only those files and skip baseline notes about
other files; a regex rule's `max_uses` then counts only their matches.

`--staged` judges the texts in the git index (`git diff --cached --name-only --diff-filter=ACM --no-renames -z`, each
read by its index blob as `git show :<path>` prints it), so an unstaged edit cannot hide a staged violation; a rename counts as
its new path.
It and `--file` exclude each other.

### Regex dialect

Custom `[[regex_rules]]` patterns are compiled with `std::regex` (ECMAScript). Python-only syntax (look-behind `(?<=x)`, named
groups `(?P<x>)`, inline flags `(?i)`) is reported as an invalid pattern of that rule.

## Build and test

```powershell
cd Tools\Lint
cmake --preset msvc; cmake --build --preset msvc     # Release, /W4 /WX; clang-cl and gcc presets too
build\msvc\Release\lint_tests.exe                     # doctest: SIMD vs scalar, TOML schema, every rule
python -IB Tools\Lint\Tests\cli_tests.py --timing   # from the repository root: the real programs; median wall ms
```

`-DPRISMLINT_AVX2=ON` builds 32-byte lanes (needs an AVX2 CPU); the default SSE2 build runs on every x64 machine.
doctest comes from `ThirdParty/doctest`, else from `.tooling/doctest` beside the checkouts.

`Tests/LintTests.cpp` pins every rule's judgement, the SIMD scans against their scalar references, the anonymous-namespace
pre-filter and the baseline options. `Tests/cli_tests.py` runs the engine and the launcher over this repository and over small
synthetic trees (exit codes, report, baseline options, `--benchmark` phases).

## Layout

- `../Common/SIMDScan.h`: the byte scans (`FindFirstOf`, `CollectPositions`, `CountByte`, `FindSequence`); `../Common/FastRead.h`: one-call file read: one `Lanes` struct per instruction set,
  scalar reference, scalar tail.
- `Src/TomlLite.*`: the strict TOML subset reader; `Src/LintConfig.*`: the schema of `Tools/lint_rules.toml` as data.
- `Src/CppText.*`:
  a file as structure of arrays (text, blanked code, directive-blanked code, newline and `{}();` offsets).
- `Src/CppHeads.*`, `Src/TextMatch.h`: what the text before `{` / `;` opens (ports of `classify_head`, `is_control_head`).
- `Src/CppRules.*`:
  per-file findings; `Src/LintEngine.*`: file gathering, the parallel pass, judging and the report.
- `Src/AnonymousNamespaces.*`: `nested_anonymous_namespaces`, codeformat's pass on a file's stored bytes (`Exclude:` of `.codeformat`
  honoured).

When a judgement or report line changes, bump `PROTOCOL_VERSION` in `Src/Main.cpp` together with `ENGINE_PROTOCOL` in
`Tools/lint.py`: an older binary then refuses the run until it is rebuilt.
