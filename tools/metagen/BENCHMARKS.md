# metagen benchmarks

Budgets: warm run of the repository < 10 ms, cold run < 100 ms, typical header < 1 ms.
Measured 2026-11-01 on the machine described under "Profiles and scaling" (Windows 11, MSVC 19.40 Release build of `metagen_bench`, NTFS, machine lock free), with [bench/Bench.cpp](bench/Bench.cpp).
Re-measure (PowerShell, from `tools\metagen` after a Release build):

```powershell
build\msvc\Release\metagen_bench.exe --synthetic build\bench-syn 100
build\msvc\Release\metagen_bench.exe build\bench-repo @inputs.txt   # inputs.txt: one header path per line
```

## Results

In-process times of `metagen::Run` (the whole pipeline: cache, stat, read, parse, emit, write-if-changed, registry, cache file).

| Input set | Files | Size | Cold | Warm (median of 20) | Touched (stat miss, hash hit) | Parse + emit per file |
|---|---|---|---|---|---|---|
| Repository: every `.h`/`.hpp`/`.meta` in `engine`, `source`, metagen's golden inputs (6 of them tagged) | 64 | 277 KB | 18.8 ms | **2.6 ms** | 3.9 ms | untagged: memchr only (0.000 ms); tagged golden header 0.06 ms; the 200-struct fixture (57 KB) 1.9 ms |
| Synthetic, 10 tagged structs x 9 fields per header | 100 | 344 KB | 36.0 ms | 4.2 ms | 6.0 ms | 0.062 ms median, 0.064 ms worst |
| Synthetic, same headers | 1000 | 3.45 MB | 348 ms | 38.3 ms | 46.8 ms | 0.062 ms median, 0.102 ms worst |

Process wall time (Python `subprocess`, 20 runs): warm repository run of `metagen.exe` **11.8 ms** median; `metagen.exe --version` alone 8.0 ms, so about 8 ms of every invocation is Windows process creation (and the antivirus scan of a fresh process), not metagen.

## Against the budgets

| Budget | Result | Verdict |
|---|---|---|
| warm run of the repository < 10 ms | 2.6 ms in process; 11.8 ms as a process, of which 8.0 ms is process start | met for metagen's work; the process start is outside what the tool can change (one process per target per build, never per file) |
| cold run < 100 ms | 18.8 ms (repository), 36 ms (100 headers) | met; 1000 headers take 348 ms (the repository is far from that) |
| typical header < 1 ms | 0.06 ms per tagged header, untagged headers cost one memchr pass | met; only the 200-struct fixture (57 KB, 2000 fields) takes 1.9 ms |

## What the time goes to, and what changed

- First measurement of the warm path: 6.7 ms for 100 headers (67 us per file): `status`, `file_size`, `last_write_time` and an `exists` on the output were four file-system queries per input.
  Now one `directory_entry` per input (one attribute query on Windows) and one listing of the output folder: 4.2 ms for 100 headers (42 us per file), 2.6 ms for the repository.
  What remains per file is mostly that one attribute query plus path normalisation; 1000 files need 38 ms warm, so a repository ten times larger than today's would break the 10 ms budget. Next step if that happens: one directory listing per input folder (`FindFirstFileEx` returns size and time for every file at once) instead of one query per file.
- Cold: reading, hashing, parsing and emitting run on all hardware threads; writing 1001 new files dominates the 1000-header cold run.
- Parse + emit is about 60 us for a 3.4 KB header with 10 tagged structs; the tokenizer skips comments with `memchr`, and untagged headers stop after the `memchr` search for `META_`.
- Repeated warm runs vary (max 8.4 ms against a 2.6 ms median for the repository): Windows file-system caching and background processes, not the tool.

## Profiles and scaling (2026-11-01, tools fb9574e)

Machine: Intel Core i7-14700KF (20 cores, 28 hardware threads), 32 GB, Samsung 990 PRO 2 TB NVMe, Windows 11 Home 10.0.26200, NTFS, Microsoft Defender on.
Build: MSVC 19.40, Release.
Every run had the machine to itself (no build, game or capture running; nothing else was scheduled).
Corpus: synthetic headers from `metagen_bench`, each with 10 tagged structs × 9 fields (3.4 KB per header).

Commands (PowerShell, from `tools\metagen`, after a Release build of the `msvc` preset; run them while no build or game test is running; `$env:TRACY` is the folder of the Tracy 0.14.1 release, the one holding `bin` and `src`):

```powershell
build\msvc\Release\metagen_bench.exe --scaling build\bench-scale-1000 1000
build\msvc\Release\metagen_bench.exe --scaling build\bench-scale-5000 5000
# Profiled build (zones on, Tracy client on): configure once, then capture with Tracy's headless tools
cmake --preset msvc -B build\msvc-profile -DMETAGEN_PROFILE=ON "-DMETAGEN_TRACY_SOURCE_DIR=$env:TRACY/src/public"
cmake --build build\msvc-profile --config Release
& "$env:TRACY\bin\tracy-capture.exe" -o build\trace\metagen.tracy -f -a 127.0.0.1   # in a second terminal, before the run
build\msvc-profile\Release\metagen_bench.exe --scaling build\trace\corpus 1000 build\trace\metagen_trace.json
& "$env:TRACY\bin\tracy-csvexport.exe" build\trace\metagen.tracy > build\trace\zones.csv
```

The Chrome trace (`metagen_trace.json`) opens in ui.perfetto.dev or chrome://tracing; the `.tracy` file opens in `tracy-profiler.exe`.
Zones (`src/ProfileZone.h`, `METAGEN_ZONE`): per file `metagen file` > `read`, `hash`, `parse` > `lex`, `emit`, `write if changed`; per run `metagen run`, `load cache`, `registry`.
The shipped tool is built without them (`METAGEN_PROFILE` is OFF by default).

### Lex, parse and emit per file (one thread, in memory, best of 5 per file)

| Corpus | Lex | Parse (without lex) | Emit | Total | Files per second | MB per second |
|---|---|---|---|---|---|---|
| 1000 headers, 3.4 MB | 10.6 ms (14 %) | 19.5 ms (26 %) | 44.8 ms (60 %) | 75.0 ms | 13,342 | 45.0 |
| 5000 headers, 17.3 MB | 43.2 ms (10 %) | 116.0 ms (28 %) | 260.3 ms (62 %) | 419.5 ms | 11,918 | 40.3 |

Per header: lex 7 µs, parse 19 µs, emit 42 µs (medians); the worst header of 5000 took 0.10 ms to emit.
Emitting is the largest part: it builds the text with many small `std::string` concatenations; this is the place to optimise if the CPU part ever matters (it does not today, see the next tables).

### Thread scaling (`metagen::Run`, no cache, best of 3)

"Compare": the outputs exist and are equal, so every file is read, hashed, parsed, emitted and compared, and nothing is written (the CPU part).
"Write": empty output folder, every file is created.

| Threads | 1000 compare | 1000 write | 5000 compare | 5000 write |
|---|---|---|---|---|
| 1 | 167 ms (1.00×) | 642 ms (1.00×) | 1060 ms (1.00×) | 3875 ms (1.00×) |
| 2 | 122 ms (1.37×) | 490 ms (1.31×) | 611 ms (1.73×) | 2472 ms (1.57×) |
| 4 | 93 ms (1.79×) | 390 ms (1.65×) | 350 ms (3.03×) | 2102 ms (1.84×) |
| 8 | 73 ms (2.31×) | 389 ms (1.65×) | 325 ms (3.26×) | 1892 ms (2.05×) |
| 16 | 63 ms (2.65×) | 372 ms (1.73×) | 257 ms (4.12×) | 2137 ms (1.81×) |
| 28 | 51 ms (3.29×) | 389 ms (1.65×) | 264 ms (4.02×) | 1875 ms (2.07×) |

- Compare runs stop scaling at about 16 threads: what remains is serial (the per-input `directory_entry` query in the naming loop, the cache file, the registry). The warm run of the same 5000 files, which does only that serial part, takes 229 ms of the 264 ms.
  Next step if a repository ever gets this large: one directory listing per input folder (`FindFirstFileEx`) instead of one query per file (already noted above).
- Write runs barely scale: creating a file is the cost, not metagen's work. The profiled cold run (Chrome trace, 28 threads, 3 runs × 1000 files) shows a mean per file of 9.2 ms in `write if changed` against 0.11 ms emit, 0.09 ms read, 0.06 ms parse (lex 0.014 ms) and 0.001 ms hash; one cold run of 1000 files took about 390 ms wall time.
  Those numbers include Tracy's per-zone overhead (the profiled build had the Tracy client on); the stage shares agree with the unprofiled split above.
  Why file creation costs that much is not measured (see below); NTFS file creation plus Defender's scan of each new file is the likely cause.

### Cache cases (single runs, in this order)

| Case | 1000 headers | 5000 headers | Parsed | Written |
|---|---|---|---|---|
| cold: no cache, no outputs | 679 ms | 6062 ms | all | all + registry |
| warm: size and time hit | 62 ms | 229 ms | 0 | 0 |
| touched: time changed, content hash hit | 36 ms | 177 ms | 0 | 0 |
| warm again | 51 ms | 172 ms | 0 | 0 |
| cache file deleted: parse and compare, no write | 62 ms | 228 ms | all | 0 |
| about 11 % of outputs deleted | 82 ms | 572 ms | 11 % | 11 % |

- Single runs, so they carry noise: the first warm run after the cold run is slower than the touched run that follows it (the cold run's writes are still being flushed and scanned); compare the medians in the first table of this file for warm-run budgets.
- Deleting the cache file costs little (62 ms against 62 ms warm for 1000 files): parsing and comparing 1000 headers is cheap; re-creating outputs is what costs (11 % of the outputs re-created: +20 ms for 1000, +344 ms for 5000).

### Not measurable here, and why

- A cold operating-system file cache: emptying the Windows standby list needs administrator rights (RAMMap / `NtSetSystemInformation`), which the measurements did not use. Every number here has the inputs in the file cache after the first read.
- Defender's share of file creation: excluding the output folder from scanning changes a security setting (not done); the gap between "write" and "compare" is the upper bound of creation plus scanning.
- CPU cache misses and branch counters: hardware performance counters need administrator rights or VTune; not available.
- Disk throughput was not measured per run. The generated files take 25 MB on disk for 1000 headers and 136 MB for 5000 (allocated size, `du -sm`); at the 2.7 GB/s or more an NVMe SSD writes sequentially, that is under 0.1 s, so the file count, not the bytes, is the likely limit (Unverified: no disk counters were recorded).

## Compile cost and batching (2026-11-02, tools f849c38, engine 7732eb8)

Same machine as above; MSVC 19.40 Release (`/O2`), Ninja, every run alone on the machine.
Question from the cold-run profile: is file creation the cost to attack? Measured: no; compiling the generated files is.

### File creation alone (`metagen_bench --create <dir> 1000`, fopen + fwrite + fclose, best of 3)

| Files of 3.5 KB | Threads | Folders | µs per file |
|---|---|---|---|
| .cpp | 1 | 1 | 180-214 |
| .cpp | 4 / 8 / 28 | 1 | 197 / 195 / 189 |
| .cpp | 8 / 28 | 8 / 28 | 91 / 89 |
| .cpp, empty / 35 KB | 1 | 1 | 119 / 307 |
| .dat / .txt | 1 | 1 | 189 / 182 |

- Creating a file costs about 0.2 ms; threads writing into one folder do not help (each create updates the folder's index), spreading the files over folders halves it.
  The 9.2 ms per file of the cold-run profile above was 28 threads queueing on one folder, not the cost of one create.
- Microsoft Defender's real-time protection is on (`Get-MpComputerStatus`; nothing was changed). Its engine (MsMpEng, performance counter `\Process(MsMpEng)\% Processor Time`) used about 50 CPU-seconds during the 9.6 s run that created about 12,000 files (idle before: 30-53 % of one core), about 4 ms of scanning CPU per file on other cores.
  Its share of the wall time cannot be isolated without excluding the folder, which is a security setting and was not done; size matters (0.12 ms empty, 0.31 ms at 35 KB), the extension does not.
- metagen already skips creation when the content is equal (write-if-changed; "cache file deleted" in the cache table: parse and compare, nothing written).

### What a generated file costs to compile (inside one MSVC environment)

| Generated files in one translation unit | Compile time | Per file |
|---|---|---|
| 1 | 309 ms | 309 ms |
| 2 / 4 / 8 | 330 / 315 / 310 ms | 165 / 79 / 39 ms |
| 16 | 336 ms | 21 ms |
| 32 / 64 / 128 | 388 / 505 / 733 ms | 12 / 7.9 / 5.7 ms |

`cl` on an empty file takes 40 ms; each translation unit spends about 270 ms more parsing `reflect/Registry.h` and the standard headers, and each generated file adds about 3.4 ms.
For 1000 headers compiled one by one that is about 300 s of compiler time, against about 0.3 s for metagen to write the files.

### Whole build by `BATCH_SIZE` (`bench/build_bench/measure_build.py`, 1000 synthetic headers)

`metagen_target(... BATCH_SIZE n)` compiles `<target>.batch<k>.meta.cpp` files, each including up to n generated files; the generated files themselves are unchanged.
Clean build = metagen plus every generated translation unit of the library (engine libraries and metagen built before); edit = one header gains a field, rebuild.

| BATCH_SIZE | Translation units | Clean build | One header edited |
|---|---|---|---|
| 1 (before) | 1001 | 33.0 s | 0.87 s |
| 4 | 251 | 9.0 s | 0.76 s |
| **16 (new default)** | **63** | **3.3 s** | **0.74 s** |
| 64 | 16 | 1.9 s | 0.92 s |

- 16 is the default (`REFLECT_METAGEN_BATCH_SIZE`, engine `reflect/cmake/Metagen.cmake`): ten times faster clean builds, no slower edits. 64 builds faster from clean but makes every edit recompile 64 files' worth of tables.
- Correctness: engine/reflect's tests (both runtime variants) pass with the default; each test target compiles one batch object. The record arrays of `.meta` tables carry the file stem (`RECORDS_nodes`), so files of one target can share a translation unit.

### Pre-scan for comment tags (`metagen_bench --prescan @list`, 823 real headers of engine and prismlab including thirdparty, 17.3 MB, best of 20)

| Scan | Time | Throughput | Files with a hit |
|---|---|---|---|
| `HasHeaderTags` (`META_`, memchr for 'M') | 1.01 ms | 17.6 GB/s | 9 |
| `HasCommentTags` (`//[[`, memchr for '[') | 0.50 ms | 35.8 GB/s | 1 |

The comment-tag pre-scan is twice as fast: '[' is rarer in C++ headers than 'M'. Untagged headers keep costing one pass of memchr.
