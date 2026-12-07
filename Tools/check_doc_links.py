#!/usr/bin/env python3
"""check_doc_links.py - checks that the links of the learning guides (Docs/Learn) and the code point at each other.

WHAT IT CHECKS
    1. Every relative Markdown link in the checked files resolves to an existing file.
    2. A link ending in #L<first>[-L<last>] names lines that exist in the target file.
    3. When the link text is a code span of one identifier (for example [`HandlePool`](../../Engine/Core/HandlePool.h#L32)),
       that identifier occurs within SYMBOL_WINDOW_LINES lines after the first linked line.
       This catches a guide whose line numbers drifted after the code moved.
    4. A link to a Markdown file with a #heading fragment names a heading that exists there.
    5. Every `// Guide: Docs/Learn/<file>.md` comment in Engine/, Source/ and Tools/ names a guide that exists.
    6. Every guide under Docs/Learn (except README.md) is named by at least one such comment.
    7. Every guide has a Mermaid block, balanced code fences and a "Without the VS Code extension" section.

USAGE (exit code 0 = all good, 1 = at least one problem, 2 = bad arguments)
    python -I Tools/check_doc_links.py                  # Docs/Learn/*.md, Docs/WALKTHROUGH.md when present, and the code comments
    python -I Tools/check_doc_links.py Docs/Learn/03-metagen-and-reflection.md  # only these Markdown files (the code-comment checks still run)
    python -I Tools/check_doc_links.py --no-comments    # skip checks 5 and 6

HOW TO MAKE YOUR OWN
    A new guide is a file in Docs/Learn that follows the pattern of Docs/Learn/README.md: problem, small example, a Mermaid
    diagram, then the real code with links. Add `// Guide: Docs/Learn/<file>.md` to the main header of the subsystem and
    run this script.
"""

import argparse
import re
import sys
from pathlib import Path

REPOSITORY_ROOT = Path(__file__).resolve().parent.parent
GUIDE_FOLDER = REPOSITORY_ROOT / "Docs" / "Learn"
WALKTHROUGH_FILE = REPOSITORY_ROOT / "Docs" / "WALKTHROUGH.md"
CODE_FOLDERS = ("Engine", "Source", "Tools")
CODE_SUFFIXES = {".h", ".hpp", ".cpp", ".hlsl"}
SYMBOL_WINDOW_LINES = 6  # the linked identifier must appear this many lines after the first linked line, at most
SKIPPED_FOLDER_NAMES = {"build", "thirdparty", "ThirdParty", "node_modules", ".git"}
REQUIRED_SECTION = "without the vs code extension"

LINK_PATTERN = re.compile(r"\[([^\]]*)\]\(([^)\s]+)\)")
LINE_FRAGMENT_PATTERN = re.compile(r"^L(\d+)(?:-L(\d+))?$")
IDENTIFIER_PATTERN = re.compile(r"^`([A-Za-z_][\w:]*)(?:\(\))?`$")
GUIDE_COMMENT_PATTERN = re.compile(r"^\s*//\s*Guide:\s*(Docs/Learn/[\w.-]+\.md)\s*$")
HEADING_PATTERN = re.compile(r"^(#{1,6})\s+(.*?)\s*#*\s*$")


def heading_slug(text):
    """The anchor GitHub makes for a heading: lower case, punctuation dropped, spaces to hyphens."""
    text = re.sub(r"`", "", text.strip().lower())
    text = re.sub(r"[^\w\- ]", "", text)
    return text.replace(" ", "-")


def read_lines(path):
    return path.read_text(encoding="utf-8").splitlines()


def collect_headings(path):
    slugs = set()
    in_fence = False
    for line in read_lines(path):
        if line.startswith("```"):
            in_fence = not in_fence
        if in_fence:
            continue
        match = HEADING_PATTERN.match(line)
        if match:
            slugs.add(heading_slug(match.group(2)))
    return slugs


def check_markdown(path, problems):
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
            check_link(path, number, match.group(1), match.group(2), problems)
    if fence_count % 2 != 0:
        problems.append(f"{path}: a code fence is never closed")
    if path.parent == GUIDE_FOLDER and path.name != "README.md":
        if not has_mermaid:
            problems.append(f"{path}: no ```mermaid block")
        if not has_required_section:
            problems.append(f'{path}: no "Without the VS Code extension" section')


def check_link(source, line_number, text, target, problems):
    if re.match(r"^[A-Za-z][A-Za-z0-9+.-]*:", target):  # http:, https:, mailto:
        return
    where = f"{source.relative_to(REPOSITORY_ROOT)}:{line_number}"
    path_part, _, fragment = target.partition("#")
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
        symbol_match = IDENTIFIER_PATTERN.match(text.strip())
        if symbol_match:
            symbol = symbol_match.group(1).split("::")[-1]
            # Counted from the first linked line: a wide #L1-L500 range must not accept the symbol anywhere inside it.
            window = "\n".join(target_lines[first - 1 : first + SYMBOL_WINDOW_LINES])
            if not re.search(r"\b" + re.escape(symbol) + r"\b", window):
                problems.append(f"{where}: `{symbol}` is not at {path_part}#L{first} (the code moved?)")
        return
    if destination.suffix == ".md" and heading_slug(fragment) not in collect_headings(destination):
        if fragment not in collect_headings(destination):
            problems.append(f"{where}: no heading #{fragment} in {path_part or source.name}")


def code_files():
    for folder in CODE_FOLDERS:
        for path in (REPOSITORY_ROOT / folder).rglob("*"):
            if path.suffix in CODE_SUFFIXES and not (SKIPPED_FOLDER_NAMES & set(path.relative_to(REPOSITORY_ROOT).parts)):
                yield path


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


def main():
    parser = argparse.ArgumentParser(description="Checks the links of the learning guides and the Guide comments in the code.")
    parser.add_argument("files", nargs="*", help="Markdown files to check (default: Docs/Learn/*.md and Docs/WALKTHROUGH.md)")
    parser.add_argument("--no-comments", action="store_true", help="skip the checks of the `// Guide:` comments")
    arguments = parser.parse_args()

    if arguments.files:
        markdown_files = [Path(name).resolve() for name in arguments.files]
    else:
        markdown_files = sorted(GUIDE_FOLDER.glob("*.md"))
        if WALKTHROUGH_FILE.exists():
            markdown_files.append(WALKTHROUGH_FILE)
    if not markdown_files:
        print("no guides found under Docs/Learn", file=sys.stderr)
        return 2

    problems = []
    for path in markdown_files:
        if not path.exists():
            print(f"missing file: {path}", file=sys.stderr)
            return 2
        check_markdown(path, problems)
    if not arguments.no_comments:
        check_comments(sorted(GUIDE_FOLDER.glob("*.md")), problems)

    for problem in problems:
        print(problem)
    print(f"check_doc_links: {len(markdown_files)} files, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
