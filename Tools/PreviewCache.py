# Tools/PreviewCache.py
# Generate and package the desktop-compiled material preview shaders.
import os
import shutil
import subprocess
from pathlib import Path


def generate(shaders, destination, executable=None):
    shaders = Path(shaders).resolve()
    if not any(shaders.glob("*.spv")):
        raise SystemExit(f"no compiled shaders in {shaders}")
    name = "prismlab_preview_cache.exe" if os.name == "nt" else "prismlab_preview_cache"
    if executable:
        tool = Path(executable).resolve()
    else:
        candidates = [shaders.parent / name, shaders.parent.parent / name]
        candidates += list(shaders.parent.rglob(name))
        tool = next((path for path in candidates if path.is_file()), None)
    if not tool or not tool.is_file():
        raise SystemExit("desktop prismlab_preview_cache not found; pass --preview-cache-tool")
    destination = Path(destination).resolve()
    if destination == shaders or destination in shaders.parents or destination in tool.parents:  # it is emptied below
        raise SystemExit(f"{destination} holds the shaders or the cache tool: pass a folder of its own")
    shutil.rmtree(destination, ignore_errors=True)
    destination.mkdir(parents=True)
    subprocess.run([str(tool), str(destination)], check=True, stdin=subprocess.DEVNULL)
    if not any(destination.glob("*.bin")):
        raise SystemExit("preview shader cache is empty")
