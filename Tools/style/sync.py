"""Copy Tools/style/.clang-format and Tools/style/.codeformat to the repository root (their only copies). Usage: python -I sync.py"""
import pathlib
import shutil

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SYNCED_FILES = (".clang-format", ".codeformat")

for name in SYNCED_FILES:
    destination = ROOT / name
    shutil.copyfile(HERE / name, destination)
    print("wrote", destination)
