"""Copy tools/style/.clang-format to the repository root (its only copy). Usage: python -I sync.py"""
import pathlib
import shutil

HERE = pathlib.Path(__file__).resolve().parent
destination = HERE.parents[1] / ".clang-format"
shutil.copyfile(HERE / ".clang-format", destination)
print("wrote", destination)
