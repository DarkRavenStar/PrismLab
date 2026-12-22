# Tools/CheckThirdPartyPatches.py
"""Every local change to a vendored library is kept as a patch file, and each patch is applied in the tree.

Usage: python -I Tools/CheckThirdPartyPatches.py [--selftest]
The patches live in ThirdParty/patches/<library>/NNNN-<what>.patch; <library> is a folder of ThirdParty/. A patch describes the change
from the library's upstream text to ours, so a patch is applied when `git apply --reverse --check` accepts it against the tree: it
would remove exactly the lines we added. After an update of a library from upstream the patches are applied again (see
ThirdParty/patches/README.md) and this check says which ones did not take.
--selftest first runs the check on small fixtures (an applied patch, a patch that is not applied, a patch for a folder that does
not exist) and requires each verdict, then checks the real tree.
Why: a local change that lives only in the vendored file is lost by the next update without a trace.
Exit code: 0 clean, 1 a patch that is not applied, a patch without its library folder, or a failed self-test.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
THIRD_PARTY = Path("ThirdParty")
PATCHES = THIRD_PARTY / "patches"
GIT_TIMEOUT_SECONDS = 60


def patch_files(root):
    """(library folder name, patch path) for every patch below ThirdParty/patches/, sorted."""
    folder = root / PATCHES
    if not folder.is_dir():
        return []
    return sorted((patch.parent.name, patch) for patch in folder.glob("*/*.patch"))


def is_applied(root, patch):
    """True when the patch is already in the tree: `git apply --reverse --check` accepts it (it is read from `root`, with
    paths relative to `root`, whether or not `root` is a git repository)."""
    result = subprocess.run(
        ["git", "apply", "--reverse", "--check", str(patch)],
        cwd=root,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=GIT_TIMEOUT_SECONDS,
    )
    return result.returncode == 0, result.stderr.strip()


def problems(root):
    """One line per patch that is not applied or has no library folder next to it."""
    found = []
    for library, patch in patch_files(root):
        name = patch.relative_to(root).as_posix()
        if not (root / THIRD_PARTY / library).is_dir():
            found.append(f"{name}: there is no ThirdParty/{library} folder")
            continue
        applied, why = is_applied(root, patch)
        if not applied:
            found.append(f"{name}: not applied ({why.splitlines()[0] if why else 'git apply refused it'})")
    return found


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.encode("utf-8"))


PATCH_TEXT = "--- a/ThirdParty/lib/file.c\n+++ b/ThirdParty/lib/file.c\n@@ -1,3 +1,3 @@\n one\n-two\n+TWO\n three\n"


def selftest():
    failures = 0
    cases = (
        ("an applied patch is accepted", "one\nTWO\nthree\n", "lib", 0),
        ("a patch that is not applied is reported", "one\ntwo\nthree\n", "lib", 1),
        ("a patch without its library folder is reported", "one\nTWO\nthree\n", "other", 1),
    )
    for name, file_text, library_folder, expected in cases:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            write(root / THIRD_PARTY / library_folder / "file.c", file_text)
            write(root / PATCHES / "lib" / "0001-change.patch", PATCH_TEXT)
            count = len(problems(root))
            if count != expected:
                print(f"selftest failed: {name}: {count} problem(s), expected {expected}")
                failures += 1
    return failures


def main(arguments):
    failures = selftest() if "--selftest" in arguments else 0
    found = problems(ROOT)
    patches = patch_files(ROOT)
    if found:
        print("check_third_party_patches: FAIL:\n  " + "\n  ".join(found))
    else:
        print(f"check_third_party_patches: ok, {len(patches)} patch file(s), each applied in the tree")
    return 1 if failures or found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
