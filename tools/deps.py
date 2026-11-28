# tools/deps.py
# Third-party submodules driven by deps.tsv: init (no network), status, link (CMakeUserPresets.json), pin.
"""Usage: python -I tools/deps.py init|status|link|pin|bump [name ...]

deps.tsv columns: name, path, url, commit, licence.
  url        canonical URL written to .gitmodules (what other people clone from)
  commit     exact pinned commit

This machine's local reference clones (used instead of the network; objects are copied in: init dissociates, so
moving the reference later does not break the submodule) are not committed. They come from, in order:
  environment variable PRISMLAB_REF_<NAME>   for example PRISMLAB_REF_SDL
  the untracked file deps.local.tsv          lines "name<TAB>folder"
With no reference, init clones from the url.

init    register missing submodules from the local reference clone, point the local config at it, check out the pin
status  one line per dependency: present, at the pin, dirty
link    write an uncommitted CMakeUserPresets.json that sets PRISMLAB_DEP_<NAME>_DIR to the reference clones (junction mode)
bump    move the pin to the reference clone's HEAD and check it out
pin     record the current submodule HEAD of the named dependencies in deps.tsv
"""
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEPS_TSV = ROOT / "deps.tsv"
LOCAL_TSV = ROOT / "deps.local.tsv"  # untracked: local reference clones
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
    return modules.exists() and f'path = {dep["path"]}' in modules.read_text(encoding="utf-8")


def submodule_head(dep):
    folder = ROOT / dep["path"]
    if not (folder / ".git").exists():
        return None
    return git("rev-parse", "HEAD", cwd=folder, check=False) or None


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
        if not dep["reference"]:
            # no local clone: the canonical url (network)
            if not registered(dep):
                git("submodule", "add", "--force", dep["url"], dep["path"])
            if not (folder / ".git").exists():
                git("submodule", "update", "--init", dep["path"])
            if submodule_head(dep) != dep["commit"]:
                git("fetch", "-q", cwd=folder)
                git("checkout", "-q", dep["commit"], cwd=folder)
            print(f'{dep["name"]}: {dep["path"]} at {submodule_head(dep)[:12]} (from {dep["url"]})')
            continue
        if not registered(dep):
            # add from the local clone (absolute path), then rewrite .gitmodules to the canonical url
            git("submodule", "add", "--force", "--reference", dep["reference"], dep["reference"], dep["path"])
            git("config", "-f", ".gitmodules", f'submodule.{dep["path"]}.url', dep["url"])
        # local override: never touch the network, clone/fetch from the reference
        git("config", f'submodule.{dep["path"]}.url', dep["reference"])
        if not (folder / ".git").exists():
            git("submodule", "update", "--init", "--reference", dep["reference"], dep["path"])
        if submodule_head(dep) != dep["commit"]:
            git("fetch", "-q", dep["reference"], cwd=folder)  # newer commits of the reference (the submodule is dissociated)
            git("checkout", "-q", dep["commit"], cwd=folder)
        dissociate(dep)
        git("add", ".gitmodules", dep["path"])
        print(f'{dep["name"]}: {dep["path"]} at {submodule_head(dep)[:12]}')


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
        print(f'{dep["name"]:8} {dep["commit"][:12]} {dep["licence"]:5} {state}')
    return 1 if bad else 0


def written_by_link(text):
    """True when `text` is a preset file that `link` wrote and nobody added to: every configure preset is "<base>-local",
    inheriting <base>, and sets nothing but PRISMLAB_DEP_* cache variables, and there is no other section or preset."""
    try:
        document = json.loads(text)
        presets = document["configurePresets"]
        names = {preset["name"] for preset in presets}
        return (bool(presets) and set(document) <= {"version", "configurePresets", "buildPresets", "testPresets"}
                and all(set(preset) == {"name", "inherits", "cacheVariables"} and preset["name"] == f'{preset["inherits"]}-local'
                        and all(name.startswith("PRISMLAB_DEP_") for name in preset["cacheVariables"]) for preset in presets)
                and all(preset["name"] in names for section in ("buildPresets", "testPresets") for preset in document.get(section, [])))
    except (ValueError, KeyError, TypeError):
        return False


def link(deps):
    target = ROOT / "CMakeUserPresets.json"
    # The same file holds a user's own settings (tool folders copied from CMakeUserPresets.example.json): never overwrite those.
    if target.exists() and not written_by_link(target.read_text(encoding="utf-8")):
        sys.exit("deps.py link: CMakeUserPresets.json holds your own settings; move it aside first")
    variables = {f'PRISMLAB_DEP_{d["name"].upper()}_DIR': d["reference"] for d in deps if d["reference"]}
    if not variables:
        sys.exit("deps.py link: no reference clones known; set PRISMLAB_REF_<NAME> or list them in deps.local.tsv")
    presets = {"version": 6, "configurePresets": [], "buildPresets": [], "testPresets": []}
    for base in ("window", "msvc", "clang-cl", "linux-gcc"):
        name = f"{base}-local"
        presets["configurePresets"].append({"name": name, "inherits": base, "cacheVariables": variables})
        build = {"name": name, "configurePreset": name}
        test = {"name": name, "configurePreset": name, "output": {"outputOnFailure": True}}
        if base != "window" and base != "linux-gcc":  # multi-config trees need a configuration
            build["configuration"] = test["configuration"] = "Debug"
        presets["buildPresets"].append(build)
        presets["testPresets"].append(test)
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
            sys.exit(f'deps.py bump: no reference clone for {dep["name"]}; set PRISMLAB_REF_{dep["name"].upper()} or list it in deps.local.tsv')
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
        sys.exit(f"deps.py: unknown dependency {', '.join(unknown)}; known: {', '.join(names)}")
    deps = [d for d in known if len(sys.argv) < 3 or d["name"] in sys.argv[2:]]
    result = {"init": init, "status": status, "link": link, "pin": pin, "bump": bump}[sys.argv[1]](deps)
    sys.exit(result or 0)


if __name__ == "__main__":
    main()
