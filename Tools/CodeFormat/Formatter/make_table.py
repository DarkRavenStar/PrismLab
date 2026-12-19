"""Regenerates the sample table in Docs/CodeFormat/BENCHMARKS.md from bench-output.txt. Usage: python -I make_table.py"""
import pathlib
import re

HERE = pathlib.Path(__file__).resolve().parent
WANTED = ["schedule_canvas.cpp", "Json.cpp", "render_graph_layout.cpp", "Theme.h", "critical_path.cpp", "stage_probe.cpp"]
ROW = re.compile(r"(\S.*?)\s+(\d+)\s+([\d.]+)us\s+([\d.]+)us\s+([\d.]+)us\s+([\d.]+)us\s+([\d.]+)us$")

rows = []
for line in (HERE / "bench-output.txt").read_text().splitlines():
    m = ROW.match(line)
    if m and any(m.group(1).endswith(w) for w in WANTED):
        name = m.group(1).replace(chr(92), "/").split("/")[-1]
        rows.append(f"| {name} | {m.group(2)} | {m.group(3)} µs | {m.group(4)} / {m.group(5)} µs | {m.group(6)} / {m.group(7)} µs |")

doc = HERE.parents[2] / "Docs" / "CodeFormat" / "BENCHMARKS.md"
text = doc.read_text(encoding="utf-8")
marker = "|---|---:|---:|---:|---:|\n"
head, rest = text.split(marker, 1)
tail = rest.split("\n\n| Summary", 1)[1]
doc.write_text(head + marker + "\n".join(rows) + "\n\n| Summary" + tail, encoding="utf-8")
