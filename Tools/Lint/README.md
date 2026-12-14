# prismlab_lint

The C++ engine of the lint rules in [`Tools/lint_rules.toml`](../lint_rules.toml): `hot_containers`, `function_length`,
`local_types`, `control_nesting`, `acronyms`, `anonymous_namespaces` and `[[regex_rules]]`, judged exactly as
[`Tools/lint.py`](../lint.py) judges them, about 100 times faster (one pass per file on all cores; newline, brace and literal
bytes are found with SSE2 / AVX2 / NEON lanes). `anonymous_namespaces` runs codeformat's own `move-anonymous-namespace` pass
in check mode, linked in from `codeformat_core` (`../CodeFormat/Formatter`), so it counts exactly the files
`codeformat --check --passes=move-anonymous-namespace` lists for `Tools/lint.py`; no codeformat process is started.

## Use

`Tools/lint.py` dispatches to it by itself:
a run over the repository's own tree and rules hands the rules above (not the regex
rules, see below) to the first binary it finds and runs the rest in Python; the report is the same, line for line.
It looks for:

1. `PRISMLAB_LINT_EXE` (when set and naming no file: no C++ engine),
2. `Tools/bin/prismlab_lint(.exe)`, the copy every Release build writes (git-ignored, kept when `build/` is deleted), then
   `Tools/Lint/build/{msvc/Release,clang-cl/Release,gcc}/prismlab_lint(.exe)`, each only when newer than every file of `Src/`
   and of `../CodeFormat/Formatter/Src/`,
3. `<checkouts folder>/.tooling/prismlab_lint/prismlab_lint.exe` (shared by the worktrees).

`python -IB Tools/lint.py --python` never dispatches; a missing binary, a protocol mismatch or any engine error falls back to
Python (stderr says which engine ran). `--update-baseline`, `--init-baseline` and `--selftest` always run in Python.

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

### Regex dialect: ECMAScript here, Python in `Tools/lint.py`

The two engines do not read `pattern` the same way:

- `prismlab_lint.exe` run directly compiles every `[[regex_rules]]` pattern with `std::regex` (ECMAScript).
  Python-only syntax (look-behind `(?<=x)`, named groups `(?P<x>)`, inline flags `(?i)`) is reported as an invalid
  pattern of that rule, and a pattern both dialects accept can still match differently (for example `\s`, `\w` and `\b`
  on non-ASCII text).
- `Tools/lint.py` therefore never hands the custom `[[regex_rules]]` to the C++ engine: it runs them in Python's `re`, the
  dialect `Tools/lint_rules.toml` is written in, and only the fixed rules above go to the binary.

Treat a direct `prismlab_lint.exe` regex result as a quick check; `python -IB Tools/lint.py` is the authority.

## Build and test

```powershell
cd Tools\Lint
cmake --preset msvc; cmake --build --preset msvc     # Release, /W4 /WX; clang-cl and gcc presets too
build\msvc\Release\lint_tests.exe                     # doctest: SIMD vs scalar, TOML schema, every rule
python -IB ..\..\Tools\Lint\Tests\parity.py --stress --timing   # from the repository root: C++ vs Python, row by row
Copy-Item build\msvc\Release\prismlab_lint.exe ..\..\..\.tooling\prismlab_lint\  # the shared copy Tools/lint.py finds
```

`-DPRISMLINT_AVX2=ON` builds 32-byte lanes (needs an AVX2 CPU); the default SSE2 build runs on every x64 machine.
doctest comes from `ThirdParty/doctest`, else from `.tooling/doctest` beside the checkouts.

`Tests/parity.py` compares the two engines:
the report of the C++-supported rules, every function row (name, length, first
line, nesting depth and its line, local types), acronym finding, banned-container use and file `anonymous_namespaces` counts
(against the codeformat program Tools/lint.py runs), the same rows over a widened tree
(`--stress`: Source, Tests, Tools, ThirdParty, Examples, Platform, nothing exempt), and the full report over that tree with tight
limits and edited baselines so every failure and note kind is printed.

## Layout

- `../Common/SimdScan.h`: the byte scans (`FindFirstOf`, `CollectPositions`, `CountByte`): one `Lanes` struct per instruction set,
  scalar reference, scalar tail.
- `Src/TomlLite.*`: the strict TOML subset reader; `Src/LintConfig.*`: the schema of `Tools/lint_rules.toml` as data.
- `Src/CppText.*`:
  a file as structure of arrays (text, blanked code, directive-blanked code, newline and `{}();` offsets).
- `Src/CppHeads.*`, `Src/TextMatch.h`: what the text before `{` / `;` opens (ports of `classify_head`, `is_control_head`).
- `Src/CppRules.*`:
  per-file findings; `Src/LintEngine.*`: file gathering, the parallel pass, judging and the report.
- `Src/AnonymousNamespaces.*`: `anonymous_namespaces`, codeformat's pass on a file's stored bytes (`Exclude:` of `.codeformat`
  honoured).

When a judgement or report line of a rule changes in `Tools/lint.py`, port it here and bump `PROTOCOL_VERSION` in
`Src/Main.cpp` together with `CPP_ENGINE_PROTOCOL` in `Tools/lint.py`: an older binary then refuses the run and Python takes
over until it is rebuilt.
