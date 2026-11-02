"""CLI tests for codeformat: exit codes, stdin mode, --lines, -i, and the clang-format ordering.
Usage: python -I tests/test_cli.py <path-to-codeformat.exe>"""
import pathlib
import subprocess
import sys
import tempfile

CODEFORMAT = str(pathlib.Path(sys.argv[1]).resolve())
HERE = pathlib.Path(__file__).resolve().parent
STYLE = HERE.parents[1] / "style"
failures = 0


def Run(args, stdin=None):
    return subprocess.run([CODEFORMAT, *args], input=stdin, capture_output=True)


def Expect(name, condition):
    global failures
    print(("ok   " if condition else "FAIL ") + name)
    failures += 0 if condition else 1


src = (HERE / "golden" / "paren_basic.in.cpp").read_bytes()
want = (HERE / "golden" / "paren_basic.out.cpp").read_bytes()
Expect("stdin mode formats", Run(["--stdin"], src).stdout == want)
Expect("stdin mode is idempotent", Run(["--stdin"], want).stdout == want)
Expect("--check on unformatted exits 1", Run(["--check", "--stdin"], src).returncode == 1)
Expect("--check on formatted exits 0", Run(["--check", "--stdin"], want).returncode == 0)
Expect("--lines limits edits", Run(["--stdin", "--lines=1:2"], src).stdout == src)
Expect("--list-passes", b"paren-own-line" in Run(["--list-passes"]).stdout)
Expect("unknown pass is an error", Run(["--passes=nope", "--stdin"], src).returncode == 2)

with tempfile.TemporaryDirectory() as tmp:
    files = []
    for i in range(6):
        f = pathlib.Path(tmp) / f"f{i}.cpp"
        f.write_bytes(src)
        files.append(str(f))
    r = Run(["--check", *files])
    Expect("--check lists every unformatted file", r.returncode == 1 and r.stdout.decode().count("f") >= 6)
    Expect("-i rewrites in parallel", Run(["-i", *files]).returncode == 0 and all(pathlib.Path(f).read_bytes() == want for f in files))
    Expect("--check after -i is clean", Run(["--check", *files]).returncode == 0)

# clang-format ordering: clang-format undoes `(` on its own line, so the pipeline is clang-format THEN codeformat.
cf = subprocess.run(["clang-format", f"--style=file:{STYLE / '.clang-format'}", "--assume-filename=a.cpp"], input=want, capture_output=True).stdout
Expect("clang-format alone undoes pass (a) (documented)", cf != want)
# assume-filename inside tools/style so clang-format finds .clang-format
final = subprocess.run([CODEFORMAT, "--stdin", "--clang-format", "--assume-filename=" + str(STYLE / "x.cpp")], input=src, capture_output=True)
Expect("pipeline output is stable under the pipeline", subprocess.run([CODEFORMAT, "--stdin", "--check", "--clang-format", "--assume-filename=" + str(STYLE / "x.cpp")], input=final.stdout, capture_output=True).returncode == 0)
Expect("pipeline output is stable under codeformat alone", Run(["--check", "--stdin"], final.stdout).returncode == 0)
# Persistent server: framed requests, answers match the one-shot mode, ranges work, the process stays alive.
def Frame(name, text, first=0, last=0):
    return f"F {len(name)} {len(text)} {first} {last}\n".encode() + name + text


server = subprocess.Popen([CODEFORMAT, "--server"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)


def Ask(frame):
    server.stdin.write(frame)
    server.stdin.flush()
    header = server.stdout.readline().decode().split()
    return header[0], int(header[2]) if len(header) > 2 else 0, server.stdout.read(int(header[1]))


tag, changed, body = Ask(Frame(b"a.cpp", src))
Expect("server formats a request", tag == "R" and changed == 1 and body == want)
tag, changed, body = Ask(Frame(b"a.cpp", want))
Expect("server answers a second request on the same process", tag == "R" and changed == 0 and body == want)
tag, changed, body = Ask(Frame(b"a.cpp", src, 1, 2))
Expect("server honours a line range", changed == 0 and body == src)
def AskRaw(frame):
    server.stdin.write(frame)
    server.stdin.flush()
    header = server.stdout.readline().decode().split()
    return header[0], server.stdout.read(int(header[1]))


def ApplyPayload(text, payload):
    out, cursor = b"", 0
    while payload:
        line, _, payload = payload.partition(b"\n")
        offset, remove, length = (int(v) for v in line.split())
        out += text[cursor:offset] + payload[:length]
        cursor, payload = offset + remove, payload[length:]
    return out + text[cursor:]


# Document requests: open, edit by byte offset, ask for edits of a line range.
doc = b"void F()\n{\n    Call(\n        1\n    );\n    int a = 0;\n}\n"
tag, _ = AskRaw(b"O 1 %d\n" % len(doc) + b"d" + doc)
Expect("document open", tag == "K")
tag, payload = AskRaw(b"G 1 3 5\nd")
Expect("range edits move '(' without sending the document", tag == "X" and ApplyPayload(doc, payload) == doc.replace(b"Call(", b"Call\n    ("))
tag, _ = AskRaw(b"C 1 %d 1 0\nd" % doc.index(b"int a = 0"))
Expect("incremental edit accepted", tag == "K")
doc2 = doc[: doc.index(b"int a = 0")] + doc[doc.index(b"int a = 0") + 1 :]
tag, payload = AskRaw(b"G 1 3 5\nd")
Expect("edits still correct after the edit", tag == "X" and ApplyPayload(doc2, payload) == doc2.replace(b"Call(", b"Call\n    ("))
tag, _ = AskRaw(b"G 3 1 2\nzzz")
Expect("unknown document is an error", tag == "E")
server.stdin.close()
Expect("server exits cleanly on EOF", server.wait(timeout=5) == 0)
# annotate (file header): commented copies from sidecar notes; //> lines only, so stripping them gives the source back.
with tempfile.TemporaryDirectory() as tmp:
    root = pathlib.Path(tmp)
    (root / "src").mkdir()
    (root / "docs" / "notes" / "src").mkdir(parents=True)
    source_text = "// src/a.cpp\n// summary\n#include <x.h>\n\nvoid F()\n{\n    Call(1);\n}\n"
    (root / "src" / "a.cpp").write_bytes(source_text.encode())
    notes_file = root / "docs" / "notes" / "src" / "a.cpp.notes"
    notes_file.write_text("# ignored\n@file\n  Long description.\n\n  Second paragraph.\n@at Call(\n  Why this call.\n", encoding="utf-8")
    r = subprocess.run([CODEFORMAT, "annotate", "--root", str(root)], capture_output=True)
    copy = root / "docs" / "annotated" / "src" / "a.cpp"
    got = copy.read_text(encoding="utf-8") if copy.exists() else ""
    want_copy = ("// src/a.cpp\n// summary\n//> Long description.\n//>\n//> Second paragraph.\n#include <x.h>\n\nvoid F()\n{\n"
                 "    //> Why this call.\n    Call(1);\n}\n")
    Expect("annotate writes the commented copy", r.returncode == 0 and got == want_copy)
    Expect("stripping //> lines gives the source back", "".join(l for l in got.splitlines(True) if "//>" not in l) == source_text)
    Expect("annotate lists the compiled copies", "src/a.cpp" in (root / "docs" / "annotated" / "sources.cmake").read_text())
    Expect("annotate --check is clean after writing", subprocess.run([CODEFORMAT, "annotate", "--root", str(root), "--check"], capture_output=True).returncode == 0)
    (root / "src" / "a.cpp").write_bytes((source_text + "// more\n").encode())
    Expect("annotate --check notices a changed source", subprocess.run([CODEFORMAT, "annotate", "--root", str(root), "--check"], capture_output=True).returncode == 1)
    notes_file.write_text("@at nothing like this\n  x\n", encoding="utf-8")
    bad = subprocess.run([CODEFORMAT, "annotate", "--root", str(root)], capture_output=True)
    Expect("a stale anchor is an error, not silently dropped", bad.returncode == 1 and b"anchor not found" in bad.stderr)
# The standard's layout passes: off by default, switched on by a .codeformat file, listed by --report.
LAYOUT_PASSES = "paren-own-line,trailing-comma,brace-own-line,expand-initializer,blank-between-blocks"
layout_src = b"Texture t = { .a = 1, .b = 2, .c = 3 };\nvoid F()\n{\n    if (a)\n    {\n        b();\n    }\n    c();\n}\n"
Expect("layout passes are off by default", Run(["--no-config", "--stdin"], layout_src).stdout == layout_src)
with tempfile.TemporaryDirectory() as tmp:
    config_dir = pathlib.Path(tmp)
    (config_dir / ".codeformat").write_text("# standard layout\npasses = expand-initializer, blank-between-blocks\nexpand_min_fields = 4\n", encoding="utf-8")
    configured = subprocess.run([CODEFORMAT, "--stdin"], input=layout_src, capture_output=True, cwd=config_dir).stdout
    Expect(".codeformat switches passes on", b"    c();" in configured and b"    }\n\n    c();" in configured)
    Expect(".codeformat expand_min_fields is honoured", b"{ .a = 1, .b = 2, .c = 3 }" in configured)
    ignored = subprocess.run([CODEFORMAT, "--no-config", "--stdin"], input=layout_src, capture_output=True, cwd=config_dir).stdout
    Expect("--no-config ignores it", ignored == layout_src)
    overridden = subprocess.run([CODEFORMAT, "--stdin", "--passes=expand-initializer"], input=layout_src, capture_output=True, cwd=config_dir).stdout
    Expect("--passes on the command line wins over the file", b"{ .a = 1, .b = 2, .c = 3 }" in overridden and b"\n\n" not in overridden)
    sample = config_dir / "a.cpp"
    sample.write_bytes(layout_src)
    report = subprocess.run([CODEFORMAT, "--report", "--no-config", "--passes=" + LAYOUT_PASSES, str(sample)], capture_output=True, text=True).stdout
    rows = {line.split("\t")[0]: line.split("\t")[1:] for line in report.splitlines()}
    Expect("--report counts files, edits and lines per pass", rows.get("expand-initializer", [])[:1] == ["1"] and rows.get("blank-between-blocks", [])[:1] == ["1"] and rows.get("scanned", [""])[0] == "1")

# The pipeline repeats clang-format and codeformat until the text stops changing, so one run reaches the fixed point.
proposed = STYLE / "proposed" / "x.cpp"
pipeline_src = b"const float m[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };\nvoid F()\n{\n    Call(x, { .a = 1, .b = 2, .c = 3 });\n}\n"
pipeline = ["--stdin", "--clang-format", "--no-config", "--passes=" + LAYOUT_PASSES, "--assume-filename=" + str(proposed)]
first = Run(pipeline, pipeline_src).stdout
Expect("pipeline with the layout passes produces the standard's shape", b"] =\n{\n    { 1, 0, 0, 0 },\n" in first and b"    Call\n    (\n        x,\n        {\n            .a = 1," in first)
Expect("pipeline with the layout passes is stable in one run", Run(pipeline + ["--check"], first).returncode == 0)
sys.exit(1 if failures else 0)
