# Tools/CheckNotices.py
"""Every folder of ThirdParty/ has a row in Docs/THIRD_PARTY_NOTICES.md: no borrowed library without its licence entry.

Usage: python -I Tools/CheckNotices.py [--selftest]
A folder counts as listed when the notices file names `ThirdParty/<folder>` (a longer path such as `ThirdParty/vulkan/include`
counts too). A loose file next to the folders (imgui_user_config.h) is ours, not a library, and is not checked. The folders come
from git (`git ls-tree`, so a build folder or an untracked scratch folder never counts); without git the check reads the disk.
--selftest first runs the check on fixtures with a missing row and requires it to be reported (a checker that finds nothing is
not a checker), then checks the real tree.
Why: design rule (borrowed libraries): the licence list cannot silently fall behind.
Exit code: 0 clean, 1 a folder without a row or a failed self-test.
"""

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
THIRD_PARTY = "ThirdParty"
NOTICES = Path("Docs") / "THIRD_PARTY_NOTICES.md"
GIT_TIMEOUT_SECONDS = 60


def library_folders(root):
    """The folder names directly below ThirdParty/ (the ones in git's index, so a folder added but not yet committed counts; else the
    ones on disk), sorted."""
    result = subprocess.run(
        ["git", "ls-files", "--stage", f"{THIRD_PARTY}/"],
        cwd=root,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=GIT_TIMEOUT_SECONDS,
    )
    if result.returncode == 0 and result.stdout.strip():
        folders = set()
        for line in result.stdout.splitlines():
            mode = line.split(" ", 1)[0]
            path = line.split("\t", 1)[1]
            parts = path.split("/")
            if len(parts) >= 3 or mode == "160000":  # a file inside a folder, or a submodule (a folder entry)
                folders.add(parts[1])
        return sorted(folders)
    return sorted(entry.name for entry in (root / THIRD_PARTY).iterdir() if entry.is_dir())


def unlisted(folders, notices_text):
    """The folders that no `ThirdParty/<folder>` mention of the notices text covers (HTML comments do not count)."""
    notices_text = re.sub(r"<!--.*?-->", "", notices_text, flags=re.DOTALL)
    return [folder for folder in folders if not re.search(re.escape(f"{THIRD_PARTY}/{folder}") + r"(?![\w.-])", notices_text)]


def selftest():
    failures = 0
    cases = (
        ("every folder listed", ["a", "b"], "| A | `ThirdParty/a` |\n| B | `ThirdParty/b/include` |", []),
        ("a folder without a row", ["a", "b"], "| A | `ThirdParty/a` |", ["b"]),
        ("a commented-out row does not count", ["a"], "<!-- | A | `ThirdParty/a` | -->", ["a"]),
        ("a longer folder name does not cover a shorter one", ["stb"], "| x | `ThirdParty/stb_truetype` |", ["stb"]),
    )
    for name, folders, text, expected in cases:
        found = unlisted(folders, text)
        if found != expected:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1
    return failures


def main(arguments):
    failures = selftest() if "--selftest" in arguments else 0
    folders = library_folders(ROOT)
    missing = unlisted(folders, (ROOT / NOTICES).read_text(encoding="utf-8"))
    if missing:
        print(f"check_notices: FAIL: ThirdParty folders without a row in {NOTICES.as_posix()}: " + ", ".join(missing))
    else:
        print(f"check_notices: ok, {len(folders)} ThirdParty folders, each with a notices row")
    return 1 if failures or missing else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
