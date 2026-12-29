# codeformat benchmarks

A typical 5-20 KB file takes 5-30 µs warm, and the largest corpus file (96 KB) about 0.4 ms.
One edit in a 238 KB document takes about 27 µs with `CodeFormat --server`.
How the formatter works and how to use it: [Formatter.md](Formatter.md).

Setup of the measurements:

- Run: `CodeFormatBench ../../Style/Expected <folder with a large C++ code base> --reps=400` from [`Tools/CodeFormat/Formatter`](../../Tools/CodeFormat/Formatter) (source: `Bench/Bench.cpp`).
- Corpus: 50 files, 993 KB.
  It holds a large C++ code base that is not part of this repository, and `Tools/Style/Expected/*.cpp`.
- Machine:
  Intel Core i7-14700KF (28 hardware threads), Windows 11, Release builds, 2026-11-01.
- Timings are warm:
  the workspace is reused and the text is in memory, the way an editor server would run them.
  The CLI adds process start and file IO on top.

## Results (min / median of 400 repetitions per file)

The file names of that code base are replaced by sample names.

| File | Bytes | Lex only (min) | Full file (min / median) | Range 3 lines (min / median) |
|---|---:|---:|---:|---:|
| sample/file_16.cpp | 96262 | 173.1 µs | 391.2 / 418.9 µs | 288.6 / 309.2 µs |
| sample/file_18.h | 10420 | 4.1 µs | 5.6 / 5.8 µs | 4.9 / 5.1 µs |
| sample/file_23.cpp | 3450 | 3.9 µs | 6.5 / 6.7 µs | 5.8 / 6.0 µs |
| sample/file_34.cpp | 55882 | 81.7 µs | 192.1 / 203.5 µs | 125.1 / 136.0 µs |
| sample/file_40.cpp | 13282 | 13.5 µs | 21.3 / 22.7 µs | 17.5 / 18.8 µs |
| sample/file_44.cpp | 1187 | 0.5 µs | 0.8 / 0.9 µs | 0.8 / 0.8 µs |

| Summary | msvc | clang-cl |
|---|---:|---:|
| Median of per-file medians, full file | 13.6 µs | 9.3 µs |
| Single-thread throughput | 370 MB/s | 470 MB/s |
| Whole corpus (50 files), 1 worker | 4.6 ms | 2.9 ms |
| Whole corpus, 28 workers (thread start included) | 1.5 ms | 0.8 ms |

## Against the targets

- **Full file well under a millisecond for typical files: met.**
  The largest corpus file (96 KB, 2400 lines) takes 0.33-0.42 ms.
- **Range mode in microseconds: met only for small and medium files.**
  A 3-line range takes 2-25 µs for files up to ~20 KB, but 0.3-0.4 ms for a 96 KB file.
  Range mode has to lex the whole file, because a comment, raw string or `#if` earlier in the file decides what a later token is.
  In the table above it also annotates the whole file; range mode now asks a [local query](#incremental-range-mode) instead.
- **Where the time goes:** lexing is about 45% of the time for the largest file, annotation (bracket matching and brace classification) 30%, and the passes with the emit 25%.
- **On-type speed:**
  `CodeFormat --server` keeps the token arrays per document and re-lexes only the damaged region.
  The cost follows the edit, not the file (see [the formatter page](Formatter.md)).
- **Parallel scaling:**
  the corpus runs 3 to 4 times faster with the pool of 28 workers.
  50 small files finish in 3 ms single-threaded, so thread start-up (about 20-30 µs each) and the largest file dominate.
  The pool pays off for hundreds of files.
- `-i` / `--check` on disk adds file IO and process start, a few ms on Windows.
  With `--clang-format` it also adds the clang-format process, tens of ms per file, which dominates everything above.

## Range-mode profile

Profile of `sample/file_16.cpp` with `CodeFormatBench` (96 KB, 25k tokens, msvc, min of 500+):

| Phase | Time |
|---|---:|
| Lex | 174 µs |
| Annotate (bracket matching, brace classification) | 117 µs |
| Passes + emit, whole file | ~100 µs |
| Passes + emit, 3-line range | ~0 µs |
| **Range mode total** | **290 µs** |
| Full file total | 391 µs |

In this profile range mode costs lex + annotate, because only the passes are limited to the range.
The implementation behind these numbers:

- The passes visit only the tokens on the requested lines.
  They are found by binary search on the line column, with 16 lines of slack for comments before `}`.
- Token columns are plain arrays that are never zero-filled and keep their capacity between calls.
- The lexer classifies bytes with a lookup table.
- The annotate pass tests keywords by length first.

`CodeFormat --server` avoids most of that cost:

- It keeps the token columns per document.
- It finds the changed bytes by comparing with the previous text, about 5 µs for 100 KB.
- It re-lexes only from the token before the change until the new tokens line up with the old ones again.
- It asks the local query instead of annotating the file.

## Incremental range mode

Scenario (`CodeFormatBench`, last block of its output): a 238 KB document made of corpus files concatenated.
One character is typed in the middle, then the edited line is formatted.
The numbers are min / median of 300 repetitions, msvc, in-process, with no pipe and no process start.

| Method | min | median |
|---|---:|---:|
| Stateless, whole file lexed and annotated (range mode without kept tokens) | 539 µs | 581 µs |
| Stateless, local query (no annotate; lex only) | 337 µs | 380 µs |
| **`Document::Apply` + `Document::FormatRange`** (kept tokens, incremental re-lex, local query) | **26.7 µs** | **27.1 µs** |

How it works:

- `Document` keeps the text and the token columns between requests.
  `Apply(offset, remove, insert)` restarts the lexer one token before the first token touching the edit.
  It lexes into a small scratch array until a new token lines up with an old one (same kind and length at the shifted offset, past the changed bytes), then splices.
  Tokens before the edit stay.
  The unchanged tail is moved once with offsets and line numbers shifted (memmove plus three vectorisable add loops).
  The cost is proportional to the damaged tokens plus a linear pass over the tail.
- `FormatRange` does not annotate the file.
  The passes ask a `Query`: "partner of this bracket", "kind of this `{`".
  The local implementation scans only as far as the question needs: it matches brackets, walks back to the statement start for brace classification, and memoises the answers.
  The whole-file path still uses the annotation arrays.
- Tests:
  `CodeFormatTests` applies 150 random edits per document, or 40 for documents over 200,000 bytes.
  The edits change the token structure: braces, quotes, `/*`, `#`, newlines, raw-string prefixes.
  - It requires the repaired tokens to equal a fresh lex in every column.
  - It compares local-query range runs with full-annotate range runs on edited valid code.
  - It runs on the golden inputs and, with `CODEFORMAT_CORPUS` set to a C++ code base, on every file of it.
- In `CodeFormat --server`, `O` opens a document, `C` applies an edit by byte offset and `G` returns edits for a line range.
  Answers carry edits, not the whole text.

What is not included:

- pipe and process overhead, tens of µs to a few ms depending on the host
- the editor's own cost to convert UTF-16 offsets to bytes
- the clang-format step of the extension pipeline, about 30 ms per call, which dominates on-type use

Limit:
the tail shift is linear in the number of tokens after the edit.
It takes about 25 µs at 238 KB for an edit in the middle.
An edit at the top of a 1 MB file would cost a few hundred µs (an estimate).
