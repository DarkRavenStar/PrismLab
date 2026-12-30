"""CLI tests for codeformat: exit codes, stdin mode, --lines, -i, and the clang-format ordering.
Usage: python -I Tests/TestCLI.py <path-to-CodeFormat.exe>"""

import atexit
import importlib.util
import json
import os
import pathlib
import shutil
import stat
import subprocess
import sys
import tempfile

CODEFORMAT = str(pathlib.Path(sys.argv[1]).resolve())
HERE = pathlib.Path(__file__).resolve().parent
STYLE = HERE / "Style"  # copy of Templates/.clang-format
failures = 0

# Every codeformat started below without its own cwd runs in this empty folder: run from a checkout that has a .codeformat
# above the current folder (PrismLab's root), codeformat would load it and the default-behaviour expectations would fail.
NEUTRAL = tempfile.mkdtemp(prefix="codeformat-cli-")
os.chdir(NEUTRAL)


@atexit.register
def RemoveNeutral():
    os.chdir(HERE)
    shutil.rmtree(NEUTRAL, ignore_errors=True)


def Run(args, stdin=None):
    return subprocess.run([CODEFORMAT, *args], input=stdin, capture_output=True)


def Expect(name, condition):
    global failures
    print(("ok   " if condition else "FAIL ") + name)
    failures += 0 if condition else 1


def FindClangFormat():
    """The clang-format of PrismLab's Tools/Toolchains.py (LLVM_ROOT, PATH, the LLVM of Visual Studio) where this folder sits in that
    repository; the one on PATH otherwise. None when there is none."""

    shared = HERE.parents[2] / "ToolCommon.py"

    if not shared.is_file():
        return shutil.which("clang-format")

    tool_common = sys.modules.get("ToolCommon")

    if tool_common is None:
        spec = importlib.util.spec_from_file_location("ToolCommon", shared)
        tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tool_common)

    found = tool_common.load_tool("Toolchains").find_clang_format()

    return str(found) if found else None


# A stand-in for clang-format, for what the real one cannot show: it copies stdin to stdout and notes when it ran and with
# which arguments. FAKE_BARRIER synchronizes runs; FAKE_GROW adds two lines above the first line of every --lines range.
FAKE_CLANG_FORMAT = """import json, os, sys, time
started = time.time()
if os.environ.get("FAKE_BARRIER"):
    from pathlib import Path
    folder = Path(os.environ["FAKE_LOG"])
    (folder / (str(os.getpid()) + ".ready")).touch()
    deadline = time.monotonic() + 30
    while len(list(folder.glob("*.ready"))) < int(os.environ["FAKE_BARRIER"]):
        if time.monotonic() >= deadline:
            sys.exit(3)
        time.sleep(0.01)
data = sys.stdin.buffer.read()
if os.environ.get("FAKE_GROW"):
    lines = data.splitlines(keepends=True)
    for argument in sys.argv[1:]:
        if argument.startswith("--lines="):
            first = int(argument.partition("=")[2].partition(":")[0])
            lines[first - 1:first - 1] = [b"// grown\\n", b"// grown\\n"]
    data = b"".join(lines)
sys.stdout.buffer.write(data)
with open(os.path.join(os.environ["FAKE_LOG"], str(os.getpid()) + ".json"), "w") as log:
    json.dump({"start": started, "end": time.time(), "args": sys.argv[1:]}, log)
"""

FAKE_FOLDER = pathlib.Path(NEUTRAL) / "fake"
FAKE_FOLDER.mkdir()
(FAKE_FOLDER / "fake.py").write_text(FAKE_CLANG_FORMAT, encoding="utf-8")

if os.name == "nt":
    FAKE = FAKE_FOLDER / "fake-clang-format.bat"
    FAKE.write_text(f'@"{sys.executable}" "%~dp0fake.py" %*\n', encoding="utf-8")
else:
    FAKE = FAKE_FOLDER / "fake-clang-format"
    FAKE.write_text(f'#!/bin/sh\nexec "{sys.executable}" "$(dirname "$0")/fake.py" "$@"\n', encoding="utf-8")
    FAKE.chmod(0o755)

FAKE_OPTION = "--clang-format=" + str(FAKE)


def FakeEnvironment(**settings):
    """The environment for a run with the stand-in; returns it and the fresh folder its notes go to."""

    log = tempfile.mkdtemp(dir=NEUTRAL)

    return dict(os.environ, FAKE_LOG=log, **settings), pathlib.Path(log)


def FakeRuns(log):
    """What the stand-in noted, in the order the runs started."""

    return sorted((json.loads(f.read_text()) for f in log.glob("*.json")), key=lambda run: run["start"])


# Two functions with the same wrapped call, six lines each.
TWO_BLOCKS = b"".join(b"void %s()\n{\n    Call(\n        1\n    );\n}\n" % name for name in (b"F", b"G"))
FIRST_BLOCK_FORMATTED = TWO_BLOCKS.replace(b"Call(", b"Call\n    (", 1)

src = (HERE / "Golden" / "ParenBasic.in.cpp").read_bytes()
want = (HERE / "Golden" / "ParenBasic.out.cpp").read_bytes()
Expect("stdin mode formats", Run(["--stdin"], src).stdout == want)
Expect("stdin mode is idempotent", Run(["--stdin"], want).stdout == want)
Expect("--check on unformatted exits 1", Run(["--check", "--stdin"], src).returncode == 1)
Expect("--check on formatted exits 0", Run(["--check", "--stdin"], want).returncode == 0)
Expect("--lines limits edits", Run(["--stdin", "--lines=1:6"], TWO_BLOCKS).stdout == FIRST_BLOCK_FORMATTED)
Expect("--list-passes", b"paren-own-line" in Run(["--list-passes"]).stdout)
Expect("unknown pass is an error", Run(["--passes=nope", "--stdin"], src).returncode == 2)

with tempfile.TemporaryDirectory() as tmp:
    files = []

    for i in range(6):
        f = pathlib.Path(tmp) / f"f{i}.cpp"
        f.write_bytes(src)
        files.append(str(f))

    r = Run(["--check", *files])
    Expect("--check lists every unformatted file", r.returncode == 1 and sorted(r.stdout.decode().splitlines()) == sorted(files))

    Expect(
        "-i rewrites every file",
        Run(["-i", "--jobs=4", *files]).returncode == 0 and all(pathlib.Path(f).read_bytes() == want for f in files),
    )

    Expect("--check after -i is clean", Run(["--check", *files]).returncode == 0)

# clang-format ordering: clang-format undoes `(` on its own line, so the pipeline is clang-format THEN codeformat.
CLANG_FORMAT = FindClangFormat()
CLANG_FORMAT_OPTION = "--clang-format=" + CLANG_FORMAT if CLANG_FORMAT else "--clang-format"  # the one found, not whatever PATH holds
Expect("clang-format is found (LLVM_ROOT, PATH or Visual Studio's LLVM)", CLANG_FORMAT is not None)

if CLANG_FORMAT:
    cf = subprocess.run(
        [CLANG_FORMAT, f"--style=file:{STYLE / '.clang-format'}", "--assume-filename=a.cpp"], input=want, capture_output=True
    ).stdout
    Expect("clang-format alone undoes this layout (documented)", cf != want)

# assume-filename inside STYLE so clang-format finds .clang-format
STYLED = ["--stdin", "--no-config", CLANG_FORMAT_OPTION, "--assume-filename=" + str(STYLE / "x.cpp")]
final = Run(STYLED, src)
Expect("pipeline output is stable under the pipeline", Run(STYLED + ["--check"], final.stdout).returncode == 0)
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
tag, changed, body = Ask(Frame(b"a.cpp", TWO_BLOCKS, 1, 6))
Expect("server honours a line range", changed == 1 and body == FIRST_BLOCK_FORMATTED)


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
Expect(
    "range edits move '(' without sending the document", tag == "X" and ApplyPayload(doc, payload) == doc.replace(b"Call(", b"Call\n    (")
)
tag, _ = AskRaw(b"C 1 %d 1 0\nd" % doc.index(b"int a = 0"))
Expect("incremental edit accepted", tag == "K")
doc2 = doc[: doc.index(b"int a = 0")] + doc[doc.index(b"int a = 0") + 1 :]
tag, payload = AskRaw(b"G 1 3 5\nd")
Expect("edits still correct after the edit", tag == "X" and ApplyPayload(doc2, payload) == doc2.replace(b"Call(", b"Call\n    ("))
tag, _ = AskRaw(b"G 3 1 2\nzzz")
Expect("unknown document is an error", tag == "E")
server.stdin.close()
Expect("server exits cleanly on EOF", server.wait(timeout=5) == 0)
# The standard's layout passes: off by default, switched on by a .codeformat file, listed by --report.
LAYOUT_PASSES = "paren-own-line,trailing-comma,brace-own-line,expand-initializer,blank-between-blocks"
layout_src = b"Texture t = { .a = 1, .b = 2, .c = 3 };\nvoid F()\n{\n    if (a)\n    {\n        b();\n    }\n    c();\n}\n"
Expect("layout passes are off by default", Run(["--no-config", "--stdin"], layout_src).stdout == layout_src)

with tempfile.TemporaryDirectory() as tmp:
    config_dir = pathlib.Path(tmp)
    (config_dir / ".codeformat").write_text(
        "# standard layout\npasses = expand-initializer, blank-between-blocks\nexpand_min_fields = 4\n", encoding="utf-8"
    )
    configured_result = subprocess.run([CODEFORMAT, "--stdin"], input=layout_src, capture_output=True, cwd=config_dir)
    configured = configured_result.stdout
    Expect(".codeformat switches passes on", b"    c();" in configured and b"    }\n\n    c();" in configured)
    Expect(".codeformat expand_min_fields is honoured", b"{ .a = 1, .b = 2, .c = 3 }" in configured)

    # stderr is a text stream: Windows writes \r\n, so compare with the line ending normalised
    Expect(
        "old .codeformat warns once",
        configured_result.stderr.replace(b"\r\n", b"\n")
        == b"CodeFormat: .codeformat uses the old key = value form; see Templates/.codeformat for the YAML form\n",
    )

    ignored = subprocess.run([CODEFORMAT, "--no-config", "--stdin"], input=layout_src, capture_output=True, cwd=config_dir).stdout
    Expect("--no-config ignores it", ignored == layout_src)
    overridden = subprocess.run(
        [CODEFORMAT, "--stdin", "--passes=expand-initializer"], input=layout_src, capture_output=True, cwd=config_dir
    ).stdout
    Expect("--passes on the command line wins over the file", b"{ .a = 1, .b = 2, .c = 3 }" in overridden and b"\n\n" not in overridden)
    sample = config_dir / "a.cpp"
    sample.write_bytes(layout_src)
    report = subprocess.run(
        [CODEFORMAT, "--report", "--no-config", "--passes=" + LAYOUT_PASSES, str(sample)], capture_output=True, text=True
    ).stdout
    rows = {line.split("\t")[0]: line.split("\t")[1:] for line in report.splitlines()}

    Expect(
        "--report counts files, edits and lines per pass",
        rows.get("expand-initializer", [])[:1] == ["1"]
        and rows.get("blank-between-blocks", [])[:1] == ["1"]
        and rows.get("scanned", [""])[0] == "1",
    )

# The YAML form and its mapping. The input is changed by every pass the files enable, so equal outputs prove the keys
# really switched those passes on: a one-line initializer with four fields, a wrapped call, a block followed by a statement.
mapping_src = b"Texture t = { .a = 1, .b = 2, .c = 3, .d = 4 };\nvoid F()\n{\n    Call(\n        1\n    );\n    if (a)\n    {\n        b();\n    }\n    c();\n}\n"
YAML_ALL = "Version: 1\nParenOwnLine: CallsAndDeclarations\nTrailingComma: true\nBraceOwnLine: true\nExpandInitializer:\n  MinFields: 4\n  MatrixSize: 4\nBlankBetweenBlocks: true\n"
LEGACY_ALL = "passes = paren-own-line, trailing-comma, brace-own-line, expand-initializer, blank-between-blocks\nexpand_min_fields = 4\nmatrix_size = 4\n"
BYTE_ORDER_MARK = b"\xef\xbb\xbf"


def RunWithConfig(config_text, args=(), stdin=mapping_src):
    """Runs codeformat in a fresh folder that holds the given .codeformat (bytes or text); returns the CompletedProcess."""

    with tempfile.TemporaryDirectory() as folder:
        data = config_text if isinstance(config_text, bytes) else config_text.encode("utf-8")
        (pathlib.Path(folder) / ".codeformat").write_bytes(data)

        return subprocess.run([CODEFORMAT, "--stdin", *args], input=stdin, capture_output=True, cwd=folder)


defaults = Run(["--no-config", "--stdin"], mapping_src).stdout  # no file: the default passes only
yaml_result = RunWithConfig(YAML_ALL)
legacy_result = RunWithConfig(LEGACY_ALL)
Expect("the mapping input is changed by the passes", yaml_result.stdout != mapping_src and yaml_result.stdout != defaults)

Expect(
    "YAML and equivalent old .codeformat files format identically",
    yaml_result.returncode == 0 and yaml_result.stdout == legacy_result.stdout,
)

# One round without --clang-format: brace-own-line runs before expand-initializer splits the list, so `= {` stays.
Expect(
    "YAML expands, moves '(' and adds the blank line",
    b"Texture t = {\n    .a = 1,\n" in yaml_result.stdout
    and b"Call\n    (\n" in yaml_result.stdout
    and b"    }\n\n    c();" in yaml_result.stdout,
)

Expect("YAML prints no warning", yaml_result.stderr == b"")
only_expand = RunWithConfig(YAML_ALL, ["--passes=expand-initializer"]).stdout

Expect(
    "--passes overrides the YAML file",
    b".a = 1,\n" in only_expand and b"Call\n" not in only_expand and b"    }\n\n    c();" not in only_expand,
)

paren_off_config = YAML_ALL.replace("CallsAndDeclarations", "Off")

Expect(
    "ParenOwnLine: Off keeps the call",
    b"Call(\n" in RunWithConfig(paren_off_config).stdout and b"    }\n\n    c();" in RunWithConfig(paren_off_config).stdout,
)

Expect(
    "--passes=paren-own-line after ParenOwnLine: Off runs the pass",
    b"Call\n    (\n" in RunWithConfig(paren_off_config, ["--passes=paren-own-line"]).stdout,
)

DEFINITION = b"void Set(\n    int width,\n    int height\n)\n{\n}\n"
MOVED_DEFINITION = DEFINITION.replace(b"Set(", b"Set\n(")

for mode, expected in (("Calls", DEFINITION), ("CallsAndDeclarations", DEFINITION), ("All", MOVED_DEFINITION)):
    Expect(
        f"ParenOwnLine: {mode} lays out a function with a body",
        RunWithConfig(f"Version: 1\nParenOwnLine: {mode}\n", stdin=DEFINITION).stdout == expected,
    )

Expect(
    "BlankBetweenBlocks: false adds no blank line",
    b"    }\n\n    c();" not in RunWithConfig(YAML_ALL.replace("BlankBetweenBlocks: true", "BlankBetweenBlocks: false")).stdout,
)

Expect("ExpandInitializer MinFields is honoured", b"{ .a = 1" in RunWithConfig(YAML_ALL.replace("MinFields: 4", "MinFields: 5")).stdout)
disabled = RunWithConfig(YAML_ALL.replace("  MatrixSize: 4\n", "  MatrixSize: 4\n  Enabled: false\n")).stdout
Expect("ExpandInitializer Enabled: false switches the pass off", b"{ .a = 1" in disabled and b"Call\n    (\n" in disabled)

Expect(
    "ExpandInitializer Enabled wins over the line order",
    RunWithConfig(YAML_ALL.replace("  MinFields: 4\n", "  Enabled: false\n  MinFields: 4\n")).stdout == disabled,
)

Expect("an unknown pass in --passes after a YAML file is an error", RunWithConfig(YAML_ALL, ["--passes=nope"]).returncode == 2)

# A bad file: exit code 2, the line number and the reason on stderr, nothing on stdout.
bad_cases = [
    ("Version: 2\n", b"line 1: supports only Version: 1"),
    ("Version: 1\nNoSuchKey: true\n", b"line 2: unknown key 'NoSuchKey'"),
    ("Version: 1\nTrailingComma: maybe\n", b"line 2: expects true or false"),
    ("Version: 1\nParenOwnLine: Sideways\n", b"line 2: ParenOwnLine must be"),
    ("Version: 1\nMaxRounds: 0\n", b"line 2: MaxRounds must be at least 1"),
    ("Version: 1\nTrailingComma: true\n  Child: 1\n", b"line 3"),
    ("Version: 1\nTrailingComma: true\nTrailingComma: false\n", b"line 3: duplicate key"),
]

for config_text, message in bad_cases:
    bad = RunWithConfig(config_text)
    Expect("bad .codeformat exits 2: " + config_text.splitlines()[-1], bad.returncode == 2 and message in bad.stderr and bad.stdout == b"")

# MaxRounds: one round does not reach the fixed point of the layout passes, the default four do.
standard = HERE / "Style" / "x.cpp"  # Tests/Style/.clang-format: a copy of Templates/.clang-format
pipeline_src = b"const float m[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };\nvoid F()\n{\n    Call(x, { .a = 1, .b = 2, .c = 3 });\n}\n"
PIPELINE_ARGS = [CLANG_FORMAT_OPTION, "--clang-format-style=" + str(STYLE / ".clang-format")]
rounds_config = YAML_ALL.replace("MinFields: 4", "MinFields: 3")
one_round = RunWithConfig(rounds_config + "MaxRounds: 1\n", PIPELINE_ARGS, pipeline_src)
four_rounds = RunWithConfig(rounds_config + "MaxRounds: 4\n", PIPELINE_ARGS, pipeline_src)
Expect("MaxRounds: 1 stops after one round", one_round.returncode == 0 and one_round.stdout != four_rounds.stdout)
Expect("MaxRounds: 4 equals the default", RunWithConfig(rounds_config, PIPELINE_ARGS, pipeline_src).stdout == four_rounds.stdout)

# The key = value form is still read: nothing here may be an error.
for label, content in [
    ("empty passes list", "passes =\n"),
    ("unknown key", "passes =\nno_such_key = 1\n"),
    ("stray line without '='", "stray words\npasses =\n"),
    ("unknown pass name", "passes = no-such-pass\n"),
    ("quote in a comment", 'passes = # "note\n'),
    ("byte order mark", BYTE_ORDER_MARK + b"passes =\n"),
]:
    Expect("old form: " + label + " is accepted", RunWithConfig(content).returncode == 0)

Expect("old form: empty `passes =` switches every pass off", RunWithConfig("passes =\n").stdout == mapping_src)
Expect("old form: a byte order mark does not hide the first key", RunWithConfig(BYTE_ORDER_MARK + b"passes =\n").stdout == mapping_src)

Expect(
    "old form: an unknown pass name keeps the passes before it",
    b"Call\n    (\n" in RunWithConfig("passes = paren-own-line, no-such-pass\n").stdout,
)

Expect("old form: an unknown key only warns", b"unknown key 'no_such_key'" in RunWithConfig("no_such_key = 1\n").stderr)
Expect("old form: passes without paren-own-line leave the call alone", b"Call(\n" in RunWithConfig("passes = trailing-comma\n").stdout)

# A .codeformat that is found by searching but cannot be read (here: a folder with that name) is skipped.
with tempfile.TemporaryDirectory() as folder:
    (pathlib.Path(folder) / ".codeformat").mkdir()
    unreadable = subprocess.run([CODEFORMAT, "--stdin"], input=mapping_src, capture_output=True, cwd=folder)
    Expect("unreadable auto-found .codeformat behaves as no file", unreadable.returncode == 0 and unreadable.stdout == defaults)

    explicit = subprocess.run(
        [CODEFORMAT, "--stdin", "--config=" + str(pathlib.Path(folder) / "missing.codeformat")],
        input=mapping_src,
        capture_output=True,
        cwd=folder,
    )

    Expect("an unreadable --config=FILE is still an error", explicit.returncode == 2)

bom_yaml = RunWithConfig(BYTE_ORDER_MARK + YAML_ALL.encode("utf-8"))
Expect("YAML file with a byte order mark reads", bom_yaml.returncode == 0 and bom_yaml.stdout == yaml_result.stdout)

# The server: P gives the pipeline settings, F with an original text keeps the author's breaks (KeepAuthorBreaks).
with tempfile.TemporaryDirectory() as folder:
    (pathlib.Path(folder) / ".codeformat").write_text(
        'Version: 1\nMaxRounds: 3\nKeepAuthorBreaks: true\nOneOperandPerLine: [ "&&" ]\n', encoding="utf-8"
    )
    keep = subprocess.Popen([CODEFORMAT, "--server"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, cwd=folder)

    def KeepAsk(frame):
        keep.stdin.write(frame)
        keep.stdin.flush()
        header = keep.stdout.readline().decode().split()

        return header[0], keep.stdout.read(int(header[1]))

    tag, body = KeepAsk(b"P\n")
    Expect("server P answers MaxRounds and KeepAuthorBreaks from .codeformat", tag == "R" and body == b"MaxRounds 3\nKeepAuthorBreaks 1\n")
    author = b"bool F()\n{\n    return a &&\n        b &&\n        c;\n}\n"
    joined = b"bool F()\n{\n    return a && b && c;\n}\n"
    tag, body = KeepAsk(b"F 5 %d 0 0\n" % len(joined) + b"a.cpp" + joined)
    Expect("server without an original text leaves the chain joined", tag == "R" and body == joined)
    tag, body = KeepAsk(b"F 5 %d 0 0 %d\n" % (len(joined), len(author)) + b"a.cpp" + joined + author)
    Expect("server with an original text restores the author's chain", tag == "R" and body == author)
    keep.stdin.close()
    Expect("keep-breaks server exits cleanly on EOF", keep.wait(timeout=5) == 0)

# The pipeline repeats clang-format and codeformat until the text stops changing, so one run reaches the fixed point.
pipeline = ["--stdin", CLANG_FORMAT_OPTION, "--no-config", "--passes=" + LAYOUT_PASSES, "--assume-filename=" + str(standard)]
first = Run(pipeline, pipeline_src).stdout

Expect(
    "pipeline with the layout passes produces the standard's shape",
    b"] =\n{\n    { 1, 0, 0, 0 },\n" in first and b"    Call\n    (\n        x,\n        {\n            .a = 1," in first,
)

Expect("pipeline with the layout passes is stable in one run", Run(pipeline + ["--check"], first).returncode == 0)

# Several files are formatted at the same time.
with tempfile.TemporaryDirectory() as tmp:
    files = [pathlib.Path(tmp) / f"p{i}.cpp" for i in range(4)]

    for f in files:
        f.write_bytes(src)

    environment, log = FakeEnvironment(FAKE_BARRIER="4")
    r = subprocess.run(
        [CODEFORMAT, "-i", "--jobs=4", "--no-config", "--passes=", FAKE_OPTION, *map(str, files)], capture_output=True, env=environment
    )
    runs = FakeRuns(log)
    Expect("--jobs=4 runs clang-format for several files at once", r.returncode == 0 and len(runs) == 4)

# Two processes at once: each clang-format run reads its own process's text.
environment, log = FakeEnvironment(FAKE_BARRIER="2")
command = [CODEFORMAT, "--stdin", "--no-config", "--passes=", FAKE_OPTION]
processes = []

for text in (b"int first;\n", b"int second_one;\n"):
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=environment)
    process.stdin.write(text)
    process.stdin.close()
    processes.append((process, text))

answers = [(process.stdout.read(), process.wait(timeout=30), text) for process, text in processes]
Expect("two runs at once keep their own text", all(output == text and code == 0 for output, code, text in answers))

# --lines reaches clang-format too.
untidy = b"int  a;\nint  b;\nint  c;\n"
r = Run(["--stdin", "--no-config", "--passes=", CLANG_FORMAT_OPTION, "--lines=2:2"], untidy)
Expect("--lines leaves the other lines byte-identical under clang-format", r.returncode == 0 and r.stdout == b"int  a;\nint b;\nint  c;\n")
three_blocks = b"// top\n" + b"".join(b"void %s()\n{\n    Call(\n        1\n    );\n}\n" % name for name in (b"F", b"G", b"H"))
environment, log = FakeEnvironment(FAKE_GROW="1")

r = subprocess.run(
    [CODEFORMAT, "--stdin", "--no-config", "--passes=paren-own-line", FAKE_OPTION, "--lines=10:10", "--lines=4:4"],
    input=three_blocks,
    capture_output=True,
    env=environment,
)

asked = [argument for run in FakeRuns(log) for argument in run["args"] if argument.startswith("--lines=")]
Expect("every range goes to clang-format, the last one first", asked == ["--lines=10:10", "--lines=4:4"])
expected = three_blocks.replace(b"    Call(", b"// grown\n// grown\n    Call\n    (", 2)
Expect("the passes follow the lines clang-format moved", r.returncode == 0 and r.stdout == expected)

# -i replaces the file in one step.
with tempfile.TemporaryDirectory() as tmp:
    target = pathlib.Path(tmp) / "a.cpp"
    target.write_bytes(src)
    other_name = pathlib.Path(tmp) / "link.cpp"
    os.link(target, other_name)
    r = Run(["-i", "--no-config", str(target)])
    Expect(
        "-i writes a new file in place of the old one", r.returncode == 0 and target.read_bytes() == want and other_name.read_bytes() == src
    )
    Expect("-i leaves no temporary file", sorted(os.listdir(tmp)) == ["a.cpp", "link.cpp"])
    target.write_bytes(src)
    os.chmod(target, stat.S_IREAD)

    if not os.access(target, os.W_OK):
        r = Run(["-i", "--no-config", str(target)])

        Expect(
            "-i leaves a read-only file alone",
            r.returncode == 2 and target.read_bytes() == src and sorted(os.listdir(tmp)) == ["a.cpp", "link.cpp"],
        )

    os.chmod(target, stat.S_IREAD | stat.S_IWRITE)

# A header the server cannot read ends it: the bytes that follow cannot be told from headers.
for label, header in (("a text request", b"F x\n"), ("a document request", b"G abc\n")):
    broken = subprocess.Popen([CODEFORMAT, "--server"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    broken.stdin.write(header)
    broken.stdin.flush()
    reply = broken.stdout.readline() + broken.stdout.read(len(b"bad request"))

    try:
        code = broken.wait(timeout=5)
    except subprocess.TimeoutExpired:
        broken.kill()
        code = None

    broken.stdin.close()
    Expect("server answers and ends on a bad header: " + label, reply == b"E 11\nbad request" and code == 2)

# The file name reaches clang-format as it is.
odd_name = "a b'$HOME.cpp"
environment, log = FakeEnvironment()

r = subprocess.run(
    [CODEFORMAT, "--stdin", "--no-config", "--passes=", FAKE_OPTION, "--assume-filename=" + odd_name],
    input=src,
    capture_output=True,
    env=environment,
)

Expect(
    "a name with a space, a quote and a dollar arrives unchanged",
    r.returncode == 0 and [run["args"] for run in FakeRuns(log)] == [["--assume-filename=" + odd_name]],
)

missing = str(pathlib.Path(NEUTRAL) / "missing.cpp")
Expect("--report fails on a file it cannot read", Run(["--report", "--no-config", missing]).returncode == 2)

for value in ("abc:", "5:2", "0:3", "1:99999999999", "3", "1:2x"):
    Expect("--lines=" + value + " is refused", Run(["--stdin", "--no-config", "--lines=" + value], src).returncode == 2)

far_down = b"\n" * 30 + TWO_BLOCKS
r = Run(["--stdin", "--no-config", "--lines=1:4294967290"], far_down)
Expect("a range end near the largest line number reaches the end", r.returncode == 0 and r.stdout.count(b"Call\n    (") == 2)

# The .codeformat is the one above the file, wherever codeformat is started.
with tempfile.TemporaryDirectory() as tmp:
    off = pathlib.Path(tmp) / "off"
    on = pathlib.Path(tmp) / "on"

    for folder, passes in ((off, ""), (on, "paren-own-line")):
        folder.mkdir()
        (folder / ".codeformat").write_text(f"passes = {passes}\n", encoding="utf-8")
        (folder / "a.cpp").write_bytes(src)

    def CheckFrom(cwd, *args, stdin=None):
        return subprocess.run([CODEFORMAT, "--check", *map(str, args)], input=stdin, capture_output=True, cwd=cwd)

    Expect("the file's folder switches the pass off from elsewhere", CheckFrom(on, off / "a.cpp").returncode == 0)
    Expect("the file's folder switches the pass on from elsewhere", CheckFrom(off, on / "a.cpp").returncode == 1)
    both = CheckFrom(tmp, off / "a.cpp", on / "a.cpp")
    Expect("one run reads a .codeformat per folder", both.returncode == 1 and both.stdout.decode().splitlines() == [str(on / "a.cpp")])

    Expect(
        "--stdin looks above --assume-filename",
        CheckFrom(on, "--stdin", "--assume-filename=" + str(off / "x.cpp"), stdin=src).returncode == 0
        and CheckFrom(off, "--stdin", "--assume-filename=" + str(on / "x.cpp"), stdin=src).returncode == 1,
    )

# Exclude: files below a listed folder are left untouched (CLI and --server); other files are still formatted.
with tempfile.TemporaryDirectory() as tmp:
    root = pathlib.Path(tmp)
    (root / ".codeformat").write_text('Exclude: [ "ThirdParty", "Golden" ]\nParenOwnLine: Calls\n', encoding="utf-8")

    for folder in ("ThirdParty/lib", "Source/ThirdParty", "Source/Render"):
        (root / folder).mkdir(parents=True)

    targets = [root / "ThirdParty/lib/a.cpp", root / "Source/ThirdParty/b.cpp", root / "Source/Render/c.cpp"]

    for t in targets:
        t.write_bytes(src)

    r = Run(["--check", *map(str, targets)])

    Expect(
        "Exclude skips ThirdParty files and still checks the others",
        r.returncode == 1 and r.stdout.decode().splitlines() == [str(targets[2])],
    )

    r = Run(["-i", *map(str, targets)])

    Expect(
        "-i leaves excluded files untouched",
        r.returncode == 0 and targets[0].read_bytes() == src and targets[1].read_bytes() == src and targets[2].read_bytes() != src,
    )

    Expect("--stdin honours Exclude", Run(["--stdin", "--assume-filename=" + str(targets[0])], src).stdout == src)
    server = subprocess.Popen([CODEFORMAT, "--server"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, cwd=root)
    answers = []

    for target in (targets[0], targets[2]):
        name = str(target).encode()
        server.stdin.write(b"F %d %d 0 0\n" % (len(name), len(src)) + name + src)
        server.stdin.flush()
        header = server.stdout.readline().split()
        answers.append((header[2], server.stdout.read(int(header[1]))))

    server.stdin.close()
    server.wait(timeout=10)
    Expect("--server returns an excluded file unchanged", answers[0] == (b"0", src) and answers[1][0] == b"1")

# The blank-line keys of the standard: switched on from .codeformat; blank-between-declarations only touches headers.
BLANK_KEYS = "BlankAfterFileHeader: true\nBlankBetweenMetaProperties: true\nBlankBetweenDeclarations: true\nBlankBeforeFinalReturn: true\n"

blank_src = (
    b"// File.h\n#pragma once\nvoid A();\nvoid B();\nstruct S\n{\n    META_PROPERTY(skip)\n    int m_A;\n"
    b"    META_PROPERTY(skip)\n    int m_B;\n};\nint F(int x)\n{\n    x += 1;\n    return x;\n}\n"
)

with tempfile.TemporaryDirectory() as folder:
    root = pathlib.Path(folder)
    (root / ".codeformat").write_text("Version: 1\n" + BLANK_KEYS, encoding="utf-8")
    header = root / "File.h"
    source = root / "File.cpp"
    header.write_bytes(blank_src)
    source.write_bytes(blank_src)
    formatted_header = subprocess.run([CODEFORMAT, str(header)], capture_output=True, cwd=folder).stdout
    formatted_source = subprocess.run([CODEFORMAT, str(source)], capture_output=True, cwd=folder).stdout
    Expect("blank keys: a blank line follows the header comment", b"// File.h\n\n#pragma once" in formatted_header)
    Expect("blank keys: two declarations in a header are separated", b"void A();\n\nvoid B();" in formatted_header)
    Expect("blank keys: two declarations in a source file stay together", b"void A();\nvoid B();" in formatted_source)

    Expect(
        "blank keys: reflected members and the final return are separated",
        b"int m_A;\n\n    META_PROPERTY(skip)\n    int m_B;" in formatted_header and b"x += 1;\n\n    return x;" in formatted_header,
    )

    twice = subprocess.run(
        [CODEFORMAT, "--stdin", "--assume-filename=" + str(header)], input=formatted_header, capture_output=True, cwd=folder
    ).stdout
    Expect("blank keys: a second run changes nothing", twice == formatted_header)

# BlankBeforeBlocks: a control statement after a statement gets a blank line; else-if and do-while stay.
with tempfile.TemporaryDirectory() as folder:
    (pathlib.Path(folder) / ".codeformat").write_text("Version: 1\nBlankBeforeBlocks: true\n", encoding="utf-8")
    blocks_src = (
        b"void F(int x)\n{\n    x += 1;\n    if (x)\n    {\n    }\n    else if (x)\n    {\n    }\n    do\n    {\n    } while (x);\n}\n"
    )
    blocks_file = pathlib.Path(folder) / "Blocks.cpp"
    blocks_file.write_bytes(blocks_src)
    blocks_out = subprocess.run([CODEFORMAT, str(blocks_file)], capture_output=True, cwd=folder).stdout
    Expect("BlankBeforeBlocks: a blank line above the if", b"x += 1;\n\n    if (x)" in blocks_out)
    Expect("BlankBeforeBlocks: else if and do-while untouched", b"}\n    else if (x)" in blocks_out and b"} while (x);" in blocks_out)
    blocks_twice = subprocess.run(
        [CODEFORMAT, "--stdin", "--assume-filename=" + str(blocks_file)], input=blocks_out, capture_output=True, cwd=folder
    ).stdout
    Expect("BlankBeforeBlocks: a second run changes nothing", blocks_twice == blocks_out)

    # A comment between `while` and `(` or between `)` and `;` must not hide a braceless do-while tail from the pass.
    tail_src = (
        b"void G(int k)\n{\n    do\n        x();\n    while /*c*/ (k) /*c*/ ;\n"
        b"    do\n        y();\n    while (k) // trailing\n        ;\n}\n"
    )

    tail_file = pathlib.Path(folder) / "Tail.cpp"
    tail_file.write_bytes(tail_src)
    tail_out = subprocess.run([CODEFORMAT, str(tail_file)], capture_output=True, cwd=folder).stdout

    Expect(
        "BlankBeforeBlocks: a do-while tail with comments gets no blank line above its while",
        b"x();\n\n" not in tail_out and b"y();\n\n" not in tail_out and b"x();" in tail_out,
    )

    tail_twice = subprocess.run(
        [CODEFORMAT, "--stdin", "--assume-filename=" + str(tail_file)], input=tail_out, capture_output=True, cwd=folder
    ).stdout
    Expect("BlankBeforeBlocks: do-while tail with comments, a second run changes nothing", tail_twice == tail_out)

# A loop with an empty body and the tail of a do loop both end in `while (x) ;`: only the loop gets a blank line above it.
for ending in (b"\n", b"\r\n"):
    independent = b"void F()\n{\n    foo();\n    while /*c*/ (x) /*c*/ ;\n}\n".replace(b"\n", ending)
    result = Run(["--stdin", "--passes=blank-before-blocks"], independent)
    expected = independent.replace(b"foo();" + ending, b"foo();" + ending + ending)
    Expect("empty while gets a blank line for " + repr(ending), result.returncode == 0 and result.stdout == expected)

    for body in (b";", b"foo();", b"if (x) foo(); else bar();", b"while (x);", b"do foo(); while (y);"):
        tail = b"void F()\n{\n    do " + body + b" /*body*/\n    while /*c*/ (x) /*c*/ ;\n}\n"
        tail = tail.replace(b"\n", ending)
        result = Run(["--stdin", "--passes=blank-before-blocks"], tail)
        Expect("do tail stays attached for " + repr(body) + repr(ending), result.returncode == 0 and result.stdout == tail)

# blank-line-groups inserts its blank line at line 3, outside both requested ranges; blank-before-blocks inserts at line 4.
range_source = b"void F() { foo(\n    x\n);\nif (x) {}\n}\n"
range_expected = range_source.replace(b");\nif", b");\n\nif")

for passes in ("blank-before-blocks", "blank-line-groups,blank-before-blocks"):
    result = Run(["--stdin", "--passes=" + passes, "--lines=1:1", "--lines=4:4"], range_source)
    Expect("disjoint ranges retain the required insertion with " + passes, result.returncode == 0 and result.stdout == range_expected)

result = Run(["--stdin", "--passes=blank-line-groups,blank-before-blocks"], range_source)
Expect("whole-file duplicate insertions coalesce", result.returncode == 0 and result.stdout == range_expected)

sys.exit(1 if failures else 0)
