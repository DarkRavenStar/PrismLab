# Source/Jobs/Bench/JobsSweep.py
# Runs JobsBench for every job-system variant at several thread counts and prints Markdown tables (Docs/Benchmarks/Jobs.md).
"""Usage (from the repository root, after building JobsBench in Release):
  python -I Source/Jobs/Bench/JobsSweep.py <path to JobsBench(.exe)> [--threads 1,2,4,8,...] [--variants all|name,...]
                                     [--csv out.csv] [--markdown out.md]

Timing run: run it with nothing else competing for the cores, e.g.
  python -I Source/Jobs/Bench/JobsSweep.py ...

Each (variant, thread count) is one JobsBench process; JobsBench already keeps the best of 5 repeats per test.
Threads = workers + 1 (the producer / creating thread counts as one). 1 thread is inline mode, the same for every
variant, so it is run once. A row whose process fails or prints WRONG RESULT stops the sweep with its output.
"""

import argparse
import csv
import subprocess
import sys
from pathlib import Path

# name: JobsBench arguments (queue, wake, ParallelFor kind[, wait kind]). The first is the baseline.
VARIANTS = {
    "baseline": ("spin", "condvar", "eager"),
    "chaselev": ("chaselev", "condvar", "eager"),
    "ring": ("ring", "condvar", "eager"),
    "spin+futex+split": ("spin", "futex", "split"),
    "chaselev+futex+split": ("chaselev", "futex", "split"),
    "chaselev+futex+batches": ("chaselev", "futex", "batches"),
    "chaselev+futex+split+fiber": ("chaselev", "futex", "split", "fiber"),
}

DEFAULT_THREADS = "1,2,4,8,12,16,20,24,28"

COLUMNS = [
    "threads",
    "queue",
    "wake",
    "pfor",
    "tiny",
    "tiny_own",
    "tiny_batch",
    "pfor_chunk",
    "fan_us",
    "fib_ns",
    "fib_ms",
    "wait",
]

HEADER = (
    "| Threads | tiny (ns/job) | tiny-own (ns/job) | tiny-batch (ns/job) | ParallelFor (ns/chunk) | fan-out/in (us/round) | fib(27) (ms) |"
)


def run_one(bench, threads, args):
    command = [str(bench), str(threads - 1), *args]
    result = subprocess.run(command, capture_output=True, text=True, timeout=600)
    lines = [line for line in result.stdout.splitlines() if line.startswith("CSV,")]

    if result.returncode != 0 or not lines or "WRONG RESULT" in result.stdout:
        sys.exit(f"jobs_sweep: {' '.join(command)} failed (exit {result.returncode}):\n{result.stdout}{result.stderr}")

    row = dict(zip(COLUMNS, lines[-1].split(",")[1:]))

    for key in ("fib_ns", "fib_ms"):
        if row[key].startswith("-"):
            row[key] = "n/a"  # SharedRingBuffer cannot run recursive fork-join (JobSystem.h, JobQueueType::SHARED_RING_BUFFER)

    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("bench", type=Path)
    parser.add_argument("--threads", default=DEFAULT_THREADS)
    parser.add_argument("--variants", default="all")
    parser.add_argument("--csv", type=Path)
    parser.add_argument("--markdown", type=Path)
    options = parser.parse_args()
    names = list(VARIANTS) if options.variants == "all" else options.variants.split(",")
    threads = [int(t) for t in options.threads.split(",")]
    rows = []
    inline_row = None

    for name in names:
        for count in threads:
            if count == 1:
                inline_row = inline_row or run_one(options.bench, 1, VARIANTS[name])
                row = dict(inline_row)
            else:
                row = run_one(options.bench, count, VARIANTS[name])

            row["variant"] = name
            rows.append(row)
            print(f"{name:26} {count:3} threads: " + "  ".join(f"{c}={row[c]}" for c in COLUMNS[4:11]), flush=True)

    out = []

    for name in names:
        out.append(f"### {name} ({' / '.join(VARIANTS[name])})\n")
        out.append(HEADER)
        out.append("|---|---|---|---|---|---|---|")

        for row in (r for r in rows if r["variant"] == name):
            out.append(
                f"| {row['threads']} | {row['tiny']} | {row['tiny_own']} | {row['tiny_batch']} | {row['pfor_chunk']} "
                f"| {row['fan_us']} | {row['fib_ms']} |"
            )

        out.append("")

    text = "\n".join(out)
    print(text)

    if options.markdown:
        options.markdown.write_text(text, encoding="utf-8")

    if options.csv:
        with options.csv.open("w", newline="", encoding="utf-8") as handle:
            writer = csv.DictWriter(handle, fieldnames=["variant", *COLUMNS])
            writer.writeheader()
            writer.writerows(rows)


if __name__ == "__main__":
    main()
