# Tools/CheckCommentIdentifiers.py
"""Comment lint: a member name written in a header comment must exist in the code.

Usage: python -I Tools/CheckCommentIdentifiers.py [--selftest]
Takes every `m_Name` word from the `//` comment lines of the headers under Source/ and reports the ones that
appear nowhere outside comments in any source, header, shader, .meta or .py file of the repository (renamed or removed
fields that the usage blocks at the top of headers still name). Exit code: 0 clean, 1 a reported word or a failed self-test.
--selftest first runs the checker on a fixture that holds one stale name and requires it to be reported, then checks the tree.
"""

import os
import re
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HEADER_FOLDERS = ("Source",)
CODE_SUFFIXES = {".h", ".hpp", ".inl", ".cpp", ".hlsl", ".hlsli", ".meta", ".py"}
SKIPPED_PARTS = {"ThirdParty", "thirdparty", ".git", ".tooling", "build", "Build"}
MEMBER_WORD = re.compile(r"\bm_[A-Z]\w*")
LINE_COMMENT = re.compile(r"//.*$")
# Words a comment may use as a placeholder, or that name a member of a type outside the repository.
ALLOWED = {"m_Name", "m_Foo", "m_Bar", "m_Value"}


def source_files(root):
    paths = []
    for folder, dirs, files in os.walk(root):
        dirs[:] = [name for name in dirs if name not in SKIPPED_PARTS and (Path(folder) != root or not name.lower().startswith("build"))]
        paths.extend(Path(folder) / name for name in files if Path(name).suffix in CODE_SUFFIXES)
    yield from sorted(paths)


def split_code_and_comment(line):
    match = LINE_COMMENT.search(line)
    if not match or '"' in line[: match.start()] and line[: match.start()].count('"') % 2:
        return line, ""  # a // inside a string literal is code
    return line[: match.start()], match.group(0)


def check_tree(root):
    code_words = set()
    comments = []  # (path, line number, word)
    for path in source_files(root):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        is_header = path.suffix in (".h", ".hpp") and path.relative_to(root).parts[0] in HEADER_FOLDERS
        for number, line in enumerate(text.splitlines(), 1):
            code, comment = split_code_and_comment(line)
            code_words.update(MEMBER_WORD.findall(code))
            if path.suffix in (".meta", ".py"):
                code_words.update(MEMBER_WORD.findall(comment))
            if is_header and comment:
                comments += [(path, number, word) for word in MEMBER_WORD.findall(comment)]
    return [
        f"{path.relative_to(root).as_posix()}:{number}: {word} is named in a comment and appears in no code"
        for path, number, word in comments
        if word not in code_words and word not in ALLOWED
    ]


def selftest():
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "Source").mkdir()
        (root / "Source" / "A.h").write_text("struct A { int m_Real; };\n// usage: a.m_Real = a.m_Gone;\n", encoding="utf-8")
        found = check_tree(root)
        if len(found) != 1 or "m_Gone" not in found[0]:
            print("selftest failed: the stale name was not reported alone:", found)
            return 1
    return 0


def main():
    failures = selftest() if "--selftest" in sys.argv else 0
    problems = check_tree(ROOT)
    for problem in problems:
        print("stale comment name:", problem)
    if not problems and not failures:
        print("comment identifiers ok")
    return 1 if failures or problems else 0


if __name__ == "__main__":
    sys.exit(main())
