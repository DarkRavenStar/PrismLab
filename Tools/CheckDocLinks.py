#!/usr/bin/env python3
# Tools/CheckDocLinks.py
"""CheckDocLinks.py - checks that the links of every Markdown file under Docs/ and of README.md and the code point at each other.

WHAT IT CHECKS
    1. Every relative Markdown link in the checked files resolves to an existing file.
    2. A link ending in #L<first>[-L<last>] names lines that exist in the target file.
    3. When the link names one identifier, that identifier occurs within SYMBOL_WINDOW_LINES lines of code after the first
       linked line (a comment block that leads the definition does not count: a range may start on it). The link names an
       identifier when its text is a code span of one (for example [`HandlePool`](../../Source/Core/HandlePool.h#L32)), a plain
       CamelCase, snake_case or A::B name (for example [RebuildTopologicalOrder](../../Source/Graph/Graph.cpp#L905-L972)), or
       a source file name that follows a code span and an opening bracket (for example `CanReach` ([Graph.cpp](...#L843-L875))).
       This catches a page whose line numbers drifted after the code moved.
    4. A link to a Markdown file with a #heading fragment names a heading that exists there.
    5. Every `// Guide: Docs/Learn/<file>.md` comment in Source/ and Tools/ names a guide that exists.
    6. Every guide under Docs/Learn (except README.md) is named by at least one such comment.
    7. Every guide has a Mermaid block, balanced code fences and a "Without the VS Code extension" section.

USAGE (exit code 0 = all good, 1 = at least one problem, 2 = bad arguments)
    python -I Tools/CheckDocLinks.py                  # every .md under Docs/, README.md, and the code comments
    python -I Tools/CheckDocLinks.py Docs/Learn/02-MetagenAndReflection.md  # only these Markdown files (the code-comment checks still run)
    python -I Tools/CheckDocLinks.py --no-comments    # skip checks 5 and 6

HOW TO MAKE YOUR OWN
    A new guide is a file in Docs/Learn that follows the pattern of Docs/Learn/README.md: problem, small example, a Mermaid
    diagram, then the real code with links. Add `// Guide: Docs/Learn/<file>.md` to the main header of the subsystem and
    run this script.
"""

import argparse
import os
import re
import sys
import tempfile
import urllib.parse
from pathlib import Path

REPOSITORY_ROOT = Path(__file__).resolve().parent.parent
DOCS_FOLDER = REPOSITORY_ROOT / "Docs"
GUIDE_FOLDER = DOCS_FOLDER / "Learn"
ROOT_MARKDOWN_FILES = ("README.md",)
CODE_FOLDERS = ("Source", "Tools")
CODE_SUFFIXES = {".h", ".hpp", ".cpp", ".hlsl"}
SYMBOL_WINDOW_LINES = 6  # the linked identifier must appear this many lines after the first linked line, at most
SKIPPED_FOLDER_NAMES = {"build", "Build", "thirdparty", "ThirdParty", "node_modules", ".git"}
REQUIRED_SECTION = "without the vs code extension"

LINK_PATTERN = re.compile(r"\[([^\]]*)\]\(([^)\s]+)\)")
LINE_FRAGMENT_PATTERN = re.compile(r"^L(\d+)(?:-L(\d+))?$")
NAME_PATTERN = re.compile(r"^([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)(?:\(\))?$")
NAME_BEFORE_LINK_PATTERN = re.compile(r"`([A-Za-z_][\w:]*)(?:\(\))?`\s*\($")
SOURCE_FILE_NAME_PATTERN = re.compile(r"\.(?:h|hpp|cpp|hlsl|hlsli|py)$")
COMMENT_PREFIXES = ("//", "/*", "*")
GUIDE_COMMENT_PATTERN = re.compile(r"^\s*//\s*Guide:\s*(Docs/Learn/[\w.-]+\.md)\s*$")
HEADING_PATTERN = re.compile(r"^(#{1,6})\s+(.*?)\s*#*\s*$")


def heading_slug(text):
    """The anchor GitHub makes for a heading: lower case, punctuation dropped, spaces to hyphens."""
    text = re.sub(r"`", "", text.strip().lower())
    text = re.sub(r"[^\w\- ]", "", text)
    return text.replace(" ", "-")


def read_lines(path):
    return path.read_text(encoding="utf-8").splitlines()


def default_markdown_files(root):
    """Every Markdown file under root/Docs and the root-level ones (README.md), in a fixed order."""
    files = sorted((root / "Docs").rglob("*.md"))
    files.extend(root / name for name in ROOT_MARKDOWN_FILES if (root / name).exists())
    return files


def linked_symbol(line, match):
    """The identifier a link names, or None: a code span of one name, a plain CamelCase / snake_case / A::B name, or a source file
    name right after "`Name` (". Plain words such as "Renderer" name a topic, not a line, and are not checked."""
    text = match.group(1).strip()
    core = text.strip("`")
    name = NAME_PATTERN.match(core)
    if name:
        symbol = name.group(1).split("::")[-1]
        is_code_span = text.startswith("`") and text.endswith("`")
        is_code_name = any(character.isupper() for character in symbol[1:]) or "_" in symbol or "::" in core
        if is_code_span or is_code_name:
            return symbol
    before = NAME_BEFORE_LINK_PATTERN.search(line[: match.start()])
    if before and SOURCE_FILE_NAME_PATTERN.search(core):
        return before.group(1).split("::")[-1]
    return None


def symbol_window(target_lines, first):
    """The text a linked name must be in: from the first linked line (1-based) to SYMBOL_WINDOW_LINES lines after the first line
    that is not blank or comment, so a range may start on the comment block that leads a definition."""
    index = first - 1
    while index < len(target_lines) and (target_lines[index].strip() == "" or target_lines[index].strip().startswith(COMMENT_PREFIXES)):
        index += 1
    return "\n".join(target_lines[first - 1 : index + SYMBOL_WINDOW_LINES])


def collect_headings(path):
    slugs = set()
    seen = {}  # GitHub numbers a repeated heading: heading, heading-1, heading-2
    in_fence = False
    for line in read_lines(path):
        if line.startswith("```"):
            in_fence = not in_fence
        if in_fence:
            continue
        match = HEADING_PATTERN.match(line)
        if match:
            slug = heading_slug(match.group(2))
            count = seen.get(slug, 0)
            unique = slug if count == 0 else f"{slug}-{count}"
            while unique in slugs:  # "## Part 1" already took part-1: the next repeat of "Part" goes on to part-2, as on GitHub
                count += 1
                unique = f"{slug}-{count}"
            slugs.add(unique)
            seen[slug] = count + 1
    return slugs


def check_markdown(path, problems, heading_cache=None):
    lines = read_lines(path)
    in_fence = False
    fence_count = 0
    has_mermaid = False
    has_required_section = False
    for number, line in enumerate(lines, start=1):
        if line.startswith("```"):
            fence_count += 1
            in_fence = not in_fence
            if in_fence and line.strip() == "```mermaid":
                has_mermaid = True
            continue
        heading = HEADING_PATTERN.match(line) if not in_fence else None
        if heading and heading.group(2).strip().lower() == REQUIRED_SECTION:
            has_required_section = True
        if in_fence:
            continue
        for match in LINK_PATTERN.finditer(line):
            check_link(path, number, linked_symbol(line, match), match.group(2), problems, heading_cache)
    if fence_count % 2 != 0:
        problems.append(f"{path}: a code fence is never closed")
    if path.parent == GUIDE_FOLDER and path.name != "README.md":
        if not has_mermaid:
            problems.append(f"{path}: no ```mermaid block")
        if not has_required_section:
            problems.append(f'{path}: no "Without the VS Code extension" section')


def check_link(source, line_number, symbol, target, problems, heading_cache=None):
    """One link; `symbol` is the identifier it names (linked_symbol) or None."""
    if re.match(r"^[A-Za-z][A-Za-z0-9+.-]*:", target):  # http:, https:, mailto:
        return
    shown = source.relative_to(REPOSITORY_ROOT) if source.is_relative_to(REPOSITORY_ROOT) else source
    where = f"{shown}:{line_number}"
    path_part, _, fragment = target.partition("#")
    path_part = urllib.parse.unquote(path_part)  # %20 is a space in the file name
    destination = source if path_part == "" else (source.parent / path_part).resolve()
    if not destination.exists():
        problems.append(f"{where}: link target does not exist: {target}")
        return
    if destination.is_dir() or not fragment:
        return
    line_match = LINE_FRAGMENT_PATTERN.match(fragment)
    if line_match:
        first = int(line_match.group(1))
        last = int(line_match.group(2) or first)
        target_lines = read_lines(destination)
        if first < 1 or last < first or last > len(target_lines):
            problems.append(f"{where}: lines {first}-{last} do not exist in {path_part} ({len(target_lines)} lines)")
            return
        if symbol:
            # Counted from the first linked line: a wide #L1-L500 range must not accept the symbol anywhere inside it.
            if not re.search(r"\b" + re.escape(symbol) + r"\b", symbol_window(target_lines, first)):
                problems.append(f"{where}: `{symbol}` is not at {path_part}#L{first} (the code moved?)")
        return
    if destination.suffix == ".md":
        if heading_cache is None:
            heading_cache = {}
        if destination not in heading_cache:
            heading_cache[destination] = collect_headings(destination)
        headings = heading_cache[destination]
        if heading_slug(fragment) not in headings and fragment not in headings:
            problems.append(f"{where}: no heading #{fragment} in {path_part or source.name}")


def code_files():
    for folder in CODE_FOLDERS:
        for directory, dirs, files in os.walk(REPOSITORY_ROOT / folder):
            dirs[:] = [name for name in dirs if name not in SKIPPED_FOLDER_NAMES and not name.lower().startswith("build")]
            for name in files:
                if Path(name).suffix in CODE_SUFFIXES:
                    yield Path(directory) / name


def check_comments(guides, problems):
    named = set()
    for path in code_files():
        try:
            lines = read_lines(path)[:40]  # the comment sits in the file header
        except (OSError, UnicodeDecodeError):
            continue
        for number, line in enumerate(lines, start=1):
            match = GUIDE_COMMENT_PATTERN.match(line)
            if match:
                guide = REPOSITORY_ROOT / match.group(1)
                named.add(guide.name)
                if not guide.exists():
                    problems.append(f"{path.relative_to(REPOSITORY_ROOT)}:{number}: guide does not exist: {match.group(1)}")
    for guide in guides:
        if guide.parent == GUIDE_FOLDER and guide.name != "README.md" and guide.name not in named:
            problems.append(f"{guide.relative_to(REPOSITORY_ROOT)}: no code header says `// Guide: Docs/Learn/{guide.name}`")


# The names the selftest page links to a stale line (the code of the fake tree defines each one far below the linked line).
EXPECTED_STALE_ANCHORS = ["stale_code_span", "StalePlainName", "StaleAfterSpan"]


def selftest_anchors(root):
    """A fake tree with Docs/Modules/M.md: links that are right (on the definition, on its leading comment block, a topic word)
    and links on the same names that are stale. Returns (the names reported, the default file set relative to root)."""
    (root / "Source").mkdir()
    code = ["// header"] * 3 + ["", "// A comment block", "// that leads the definition", "// and goes on", ""]
    code += ["void RightName();"] + ["void filler();"] * 11  # RightName is at line 9
    code += ["void stale_code_span();", "void StalePlainName();", "void StaleAfterSpan();"]  # 21, 22, 23: out of the window
    (root / "Source" / "A.cpp").write_text("\n".join(code) + "\n", encoding="utf-8")
    (root / "Docs" / "Modules").mkdir(parents=True)
    (root / "Docs" / "Learn").mkdir()
    (root / "Docs" / "Learn" / "G.md").write_text("# G\n", encoding="utf-8")
    (root / "README.md").write_text("# R\n", encoding="utf-8")
    page = root / "Docs" / "Modules" / "M.md"
    page.write_text(
        "[`RightName`](../../Source/A.cpp#L9) [RightName](../../Source/A.cpp#L5-L9) `RightName` ([A.cpp](../../Source/A.cpp#L5))\n"
        "[Source](../../Source/A.cpp#L1) [`stale_code_span`](../../Source/A.cpp#L1)\n"
        "[StalePlainName](../../Source/A.cpp#L1-L20)\n"
        "`StaleAfterSpan` ([A.cpp](../../Source/A.cpp#L1))\n",
        encoding="utf-8",
    )
    found = []
    check_markdown(page, found)
    names = [re.search(r"`(\w+)` is not at", problem).group(1) for problem in found if "is not at" in problem]
    default_names = [path.relative_to(root).as_posix() for path in default_markdown_files(root)]
    return names, default_names


def selftest():
    """The judgements of this script on a temporary guide: no repository file is read. Returns the exit code."""
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "with space.md").write_text("# Title\n\n## Part\n\n## Part\n", encoding="utf-8")
        headings = collect_headings(root / "with space.md")
        guide = root / "guide.md"
        guide.write_text("x", encoding="utf-8")
        problems = []
        for target in ("with%20space.md", "with%20space.md#part-1", "with%20space.md#part-2", "missing%20file.md"):
            check_link(guide, 1, "t", target, problems)
        cache = {}
        cached_problems = []
        check_link(guide, 1, None, "with%20space.md#part-1", cached_problems, cache)
        (root / "with space.md").write_text("# Changed\n", encoding="utf-8")
        check_link(guide, 2, None, "with%20space.md#part-1", cached_problems, cache)
        (root / "numbered.md").write_text("## Part\n\n## Part\n\n## Part 1\n\n## Part\n", encoding="utf-8")
        numbered = collect_headings(root / "numbered.md")
        anchor_problems, default_names = selftest_anchors(root)
    failures = []
    if cached_problems or len(cache) != 1:
        failures.append(f"heading links reuse the cached target: {cached_problems}")
    if numbered != {"part", "part-1", "part-1-1", "part-2"}:
        failures.append(f"a repeat never reuses a slug that a heading already has: {sorted(numbered)}")
    if headings != {"title", "part", "part-1"}:
        failures.append(f"a repeated heading is numbered like GitHub does: {sorted(headings)}")
    if anchor_problems != EXPECTED_STALE_ANCHORS:
        failures.append(f"a stale anchor in Docs/Modules is reported, a right one is not: {anchor_problems}")
    if default_names != ["Docs/Learn/G.md", "Docs/Modules/M.md", "README.md"]:
        failures.append(f"the default file set is every .md under Docs/ and README.md: {default_names}")
    if len(problems) != 2 or "part-2" not in problems[0] or "missing%20file.md" not in problems[1]:
        failures.append(f"a %20 link resolves, a repeated heading has -1, anything else is reported: {problems}")
    for failure in failures:
        print("selftest failed:", failure)
    print("check_doc_links selftest: " + ("failed" if failures else "ok"))
    return 1 if failures else 0


def main():
    if "--selftest" in sys.argv[1:]:
        return selftest()
    parser = argparse.ArgumentParser(description="Checks the links of the Markdown pages and the Guide comments in the code.")
    parser.add_argument("files", nargs="*", help="Markdown files to check (default: every .md under Docs/ and README.md)")
    parser.add_argument("--no-comments", action="store_true", help="skip the checks of the `// Guide:` comments")
    arguments = parser.parse_args()

    if arguments.files:
        markdown_files = [Path(name).resolve() for name in arguments.files]
    else:
        markdown_files = default_markdown_files(REPOSITORY_ROOT)
    if not markdown_files:
        print("no Markdown files found under Docs/", file=sys.stderr)
        return 2

    problems = []
    heading_cache = {}
    for path in markdown_files:
        if not path.exists():
            print(f"missing file: {path}", file=sys.stderr)
            return 2
        check_markdown(path, problems, heading_cache)
    if not arguments.no_comments:
        check_comments(sorted(GUIDE_FOLDER.glob("*.md")), problems)

    for problem in problems:
        print(problem)
    print(f"check_doc_links: {len(markdown_files)} files, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
