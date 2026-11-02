"""Copy tools/style/.clang-format to the roots of engine and prismlab (their only owned file there). Usage: python -I sync.py"""
import pathlib
import shutil

HERE = pathlib.Path(__file__).resolve().parent
for repo in ("engine", "prismlab"):
    dst = HERE.parents[1] / repo / ".clang-format"
    shutil.copyfile(HERE / ".clang-format", dst)
    print("wrote", dst)
