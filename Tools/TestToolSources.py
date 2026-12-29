# Tools/TestToolSources.py
# Tests of the source hash that says whether a program of Tools/Bin fits this checkout: Tools/ToolSources.py and
# Tools/Common/SourceHash.cmake give one value and take or refuse the same programs, whatever the dates of the files are. The
# programs are small scripts here; the lookup of Source/Reflect starts a real one from Tools/Bin in the place of metagen.
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

# Loaded by path, as the tools load each other: isolated mode (python -I) keeps this folder off sys.path.
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

tool_sources = tool_common.load_tool("ToolSources")

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ("Metagen", "CodeFormat", "PrismLabLint")
CMAKE = shutil.which("cmake")
EXE_SUFFIX = ".exe" if os.name == "nt" else ""
OLD_DATE = 315_532_800 + 86_400  # 2 January 1980 in seconds since 1970: what a program from a zip archive can have
NEW_DATE = 4_102_444_800  # 1 January 2100
CMAKE_TIMEOUT_SECONDS = 120

# Prints what CMake makes of a program and of the checkout; the text goes to stderr, as message() writes it.
CMAKE_PROBE = """include("${ROOT}/Tools/Common/SourceHash.cmake")
tool_source_hash(${TOOL} hash)
set(is_current unasked)
if(PROGRAM)
    tool_is_current("${PROGRAM}" ${TOOL} is_current)
endif()
message("probe ${hash} ${is_current}")
"""

# A project of its own around the lookup of Source/Reflect: metagen from Tools/Bin is an imported target, else the stand-in builds.
LOOKUP_PROJECT = """cmake_minimum_required(VERSION 3.25)
project(lookup LANGUAGES NONE)
include(Source/Reflect/Cmake/MetagenTool.cmake)
get_target_property(is_imported Metagen IMPORTED)
message(STATUS "probe ${is_imported}")
"""


def copy_checkout(folder):
    """The files the hash is made of and the lookup, in a folder of their own that a test may change."""

    for path in [ROOT / tool_sources.SOURCE_LIST, *(Path(file) for tool in TOOLS for file in tool_sources.source_files(tool))]:
        target = Path(folder) / path.relative_to(ROOT)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, target)

    shutil.copytree(ROOT / "Source" / "Reflect" / "Cmake", Path(folder) / "Source" / "Reflect" / "Cmake")


def current_tool():
    """A tool other than metagen whose program in Tools/Bin fits this checkout, or None. Tools/Check.py has run the lint before,
    so there is one."""

    programs = ((tool, ROOT / "Tools" / "Bin" / f"{tool}{EXE_SUFFIX}") for tool in TOOLS if tool != "Metagen")

    return next((tool for tool, program in programs if tool_sources.is_tool_current(program, tool)), None)


def write_program(folder, text, code=0):
    """A program that prints `text` for every command line: a script the system starts directly."""

    program = Path(folder) / ("tool.cmd" if os.name == "nt" else "tool")
    lines = ["@echo off", f"echo {text}", f"exit /b {code}"] if os.name == "nt" else ["#!/bin/sh", f"echo {text}", f"exit {code}"]
    program.write_text("\n".join(lines) + "\n", encoding="utf-8")
    program.chmod(0o755)

    return program


def set_dates(folder, date):
    for path in Path(folder).rglob("*"):
        if path.is_file():
            os.utime(path, (date, date))


def run_cmake(*arguments, cwd=None):
    result = subprocess.run([CMAKE, *map(str, arguments)], cwd=cwd, capture_output=True, text=True, timeout=CMAKE_TIMEOUT_SECONDS)

    return result.returncode, result.stdout + result.stderr


class CheckoutTest(unittest.TestCase):
    def setUp(self):
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.root = Path(holder.name) / "checkout with a space"
        copy_checkout(self.root)

    def ask_cmake(self, tool, program=""):
        """(hash, is_current) as Tools/Common/SourceHash.cmake of the copied checkout sees them."""

        script = self.root / "Probe.cmake"
        script.write_text(CMAKE_PROBE, encoding="utf-8")
        code, out = run_cmake(f"-DROOT={self.root.as_posix()}", f"-DTOOL={tool}", f"-DPROGRAM={program}", "-P", script)
        self.assertEqual(code, 0, out)

        return tuple(next(line for line in out.splitlines() if line.startswith("probe ")).split()[1:])

    def expect_current(self, program, expected, tool="Metagen"):
        self.assertEqual(tool_sources.is_tool_current(program, tool, self.root), expected)

        if CMAKE:
            self.assertEqual(self.ask_cmake(tool, program.as_posix())[1], "ON" if expected else "OFF")


class SourceHashTest(CheckoutTest):
    def test_every_tool_has_sources_and_its_own_hash(self):
        hashes = {tool_sources.source_hash(tool, self.root) for tool in TOOLS}
        self.assertEqual(len(hashes), len(TOOLS))
        self.assertNotIn(tool_sources.UNKNOWN_HASH, hashes)

    @unittest.skipUnless(CMAKE, "cmake is not on PATH")
    def test_cmake_and_python_give_one_value(self):
        for tool in TOOLS:
            self.assertEqual(self.ask_cmake(tool)[0], tool_sources.source_hash(tool, self.root), tool)

    def test_line_endings_do_not_count(self):
        values = []

        for ending in (b"\n", b"\r\n"):
            for tool in TOOLS:
                for path in tool_sources.source_files(tool, self.root):
                    Path(path).write_bytes(Path(path).read_bytes().replace(b"\r\n", b"\n").replace(b"\n", ending))

            values.append([tool_sources.source_hash(tool, self.root) for tool in TOOLS])

            if CMAKE:
                values.append([self.ask_cmake(tool)[0] for tool in TOOLS])

        for value in values:
            self.assertEqual(value, values[0])

    def test_a_changed_added_or_renamed_source_counts(self):
        source = self.root / "Tools" / "Metagen" / "Src" / "Main.cpp"
        seen = [tool_sources.source_hash("Metagen", self.root)]
        source.write_bytes(source.read_bytes() + b" ")
        seen.append(tool_sources.source_hash("Metagen", self.root))
        source.with_name("New.cpp").write_bytes(b"")
        seen.append(tool_sources.source_hash("Metagen", self.root))
        source.with_name("New.cpp").rename(source.with_name("Other.cpp"))
        seen.append(tool_sources.source_hash("Metagen", self.root))
        self.assertEqual(len(set(seen)), len(seen))


class ProgramTest(CheckoutTest):
    def test_dates_do_not_count(self):
        program = write_program(self.root, tool_sources.source_hash("Metagen", self.root))

        for source_date, program_date in ((NEW_DATE, OLD_DATE), (OLD_DATE, NEW_DATE), (OLD_DATE, OLD_DATE)):
            set_dates(self.root, source_date)
            os.utime(program, (program_date, program_date))
            self.expect_current(program, True)

    def test_a_program_of_other_sources_is_refused(self):
        program = write_program(self.root, tool_sources.source_hash("Metagen", self.root))
        source = self.root / "Tools" / "Metagen" / "Src" / "Main.cpp"
        source.write_bytes(source.read_bytes() + b" ")
        os.utime(source, (OLD_DATE, OLD_DATE))
        self.expect_current(program, False)

    def test_a_program_without_the_option_is_refused(self):
        self.expect_current(write_program(self.root, "unknown argument --source-hash", code=2), False)
        self.expect_current(write_program(self.root, tool_sources.source_hash("Metagen", self.root), code=1), False)
        self.expect_current(write_program(self.root, "Metagen 1.8.0"), False)

    def test_a_missing_or_broken_program_is_refused(self):
        self.expect_current(self.root / "missing", False)
        broken = self.root / f"broken{EXE_SUFFIX}"
        broken.write_bytes(b"")
        self.expect_current(broken, False)

    @unittest.skipUnless(CMAKE, "cmake is not on PATH")
    def test_a_release_build_publishes_and_a_blocked_copy_is_no_error(self):
        program = write_program(self.root, "new")
        folder = self.root / "Tools" / "Bin"
        target = folder / program.name

        def publish(configuration):
            script = self.root / "Tools" / "Common" / "PublishTool.cmake"

            return run_cmake(f"-DPROGRAM={program.as_posix()}", f"-DFOLDER={folder.as_posix()}", f"-DCONFIG={configuration}", "-P", script)

        self.assertEqual(publish("Debug")[0], 0)
        self.assertFalse(target.exists())
        self.assertEqual(publish("Release")[0], 0)
        self.assertEqual(target.read_bytes(), program.read_bytes())
        target.unlink()
        (target / "inside").mkdir(parents=True)  # a folder in the place of the program cannot be replaced by a file
        code, out = publish("Release")
        self.assertEqual(code, 0, out)
        self.assertIn("was not replaced", out)
        self.assertFalse(tool_sources.publish_tool(program, target))

    def test_outside_the_repository_nothing_fits(self):
        shutil.rmtree(self.root / "Tools" / "Metagen" / "Src")
        self.assertEqual(tool_sources.source_hash("Metagen", self.root), tool_sources.UNKNOWN_HASH)
        self.expect_current(write_program(self.root, tool_sources.UNKNOWN_HASH), False)


@unittest.skipUnless(CMAKE, "cmake is not on PATH")
class MetagenLookupTest(CheckoutTest):
    """The configure of Source/Reflect in a checkout whose files are all newer than the program in Tools/Bin. The program is any
    current tool: the copied lookup asks for its sources in the place of those of metagen."""

    def setUp(self):
        super().setUp()
        tool = current_tool()

        if tool is None:
            self.skipTest("Tools/Bin holds no program of this checkout")

        self.source = Path(tool_sources.source_files(tool, self.root)[0])
        lookup = self.root / "Source" / "Reflect" / "Cmake" / "MetagenTool.cmake"
        text = lookup.read_text(encoding="utf-8")
        self.assertEqual(text.count('" Metagen metagenIsCurrent)'), 2)
        lookup.write_text(text.replace('" Metagen metagenIsCurrent)', f'" {tool} metagenIsCurrent)'), encoding="utf-8")
        self.program = self.root / "Tools" / "Bin" / f"Metagen{EXE_SUFFIX}"
        self.program.parent.mkdir(exist_ok=True)
        shutil.copy(ROOT / "Tools" / "Bin" / f"{tool}{EXE_SUFFIX}", self.program)
        os.utime(self.program, (OLD_DATE, OLD_DATE))
        self.copy = self.root / "Build" / "Tools" / "Metagen" / "Imported" / self.program.name
        (self.root / "CMakeLists.txt").write_text(LOOKUP_PROJECT, encoding="utf-8")
        # what the build of metagen is without a compiler; the stand-in has other sources, so this change does not count
        own_project = self.root / "Tools" / "Metagen" / "CMakeLists.txt"
        own_project.write_text("add_custom_target(Metagen)\n", encoding="utf-8")

    def configure(self, *options):
        code, out = run_cmake("-S", self.root, "-B", self.root / "Build", "-DENGINE_BUILD_TESTS=OFF", *options)
        self.assertEqual(code, 0, out)

        return out

    def is_program_used(self, *options):
        return "-- probe TRUE" in self.configure(*options)

    def test_an_unpacked_program_is_used(self):
        self.assertTrue(self.is_program_used())
        self.assertEqual(self.copy.read_bytes(), self.program.read_bytes())

    def test_a_replaced_program_gets_a_new_date(self):
        # The generated code is made again when the copy is newer than it, whatever the date of the unpacked program is.
        self.assertTrue(self.is_program_used())
        os.utime(self.copy, (OLD_DATE, OLD_DATE))
        self.assertTrue(self.is_program_used())
        self.assertEqual(self.copy.stat().st_mtime, OLD_DATE)  # the same program: nothing is generated again

        with open(self.program, "ab") as program:
            program.write(b"\n")

        os.utime(self.program, (OLD_DATE, OLD_DATE))
        self.assertTrue(self.is_program_used())
        self.assertGreater(self.copy.stat().st_mtime, OLD_DATE)
        self.assertEqual(self.copy.read_bytes(), self.program.read_bytes())

    def test_a_given_program_is_copied_too(self):
        self.assertTrue(self.is_program_used("-DENGINE_BUILD_TESTS=ON", f"-DMETAGEN_EXECUTABLE={self.program.as_posix()}"))
        self.assertEqual(self.copy.read_bytes(), self.program.read_bytes())

    def test_a_given_program_of_other_sources_is_named(self):
        options = ("-DENGINE_BUILD_TESTS=ON", f"-DMETAGEN_EXECUTABLE={self.program.as_posix()}")
        self.assertNotIn("was not built from the sources", " ".join(self.configure(*options).split()))
        self.source.write_bytes(self.source.read_bytes() + b" ")
        self.assertIn("was not built from the sources", " ".join(self.configure(*options).split()))

    def test_other_sources_are_built(self):
        self.source.write_bytes(self.source.read_bytes() + b" ")
        self.assertFalse(self.is_program_used())

    def test_a_build_with_tests_builds_it(self):
        self.assertFalse(self.is_program_used("-DENGINE_BUILD_TESTS=ON"))

    def test_a_metagen_folder_of_another_place_is_built(self):
        elsewhere = self.root / "Elsewhere"
        elsewhere.mkdir()
        (elsewhere / "CMakeLists.txt").write_text("add_custom_target(Metagen)\n", encoding="utf-8")
        self.assertFalse(self.is_program_used(f"-DENGINE_METAGEN_DIR={elsewhere.as_posix()}"))


if __name__ == "__main__":
    unittest.main()
