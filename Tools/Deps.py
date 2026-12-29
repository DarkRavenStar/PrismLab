# Tools/Deps.py
# Third-party submodules driven by Deps.tsv: init, status, link (CMakeUserPresets.json), bump, pin.
"""Usage: python -I Tools/Deps.py init|status|link|pin|bump [name ...]

Deps.tsv columns: name, path, url, commit, licence.
  url        canonical URL written to .gitmodules (what other people clone from)
  commit     exact pinned commit

Optional local reference clones (used instead of the network; objects are copied in: init dissociates, so
moving the reference later does not break the submodule) are not committed. They come from, in order:
  environment variable PRISMLAB_REF_<NAME>   for example PRISMLAB_REF_SDL
  the untracked file Deps.local.tsv          lines "name<TAB>folder"
With no reference, init clones from the url.

init    initialize registered submodules, use local references when available, check out the pin. A copy of the sources without
        git data (a ZIP download) has no submodules: there each dependency is cloned into its folder
status  one line per dependency: present, at the pin, dirty
link    write an uncommitted CMakeUserPresets.json that sets PRISMLAB_DEP_<NAME>_DIR to the reference clones (junction mode)
bump    move the pin to the reference clone's HEAD and check it out
pin     record the current submodule HEAD of the named dependencies in Deps.tsv
"""

import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEPS_TSV = ROOT / "Deps.tsv"
LOCAL_TSV = next(
    (p for p in (ROOT / "Deps.local.tsv", ROOT / "deps.local.tsv") if p.exists()), ROOT / "Deps.local.tsv"
)  # untracked: local reference clones; the old lower-case name still counts on a case-sensitive disk
TAB = chr(9)
NEWLINE = chr(10)
# The local reference clones are file:// sources; newer git blocks them for submodules unless allowed per command.
GIT = ["git", "-c", "protocol.file.allow=always"]


def local_references():
    found = {}

    if LOCAL_TSV.exists():
        for line in LOCAL_TSV.read_text(encoding="utf-8").splitlines():
            if line.strip() and not line.startswith("#"):
                name, folder = line.split(TAB)
                found[name] = folder

    return found


def load_dependencies():
    local = local_references()
    rows = []

    for line in DEPS_TSV.read_text(encoding="utf-8").splitlines()[1:]:
        if line.strip():
            name, path, url, commit, licence = line.split(TAB)
            reference = os.environ.get(f"PRISMLAB_REF_{name.upper()}") or local.get(name, "")
            rows.append(dict(name=name, path=path, url=url, reference=reference, commit=commit, licence=licence))

    return rows


def git(*args, cwd=ROOT, check=True):
    result = subprocess.run([*GIT, *args], cwd=cwd, capture_output=True, text=True, encoding="utf-8")

    if check and result.returncode != 0:
        sys.exit(f"git {' '.join(args)} failed in {cwd}:\n{result.stderr.strip()}")

    return result.stdout.strip()


def registered(dep):
    modules = ROOT / ".gitmodules"

    return modules.exists() and f"path = {dep['path']}" in modules.read_text(encoding="utf-8")


def submodule_head(dep):
    folder = ROOT / dep["path"]

    if not (folder / ".git").exists():
        return None

    return git("rev-parse", "HEAD", cwd=folder, check=False) or None


def fetch_missing(dep, *options):
    """Fill the folder of a dependency that is not there yet. `options` go to git (--reference and its folder)."""

    if (ROOT / ".git").exists():
        git("submodule", "update", "--init", *options, dep["path"])
    else:  # a ZIP download: git knows no submodule here
        git("clone", "-q", "--no-checkout", *options, dep["reference"] or dep["url"], str(ROOT / dep["path"]))
        git("checkout", "-q", dep["commit"], cwd=ROOT / dep["path"])


def dissociate(dep):
    """Copy borrowed objects into the submodule and drop the alternates link.

    `--reference` makes git read objects from the reference clone; if that clone moves or is cleaned, the submodule
    breaks. After dissociating, the submodule stands alone (cost: its own copy of the objects).
    """

    folder = ROOT / dep["path"]
    gitdir = Path(git("rev-parse", "--absolute-git-dir", cwd=folder))
    alternates = gitdir / "objects" / "info" / "alternates"

    if alternates.exists():
        git("repack", "-a", "-d", cwd=folder)
        alternates.unlink()


def init(deps):
    for dep in deps:
        folder = ROOT / dep["path"]

        if not registered(dep):
            sys.exit(f"{dep['name']}: submodule is not registered in .gitmodules")

        if not dep["reference"]:
            # no local clone: the canonical url (network)
            if not (folder / ".git").exists():
                fetch_missing(dep)

            if submodule_head(dep) != dep["commit"]:
                git("fetch", "-q", cwd=folder)
                git("checkout", "-q", dep["commit"], cwd=folder)

            print(f"{dep['name']}: {dep['path']} at {submodule_head(dep)[:12]} (from {dep['url']})")
            continue

        # local override: never touch the network, clone/fetch from the reference
        if (ROOT / ".git").exists():
            git("config", f"submodule.{dep['path']}.url", dep["reference"])

        if not (folder / ".git").exists():
            fetch_missing(dep, "--reference", dep["reference"])

        if submodule_head(dep) != dep["commit"]:
            git("fetch", "-q", dep["reference"], cwd=folder)  # newer commits of the reference (the submodule is dissociated)
            git("checkout", "-q", dep["commit"], cwd=folder)

        dissociate(dep)
        print(f"{dep['name']}: {dep['path']} at {submodule_head(dep)[:12]}")


def status(deps):
    bad = 0

    for dep in deps:
        current = submodule_head(dep)

        if current is None:
            state = "MISSING (run init)"
        elif current != dep["commit"]:
            state = f"DIFFERENT {current[:12]} != pin {dep['commit'][:12]}"
        else:
            dirty = git("status", "--porcelain", cwd=ROOT / dep["path"])
            state = "ok (dirty)" if dirty else "ok"

        bad += state.startswith(("MISSING", "DIFFERENT"))
        print(f"{dep['name']:8} {dep['commit'][:12]} {dep['licence']:5} {state}")

    return 1 if bad else 0


def linked_preset(section, name):
    """The build or test preset that `link` writes for the configure preset `name`."""

    preset = {"name": name, "configurePreset": name}

    if section == "testPresets":
        preset["output"] = {"outputOnFailure": True}

    if name not in ("window-local", "linux-gcc-local"):  # multi-config trees need a configuration
        preset["configuration"] = "Debug"

    return preset


def written_by_link(text):
    """True when `text` is a preset file that `link` wrote and nobody added to: every configure preset is "<base>-local",
    inheriting <base>, and sets nothing but PRISMLAB_DEP_* cache variables, and there is no other section or preset."""

    try:
        document = json.loads(text)
        presets = document["configurePresets"]
        names = {preset["name"] for preset in presets}

        return (
            bool(presets)
            and set(document) <= {"version", "configurePresets", "buildPresets", "testPresets"}
            and all(
                set(preset) == {"name", "inherits", "cacheVariables"}
                and preset["name"] == f"{preset['inherits']}-local"
                and all(name.startswith("PRISMLAB_DEP_") for name in preset["cacheVariables"])
                for preset in presets
            )
            and all(
                preset == linked_preset(section, preset["name"]) and preset["name"] in names
                for section in ("buildPresets", "testPresets")
                for preset in document.get(section, [])
            )
        )
    except (ValueError, KeyError, TypeError):
        return False


def link(deps):
    target = ROOT / "CMakeUserPresets.json"

    # The same file holds a user's own settings (tool folders copied from CMakeUserPresets.example.json): never overwrite those.
    if target.exists() and not written_by_link(target.read_text(encoding="utf-8")):
        sys.exit("Deps.py link: CMakeUserPresets.json holds your own settings; move it aside first")

    variables = {f"PRISMLAB_DEP_{d['name'].upper()}_DIR": d["reference"] for d in deps if d["reference"]}

    if not variables:
        sys.exit("Deps.py link: no reference clones known; set PRISMLAB_REF_<NAME> or list them in Deps.local.tsv")

    presets = {"version": 6, "configurePresets": [], "buildPresets": [], "testPresets": []}

    for base in ("window", "msvc", "clang-cl", "linux-gcc"):
        name = f"{base}-local"
        presets["configurePresets"].append({"name": name, "inherits": base, "cacheVariables": variables})

        for section in ("buildPresets", "testPresets"):
            presets[section].append(linked_preset(section, name))

    target.write_text(json.dumps(presets, indent=4) + "\n", encoding="utf-8")
    print("wrote CMakeUserPresets.json (uncommitted): presets window-local, msvc-local, clang-cl-local, linux-gcc-local")


def pin(deps):
    lines = DEPS_TSV.read_text(encoding="utf-8").splitlines()

    for dep in deps:
        current = submodule_head(dep)

        if current:
            lines = [line.replace(dep["commit"], current) if line.startswith(dep["name"] + "\t") else line for line in lines]

    DEPS_TSV.write_text("\n".join(lines) + "\n", encoding="utf-8", newline=NEWLINE)


def bump(deps):
    """Move the pin of the named dependencies to the HEAD of their reference clone, then check it out."""

    lines = DEPS_TSV.read_text(encoding="utf-8").splitlines()

    for dep in deps:
        if not dep["reference"]:
            sys.exit(
                f"Deps.py bump: no reference clone for {dep['name']}; set PRISMLAB_REF_{dep['name'].upper()} or list it in Deps.local.tsv"
            )

        newest = git("rev-parse", "HEAD", cwd=Path(dep["reference"]))
        lines = [line.replace(dep["commit"], newest) if line.startswith(dep["name"] + TAB) else line for line in lines]

    DEPS_TSV.write_text(NEWLINE.join(lines) + NEWLINE, encoding="utf-8", newline=NEWLINE)
    names = [d["name"] for d in deps]
    init([d for d in load_dependencies() if d["name"] in names])


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ("init", "status", "link", "pin", "bump"):
        sys.exit(__doc__)

    known = load_dependencies()
    names = [d["name"] for d in known]
    unknown = [name for name in sys.argv[2:] if name not in names]

    if unknown:
        sys.exit(f"Deps.py: unknown dependency {', '.join(unknown)}; known: {', '.join(names)}")

    deps = [d for d in known if len(sys.argv) < 3 or d["name"] in sys.argv[2:]]
    result = {"init": init, "status": status, "link": link, "pin": pin, "bump": bump}[sys.argv[1]](deps)
    sys.exit(result or 0)


if __name__ == "__main__":
    main()
