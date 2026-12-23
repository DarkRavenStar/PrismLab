# Tools/TestCompileShaders.py
"""Tests of the DXC lookup of Tools/CompileShaders.py, with stand-ins for dxc in throwaway folders.

Usage: python -I Tools/TestCompileShaders.py
No DXC needed: a stand-in is a script that writes its output file, or refuses SPIR-V like the dxc of the Windows SDK."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True

COMPILE_SHADERS = Path(__file__).resolve().with_name("CompileShaders.py")
RUN_SECONDS = 120
SHADER_TEXT = "// shader: PSMain ps\nfloat4 PSMain() : SV_Target0 { return 1.0; }\n"
# The body of a stand-in: `-Fo <file>` names the output; the Windows SDK's dxc is built without SPIR-V.
STAND_IN = """import sys
arguments = sys.argv[1:]
if {refuses_spirv} and "-spirv" in arguments:
    sys.exit("dxc failed : SPIR-V CodeGen not available. Please recompile with -DENABLE_SPIRV_CODEGEN=ON.")
if "-Fo" in arguments:
    open(arguments[arguments.index("-Fo") + 1], "w").close()
"""


class FindDXC(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.addCleanup(folder.cleanup)
        self.base = Path(folder.name)
        self.shaders = self.base / "shaders"
        self.shaders.mkdir()
        (self.shaders / "Test.hlsl").write_text(SHADER_TEXT, encoding="utf-8")
        self.output = self.base / "output"

    def MakeDXC(self, folder_name, refuses_spirv):
        """A folder with a program named dxc, to be put on PATH."""
        folder = self.base / folder_name
        folder.mkdir()
        (folder / "dxil.dll").touch()  # found beside dxc, so DXIL counts as signed
        script = folder / "stand_in.py"
        script.write_text(STAND_IN.format(refuses_spirv=refuses_spirv), encoding="utf-8")
        if os.name == "nt":
            (folder / "dxc.bat").write_text(f'@"{sys.executable}" -I "{script}" %*\n', encoding="utf-8")
        else:
            program = folder / "dxc"
            program.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{script}" "$@"\n', encoding="utf-8")
            program.chmod(0o755)
        return folder

    def Run(self, path_folder, *arguments):
        environment = {name: value for name, value in os.environ.items() if name.upper() not in ("VULKAN_SDK", "PRISMLAB_DXC")}
        environment["PATH"] = str(path_folder)
        command = [sys.executable, "-I", str(COMPILE_SHADERS), *arguments]
        return subprocess.run(command, env=environment, capture_output=True, text=True, timeout=RUN_SECONDS)

    def test_a_dxc_on_path_without_spirv_counts_as_missing(self):
        folder = self.MakeDXC("windows_sdk", refuses_spirv=True)
        checked = self.Run(folder, "--check-dxc")
        self.assertEqual(checked.returncode, 2, checked.stdout + checked.stderr)
        built = self.Run(folder, str(self.shaders), str(self.output), "--allow-missing")
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        self.assertIn("SKIP compile_shaders", built.stdout)

    def test_a_dxc_on_path_with_spirv_builds_the_shaders(self):
        folder = self.MakeDXC("full", refuses_spirv=False)
        built = self.Run(folder, str(self.shaders), str(self.output))
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        self.assertTrue((self.output / "Test.PSMain.spv").is_file(), built.stdout)


if __name__ == "__main__":
    unittest.main()
