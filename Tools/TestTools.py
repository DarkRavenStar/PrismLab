# Tools/TestTools.py
"""Tests of the tools that are too small for a file of their own: the DXC lookup of Tools/CompileShaders.py, the locked submodule
fetch of Tools/ToolCommon.py with Tools/Deps.py init, the report of Tools/StructLayout.py, and Tools/Setup.py.

Usage: python -I Tools/TestTools.py
No DXC, clang or network needed; what each group of tests stands in for them is written above it."""

import argparse
import contextlib
import importlib.util
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True

# Loaded by path, as the tools load each other: isolated mode (python -I) keeps this folder off sys.path.
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)


# ---- shaders --------------------------------------------------------------------------------------------------
# Tools/CompileShaders.py finds DXC, with stand-ins for dxc in throwaway folders: a stand-in is a script that writes its output
# file, or refuses SPIR-V like the dxc of the Windows SDK.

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


# ---- submodules -----------------------------------------------------------------------------------------------
# The locked submodule fetch of Tools/ToolCommon.py and Tools/Deps.py init, on a throwaway repository with one local submodule. No
# network: the submodule is a second local repository (allowed for these git calls only, through the environment).

WAIT_SECONDS = 3  # how long the second fetch is watched while the lock is held
FINISH_SECONDS = 120


def git(*arguments, cwd):
    identity = ["-c", "user.name=test", "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false"]
    subprocess.run(["git", *identity, *arguments], cwd=cwd, check=True, capture_output=True)


class FetchMissingSubmodules(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.addCleanup(self.folder.cleanup)
        base = Path(self.folder.name)
        os.environ.update(GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="protocol.file.allow", GIT_CONFIG_VALUE_0="always")

        dependency = base / "dependency"
        project = base / "project"

        for repository in (dependency, project):
            repository.mkdir()
            git("init", "-q", cwd=repository)

        (dependency / "file.txt").write_text("content\n", encoding="utf-8")
        git("add", "file.txt", cwd=dependency)
        git("commit", "-q", "-m", "dependency", cwd=dependency)
        git("submodule", "add", "-q", dependency.as_uri(), "ThirdParty/dependency", cwd=project)
        git("commit", "-q", "-m", "project", cwd=project)
        self.clone = base / "clone"
        git("clone", "-q", project.as_uri(), str(self.clone), cwd=base)
        self.fetched = self.clone / "ThirdParty" / "dependency" / "file.txt"

    def StartFetch(self):
        code = (
            "import importlib.util, sys\n"
            "spec = importlib.util.spec_from_file_location('ToolCommon', sys.argv[1])\n"
            "module = importlib.util.module_from_spec(spec)\n"
            "spec.loader.exec_module(module)\n"
            "module.fetch_missing_submodules(sys.argv[2])\n"
        )

        command = [sys.executable, "-I", "-c", code, str(Path(__file__).resolve().with_name("ToolCommon.py")), str(self.clone)]

        return subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def test_a_second_fetch_waits_for_the_lock(self):
        with tool_common.exclusive_lock(tool_common.submodule_lock_path(self.clone), "unexpected wait"):
            second = self.StartFetch()
            time.sleep(WAIT_SECONDS)
            self.assertIsNone(second.poll())
            self.assertFalse(self.fetched.exists())

        output = second.communicate(timeout=FINISH_SECONDS)[0]
        self.assertEqual(second.returncode, 0, output)
        self.assertIn("waiting for another task", output)
        self.assertTrue(self.fetched.exists(), output)

    def test_two_fetches_at_once_both_succeed(self):
        runs = [self.StartFetch(), self.StartFetch()]

        for run in runs:
            output = run.communicate(timeout=FINISH_SECONDS)[0]
            self.assertEqual(run.returncode, 0, output)

        self.assertTrue(self.fetched.exists())

    def test_a_folder_without_git_is_left_alone(self):
        tool_common.fetch_missing_submodules(Path(self.folder.name))

    def RunDeps(self, folder, command):
        """Tools/Deps.py `command` of a copy of the sources in `folder`, whose one dependency is the local repository."""

        source = Path(self.folder.name) / "dependency"
        commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=source, check=True, capture_output=True, text=True).stdout.strip()
        row = "\t".join(("dependency", "ThirdParty/dependency", source.as_uri(), commit, "MIT"))
        (folder / "Deps.tsv").write_text(f"name\tpath\turl\tcommit\tlicence\n{row}\n", encoding="utf-8")
        (folder / "Tools").mkdir(exist_ok=True)
        shutil.copy(Path(__file__).resolve().with_name("Deps.py"), folder / "Tools" / "Deps.py")
        script = [sys.executable, "-IB", str(folder / "Tools" / "Deps.py"), command]

        return subprocess.run(script, capture_output=True, text=True, timeout=FINISH_SECONDS)

    def test_deps_link_keeps_the_settings_of_the_user(self):
        presets = self.clone / "CMakeUserPresets.json"

        with mock.patch.dict(os.environ, PRISMLAB_REF_DEPENDENCY=str(Path(self.folder.name) / "dependency")):
            for _ in range(2):  # the second run replaces the file of the first
                completed = self.RunDeps(self.clone, "link")
                self.assertEqual(completed.returncode, 0, completed.stderr)

            document = json.loads(presets.read_text(encoding="utf-8"))
            document["buildPresets"][0]["environment"] = {"MY_FLAG": "1"}
            changed = json.dumps(document)
            presets.write_text(changed, encoding="utf-8")
            completed = self.RunDeps(self.clone, "link")
            self.assertEqual(completed.returncode, 1)
            self.assertIn("holds your own settings", completed.stderr)
            self.assertEqual(presets.read_text(encoding="utf-8"), changed)

    def test_deps_init_fills_a_clone(self):
        completed = self.RunDeps(self.clone, "init")
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertTrue(self.fetched.exists())

    def test_deps_init_fills_a_copy_without_git_data(self):
        archive = Path(self.folder.name) / "zip download"
        (archive / "ThirdParty" / "dependency").mkdir(parents=True)  # GitHub's ZIP holds an empty folder for a submodule
        shutil.copy(self.clone / ".gitmodules", archive / ".gitmodules")
        completed = self.RunDeps(archive, "init")
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertTrue((archive / "ThirdParty" / "dependency" / "file.txt").exists())
        completed = self.RunDeps(archive, "status")
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)


# ---- struct layout --------------------------------------------------------------------------------------------
# Tools/StructLayout.py without clang: the parser and the padding arithmetic run on a canned `-fdump-record-layouts-complete`
# output, the probe reader on canned static_assert diagnostics, and main() with the two clang runs replaced.

struct_layout = tool_common.load_tool("StructLayout")

# What clang 19 prints for the records of this source.
# u8, u32, u64 and f32 are the project's aliases.
# The source also has a use of each record.
#
#   namespace render { struct DrawItem { u64 m_Key; u32 m_InstanceRow; }; struct Gap { char m_A; int m_B; char m_C; };
#     struct Inner { char m_Flag; int m_Value; }; struct Outer { Inner m_Inner; double m_Scale; u32 m_Count; };
#     struct InstanceGPU { f32 m_Row0[4]; f32 m_Row1[4]; f32 m_Row2[4]; u32 m_Material; u32 m_Padding[3]; };
#     struct Tight { u32 m_A; u32 m_B; }; struct Bits { u32 m_Flags; unsigned m_Mode : 3; unsigned m_Other : 5; };
#     struct Handle { u32 m_Index; }; struct Virtual { virtual ~Virtual(); u8 m_Tag; }; struct Empty {};
#     struct WithEmpty : Empty { u32 m_Value; u8 m_Tag; }; union Either { u8 m_Small; u32 m_Large; };
#     struct Mixed { Handle m_Handle; u8 m_Tag; }; }
#   namespace std { template<class A, class B> struct pair { A first; B second; }; }
DUMP = """
*** Dumping AST Record Layout
         0 | struct __NSConstantString_tag
         0 |   const int * isa
         8 |   int flags
        16 |   const char * str
        24 |   long length
           | [sizeof=32, align=8,
           |  nvsize=32, nvalign=8]

*** Dumping AST Record Layout
         0 | struct render::DrawItem
         0 |   u64 m_Key
         8 |   u32 m_InstanceRow
           | [sizeof=16, align=8,
           |  nvsize=16, nvalign=8]

*** Dumping AST Record Layout
         0 | struct render::Gap
         0 |   char m_A
         4 |   int m_B
         8 |   char m_C
           | [sizeof=12, align=4,
           |  nvsize=12, nvalign=4]

*** Dumping AST Record Layout
         0 | struct render::Inner
         0 |   char m_Flag
         4 |   int m_Value
           | [sizeof=8, align=4,
           |  nvsize=8, nvalign=4]

*** Dumping AST Record Layout
         0 | struct render::Outer
         0 |   struct render::Inner m_Inner
         0 |     char m_Flag
         4 |     int m_Value
         8 |   double m_Scale
        16 |   u32 m_Count
           | [sizeof=24, align=8,
           |  nvsize=24, nvalign=8]

*** Dumping AST Record Layout
         0 | struct render::InstanceGPU
         0 |   f32[4] m_Row0
        16 |   f32[4] m_Row1
        32 |   f32[4] m_Row2
        48 |   u32 m_Material
        52 |   u32[3] m_Padding
           | [sizeof=64, align=4,
           |  nvsize=64, nvalign=4]

*** Dumping AST Record Layout
         0 | struct render::Tight
         0 |   u32 m_A
         4 |   u32 m_B
           | [sizeof=8, align=4,
           |  nvsize=8, nvalign=4]

*** Dumping AST Record Layout
         0 | struct render::Bits
         0 |   u32 m_Flags
     4:0-2 |   unsigned int m_Mode
     4:3-7 |   unsigned int m_Other
           | [sizeof=8, align=4,
           |  nvsize=8, nvalign=4]

*** Dumping AST Record Layout
         0 | struct render::Handle
         0 |   u32 m_Index
           | [sizeof=4, align=4,
           |  nvsize=4, nvalign=4]

*** Dumping AST Record Layout
         0 | struct render::Virtual
         0 |   (Virtual vftable pointer)
         8 |   u8 m_Tag
           | [sizeof=16, align=8,
           |  nvsize=16, nvalign=8]

*** Dumping AST Record Layout
         0 | struct render::Empty (empty)
           | [sizeof=1, align=1,
           |  nvsize=0, nvalign=1]

*** Dumping AST Record Layout
         0 | struct render::WithEmpty
         0 |   struct render::Empty (base) (empty)
         0 |   u32 m_Value
         4 |   u8 m_Tag
           | [sizeof=8, align=4,
           |  nvsize=8, nvalign=4]

*** Dumping AST Record Layout
         0 | union render::Either
         0 |   u8 m_Small
         0 |   u32 m_Large
           | [sizeof=4, align=4,
           |  nvsize=4, nvalign=4]

*** Dumping AST Record Layout
         0 | struct render::Mixed
         0 |   struct render::Handle m_Handle
         0 |     u32 m_Index
         4 |   u8 m_Tag
           | [sizeof=8, align=4,
           |  nvsize=8, nvalign=4]

*** Dumping AST Record Layout
         0 | struct std::pair<int, char>
         0 |   int first
         4 |   char second
           | [sizeof=8, align=4,
           |  nvsize=8, nvalign=4]
"""

NESTED_DUMP = """
*** Dumping AST Record Layout
         0 | struct render::Outer
         0 |   int m_Count
           | [sizeof=4, align=4,
           |  nvsize=4, nvalign=4]

*** Dumping AST Record Layout
         0 | struct render::Outer::Inner
         0 |   char m_Flag
         4 |   u32 m_Value
           | [sizeof=8, align=4,
           |  nvsize=8, nvalign=4]
"""

TYPE_SIZES = {("render", "u8"): 1, ("render", "u32"): 4, ("render", "u64"): 8, ("render", "f32"): 4}

EXPECTED = {  # record -> (size, implicit padding, explicit padding)
    "render::DrawItem": (16, 4, 0),  # tail: 8 + 4 bytes of fields in a 16-byte record
    "render::Gap": (12, 6, 0),  # 3 bytes between m_A and m_B, 3 bytes of tail after m_C
    "render::Inner": (8, 3, 0),
    "render::Outer": (24, 4, 0),  # the nested Inner counts as its 8 bytes; its own gap is on its own row
    "render::InstanceGPU": (64, 0, 12),  # m_Padding is spelled out by the author
    "render::Bits": (8, 3, 0),  # two bit-fields in byte 4 cover that byte only
    "render::Virtual": (16, 7, 0),  # the hidden vftable pointer is 8 bytes
    "render::WithEmpty": (8, 3, 0),  # the empty base has no storage
    "render::Mixed": (8, 3, 0),
}


def rows_by_name(**arguments):
    arguments.setdefault("type_sizes", TYPE_SIZES)

    return {row.name: row for row in struct_layout.rows_from_clang_output(DUMP, **arguments)}


class ParseTests(unittest.TestCase):
    def test_records_sizes_alignments_and_direct_members(self):
        records = {record.name: record for record in struct_layout.parse_records(DUMP)}
        draw_item = records["render::DrawItem"]
        self.assertEqual((draw_item.keyword, draw_item.size, draw_item.align), ("struct", 16, 8))
        self.assertEqual([(m.name, m.type, m.offset) for m in draw_item.members], [("m_Key", "u64", 0), ("m_InstanceRow", "u32", 8)])
        self.assertEqual(records["render::Either"].keyword, "union")
        self.assertEqual(records["std::pair<int, char>"].size, 8)

    def test_nested_record_lines_are_not_members_of_the_outer_record(self):
        outer = {record.name: record for record in struct_layout.parse_records(DUMP)}["render::Outer"]
        self.assertEqual([m.name for m in outer.members], ["m_Inner", "m_Scale", "m_Count"])
        self.assertEqual(outer.members[0].type, "struct render::Inner")

    def test_bit_fields_hidden_pointer_and_empty_base(self):
        records = {record.name: record for record in struct_layout.parse_records(DUMP)}
        mode = records["render::Bits"].members[1]
        self.assertEqual((mode.offset, mode.bit_low, mode.bit_high), (4, 0, 2))
        self.assertTrue(records["render::Virtual"].members[0].is_pointer_to_table)
        base = records["render::WithEmpty"].members[0]
        self.assertTrue(base.is_empty)
        self.assertEqual(base.type, "struct render::Empty")

    def test_a_record_without_storage_has_no_row(self):
        names = [record.name for record in struct_layout.parse_records(DUMP)]
        self.assertIn("render::Empty", names)
        self.assertNotIn("render::Empty", rows_by_name(min_percent=-1.0))


class PaddingTests(unittest.TestCase):
    def test_size_and_padding_of_every_record(self):
        rows = rows_by_name()

        for name, (size, implicit, explicit) in EXPECTED.items():
            self.assertEqual((rows[name].size, rows[name].implicit_padding, rows[name].explicit_padding), (size, implicit, explicit), name)

    def test_percent_and_order_worst_first(self):
        rows = struct_layout.rows_from_clang_output(DUMP, TYPE_SIZES)
        self.assertEqual(rows[0].name, "render::Gap")  # 50 percent
        self.assertAlmostEqual(rows[0].percent, 50.0)
        self.assertEqual([row.percent for row in rows], sorted((row.percent for row in rows), reverse=True))
        ties = [row.name for row in rows if row.percent == 37.5]
        self.assertEqual(ties, sorted(ties))  # equal share and equal bytes: by name

    def test_min_percent_filter(self):
        everything = rows_by_name(min_percent=-1.0)
        self.assertIn("render::Tight", everything)  # no padding at all
        self.assertEqual(everything["render::Tight"].padding, 0)
        self.assertEqual(everything["render::Either"].padding, 0)  # a union is as big as its biggest member
        default = rows_by_name()
        self.assertNotIn("render::Tight", default)
        self.assertNotIn("render::Handle", default)
        self.assertIn("render::Outer", default)  # 16.7 percent
        strict = rows_by_name(min_percent=30.0)
        self.assertEqual(
            sorted(strict), ["render::Bits", "render::Gap", "render::Inner", "render::Mixed", "render::Virtual", "render::WithEmpty"]
        )
        self.assertNotIn("render::DrawItem", strict)  # 25 percent is not more than 30
        self.assertNotIn("render::Gap", rows_by_name(min_percent=50.0))  # exactly 50 percent is not more than 50

    def test_standard_library_and_underscore_records_are_left_out(self):
        everything = rows_by_name(min_percent=-1.0)
        self.assertNotIn("std::pair<int, char>", everything)
        self.assertNotIn("__NSConstantString_tag", everything)
        included = rows_by_name(min_percent=-1.0, exclude="^$")
        self.assertIn("std::pair<int, char>", included)
        self.assertEqual(included["std::pair<int, char>"].implicit_padding, 3)

    def test_unknown_field_sizes_never_add_padding(self):
        rows = {row.name: row for row in struct_layout.rows_from_clang_output(DUMP, None, min_percent=-1.0)}
        draw_item = rows["render::DrawItem"]  # u64 and u32 are not known without the probe run
        self.assertEqual((draw_item.padding, draw_item.unknown_fields), (0, 2))
        self.assertEqual(rows["render::Gap"].padding, 6)  # char and int are builtins
        self.assertIn("2 field size(s) unknown", struct_layout.format_table([draw_item], 1, 10.0))

    def test_lookup_size(self):
        sizes = {"render::Handle": 4}
        self.assertEqual(struct_layout.lookup_size("struct render::Handle", sizes), 4)
        self.assertEqual(struct_layout.lookup_size("struct render::Handle[3][2]", sizes), 24)
        self.assertEqual(struct_layout.lookup_size("const char *", sizes), 8)
        self.assertEqual(struct_layout.lookup_size("double[2]", sizes), 16)
        self.assertIsNone(struct_layout.lookup_size("u32", sizes))
        self.assertIsNone(struct_layout.lookup_size("u32[4]", sizes))


class ProbeTests(unittest.TestCase):
    PROBES = [("render", "u32"), ("render", "Missing"), ("", "u64")]

    DIAGNOSTICS = (
        "x.cpp:7:1: error: static assertion failed due to requirement 'sizeof(unsigned int) == 0': probe:0\n"
        "x.cpp:7:20: note: expression evaluates to '4 == 0'\n"
        "x.cpp:8:1: error: use of undeclared identifier 'Missing'\n"
        "x.cpp:11:1: error: static assertion failed due to requirement 'sizeof(unsigned long long) == 0': probe:2\n"
        "x.cpp:11:20: note: expression evaluates to '8 == 0'\n"
        "3 errors generated.\n"
    )

    def test_probe_source_wraps_each_type_in_its_scope(self):
        source = struct_layout.probe_source(["Render/Mesh.h"], self.PROBES)
        self.assertIn('#include "Render/Mesh.h"', source)
        scoped = source[source.index("namespace render") :]
        self.assertIn('sizeof(u32) == 0, "probe:0"', scoped)
        self.assertIn('sizeof(Missing) == 0, "probe:1"', scoped)
        self.assertLess(scoped.index("probe:1"), scoped.index("}"))
        self.assertIn('sizeof(u64) == 0, "probe:2"', source)
        self.assertGreater(source.index("probe:2"), source.index("}"))  # the global type stays outside the namespace block

    def test_a_nested_record_is_probed_in_a_struct_derived_from_it_not_in_a_namespace(self):
        probes = [("render::Outer", "u32"), ("render", "u8"), ("Top", "u16")]
        source = struct_layout.probe_source(["x.h"], probes, {"render::Outer", "render::Outer::Inner", "Top"})
        self.assertNotIn("namespace render::Outer", source)  # not valid C++: a class cannot be opened like a namespace
        self.assertNotIn("namespace Top", source)
        self.assertRegex(
            source, r"namespace render\n\{\nstruct ProbeScope0 : render::Outer\n\{\nstatic_assert\(sizeof\(u32\) == 0, \"probe:0\"\);"
        )
        self.assertRegex(source, r"namespace render\n\{\nstatic_assert\(sizeof\(u8\) == 0, \"probe:1\"\);")
        self.assertRegex(source, r"\nstruct ProbeScope2 : Top\n\{\nstatic_assert\(sizeof\(u16\) == 0, \"probe:2\"\);")

    def test_split_scope(self):
        names = {"render::Outer", "render::Outer::Inner"}
        self.assertEqual(struct_layout.split_scope("render", names), ("render", ""))
        self.assertEqual(struct_layout.split_scope("render::Outer", names), ("render", "render::Outer"))
        self.assertEqual(struct_layout.split_scope("render::Outer::Inner", names), ("render", "render::Outer::Inner"))
        self.assertEqual(struct_layout.split_scope("Outer", {"Outer"}), ("", "Outer"))

    def test_nested_record_members_are_probed_in_the_enclosing_record_scope(self):
        dump = NESTED_DUMP
        records = struct_layout.parse_records(dump)
        probes = struct_layout.member_types(records, {record.name: record.size for record in records})
        self.assertEqual(probes, [("render::Outer", "u32")])
        source = struct_layout.probe_source(["x.h"], probes, {record.name for record in records})
        self.assertIn(": render::Outer\n", source)
        self.assertNotIn("namespace render::Outer", source)

    def test_probe_diagnostics_give_sizes_and_skip_failures(self):
        sizes = struct_layout.parse_probe_output(self.DIAGNOSTICS, self.PROBES)
        self.assertEqual(sizes, {("render", "u32"): 4, ("", "u64"): 8})

    def test_types_to_probe_are_the_ones_the_dump_cannot_size(self):
        records = struct_layout.parse_records(DUMP)
        kept = [record for record in records if record.name.startswith("render::")]
        probes = struct_layout.member_types(kept, {record.name: record.size for record in records})
        self.assertEqual(sorted(type_text for _, type_text in probes), ["f32", "u32", "u64", "u8"])
        self.assertTrue(all(scope == "render" for scope, _ in probes))


class TargetTests(unittest.TestCase):
    def test_pointer_size_follows_the_target_triple(self):
        self.assertEqual(struct_layout.pointer_bytes_of("x86_64-pc-windows-msvc"), (8, True))
        self.assertEqual(struct_layout.pointer_bytes_of("aarch64-linux-android"), (8, True))
        self.assertEqual(struct_layout.pointer_bytes_of("i686-pc-windows-msvc"), (4, True))
        self.assertEqual(struct_layout.pointer_bytes_of("armv7-linux-androideabi"), (4, True))
        self.assertEqual(struct_layout.pointer_bytes_of("mystery-unknown-os"), (8, False))

    def test_a_32_bit_pointer_changes_the_padding_of_a_record_with_pointers(self):
        dump = (
            "*** Dumping AST Record Layout\n         0 | struct render::Holder\n         0 |   const int * m_Data\n"
            "         8 |   char m_Tag\n           | [sizeof=16, align=8,\n           |  nvsize=16, nvalign=8]\n"
        )

        wide = struct_layout.rows_from_clang_output(dump, min_percent=-1.0)[0]
        narrow = struct_layout.rows_from_clang_output(dump, min_percent=-1.0, pointer_bytes=4)[0]
        self.assertEqual(wide.implicit_padding, 7)
        self.assertEqual(narrow.implicit_padding, 11)  # pointer covers 4 bytes: 4..8 and 9..16 are gaps

    def test_an_unknown_architecture_is_said_on_stderr(self):
        _, _, err = MainTests().run_main(["Render/Mesh.h", "--target", "mystery-unknown-os"])
        self.assertIn("unknown architecture", err)


class MainTests(unittest.TestCase):
    def run_main(self, arguments, clang="clang++"):
        def fake_clang(clang_path, flags, source):
            if "-fdump-record-layouts-complete" in flags:
                return subprocess.CompletedProcess([], 0, stdout=DUMP, stderr="")

            lines = []

            for line in source.splitlines():
                if "probe:" in line:
                    type_text = line.split("sizeof(")[1].split(")")[0]
                    index = line.split("probe:")[1].split('"')[0]
                    size = {"u8": 1, "u32": 4, "u64": 8, "f32": 4}[type_text]

                    lines += [
                        f"x.cpp:1:1: error: static assertion failed: probe:{index}",
                        f"x.cpp:1:2: note: expression evaluates to '{size} == 0'",
                    ]

            return subprocess.CompletedProcess([], 1, stdout="", stderr="\n".join(lines))

        out, err = io.StringIO(), io.StringIO()

        with (
            mock.patch.object(struct_layout, "find_clang", return_value=clang),
            mock.patch.object(struct_layout, "run_clang", side_effect=fake_clang),
            contextlib.redirect_stdout(out),
            contextlib.redirect_stderr(err),
        ):
            code = struct_layout.main(arguments)

        return code, out.getvalue(), err.getvalue()

    def test_table_is_printed_and_written_to_the_output_file(self):
        with tempfile.TemporaryDirectory() as folder:
            target = Path(folder) / "layout.txt"
            code, out, _ = self.run_main(["Render/Mesh.h", "--output", str(target)])
            self.assertEqual(code, 0)
            self.assertEqual(target.read_text(encoding="utf-8"), out)

        lines = out.splitlines()
        self.assertIn("record", lines[0])
        self.assertTrue(lines[1].endswith("render::Gap"))
        self.assertIn("render::InstanceGPU", out)
        self.assertNotIn("render::Tight", out)
        self.assertEqual(lines[-1], "9 of 13 records have more than 10 percent padding")

    def test_min_percent_option(self):
        code, out, _ = self.run_main(["Render/Mesh.h", "--min-percent", "40"])
        self.assertEqual(code, 0)
        self.assertEqual([line.split()[-1] for line in out.splitlines()[1:-1]], ["render::Gap", "render::Virtual"])

    def test_missing_clang_fails_with_a_message(self):
        code, out, err = self.run_main(["Render/Mesh.h"], clang=None)
        self.assertEqual(code, 2)
        self.assertEqual(out, "")
        self.assertIn("clang++ not found", err)
        self.assertIn("LLVM_ROOT", err)

    def test_unknown_header_fails(self):
        code, _, err = self.run_main(["Render/NoSuchHeader.h"])
        self.assertEqual(code, 2)
        self.assertIn("Render/NoSuchHeader.h", err)

    def test_default_headers_exist(self):
        for header in struct_layout.DEFAULT_HEADERS:
            self.assertTrue((struct_layout.ROOT / "Source" / header).is_file(), header)


# ---- setup ----------------------------------------------------------------------------------------------------
# Tools/Setup.py with stand-ins for the programs it looks for and for the installers: nothing is installed.

setup = tool_common.load_tool("Setup")


class SetupTests(unittest.TestCase):
    def run_main(self, arguments, missing=(), after=(), answer="n", built=0):
        """main() on Windows with the needs named in `missing` absent, and those in `after` still absent after the installs.
        Returns the exit code, the output and the commands it ran."""

        commands = []
        state = {"absent": missing}
        needs = tuple(need._replace(find=lambda name=need.name: "" if name in state["absent"] else "there") for need in setup.WINDOWS_NEEDS)

        def run(command, **_):
            commands.append(command)

            return subprocess.CompletedProcess(command, 0 if command[0] == "winget" else built)

        out = io.StringIO()

        with (
            mock.patch.object(setup, "WINDOWS_NEEDS", needs),
            mock.patch.object(setup, "install_on_linux", setup.install_on_windows),
            mock.patch.object(setup, "read_installed_environment", lambda: state.update(absent=after)),
            mock.patch.object(setup.shutil, "which", lambda name: name),
            mock.patch.object(setup.subprocess, "run", run),
            mock.patch("builtins.input", lambda _: answer),
            contextlib.redirect_stdout(out),
        ):
            return setup.main(arguments), out.getvalue(), commands

    def test_nothing_missing_goes_straight_to_the_build(self):
        code, _, commands = self.run_main([])
        self.assertEqual(code, 0)
        self.assertEqual(commands[-1][2:3], ["Tools/RunEditor.py"])
        self.assertNotIn("winget", [command[0] for command in commands])

    def test_check_installs_and_builds_nothing(self):
        for missing, wanted in ((("Ninja",), 1), ((), 0)):
            code, out, commands = self.run_main(["--check"], missing=missing, answer="y")
            self.assertEqual((code, commands), (wanted, []))
            self.assertEqual("MISSING" in out, bool(missing))

    def test_a_no_installs_nothing(self):
        code, _, commands = self.run_main([], missing=("Ninja",))
        self.assertEqual((code, commands), (1, []))

    def test_a_yes_installs_only_what_is_missing_then_builds(self):
        code, _, commands = self.run_main([], missing=("CMake",), answer="y")
        self.assertEqual(code, 0)
        self.assertEqual([command[0] for command in commands].count("winget"), 1)
        self.assertIn("Kitware.CMake", commands[0])
        self.assertNotIn("--accept-package-agreements", commands[0])  # the user answers the licence question of winget

    def test_a_program_that_did_not_install_stops_before_the_build(self):
        code, _, commands = self.run_main(["--yes"], missing=("Git", "Ninja"), after=("Git",))
        self.assertEqual(code, 1)
        self.assertEqual([command[0] for command in commands], ["winget", "winget"])

    def test_a_failed_build_gives_its_exit_code(self):
        self.assertEqual(self.run_main([], built=3)[0], 3)

    def run_linux(self, packages, answer="y", sudo=True, cmake="4.1", apt=0):
        """install_on_linux() with stand-ins: `packages` is the list of missing packages at each look."""

        looks, commands, out = iter(packages), [], io.StringIO()

        def run(command, **_):
            commands.append(command)

            return subprocess.CompletedProcess(command, apt)

        with (
            mock.patch.object(setup, "missing_apt_packages", lambda: next(looks)),
            mock.patch.object(setup, "find_cmake", lambda: cmake),
            mock.patch.object(setup, "find_shader_compiler", lambda: ""),
            mock.patch.object(setup.os, "geteuid", lambda: 1000, create=True),
            mock.patch.object(setup.shutil, "which", lambda name: name if name != "sudo" or sudo else None),
            mock.patch.object(setup.subprocess, "run", run),
            mock.patch("builtins.input", lambda _: answer),
            contextlib.redirect_stdout(out),
        ):
            done = setup.install_on_linux(argparse.Namespace(check=False, yes=False))

        return done, out.getvalue(), commands

    def test_linux_installs_only_the_missing_packages(self):
        done, _, commands = self.run_linux([["cmake", "clang"], []])
        self.assertTrue(done)
        self.assertEqual(commands, [["sudo", "apt-get", "update"], ["sudo", "apt-get", "install", "cmake", "clang"]])

    def test_linux_without_sudo_names_the_command_for_root(self):
        done, out, commands = self.run_linux([["cmake"]], sudo=False)
        self.assertEqual((done, commands), (False, []))
        self.assertIn("apt-get install cmake", out)

    def test_linux_stops_when_apt_fails_or_cmake_is_too_old(self):
        self.assertFalse(self.run_linux([["cmake"]], apt=100)[0])
        done, out, _ = self.run_linux([[]], cmake="")
        self.assertFalse(done)
        self.assertIn("CMake 3.25 or newer", out)

    def test_linux_reads_the_package_states(self):
        states = "git installed\ncmake not-installed\nclang config-files\n"

        with mock.patch.object(setup.subprocess, "run", lambda command, **_: subprocess.CompletedProcess(command, 1, states, "")):
            missing = setup.missing_apt_packages()

        self.assertEqual(sorted(set(setup.APT_PACKAGES) - set(missing)), ["git"])

    def test_the_winget_command(self):
        needs = {need.name: need for need in setup.WINDOWS_NEEDS}
        command = setup.winget_command(needs["Visual Studio C++"], accept=True)
        self.assertEqual(command[command.index("--override") + 1], setup.BUILD_TOOLS_ARGUMENTS)
        self.assertIn("--accept-package-agreements", command)
        self.assertEqual(setup.winget_command(needs["CMake"], accept=False)[-2:], ["--version", needs["CMake"].version])

    @unittest.skipUnless(os.name == "nt", "the registry is Windows only")
    def test_a_folder_an_installer_added_reaches_the_path(self):
        with mock.patch.dict(os.environ, {"PATH": "first"}):
            setup.read_installed_environment()
            folders = os.environ["PATH"].split(os.pathsep)

        self.assertEqual(folders[0], "first")
        self.assertGreater(len(folders), 1)
        self.assertEqual(len(folders), len(set(folders)))

    def test_no_build_stops_after_the_check(self):
        self.assertEqual(self.run_main(["--no-build"])[2], [])

    def test_cmake_version(self):
        cmake_version = setup.TOOLCHAINS.cmake_version
        self.assertEqual(cmake_version("cmake version 4.1.1\n"), (4, 1))
        self.assertLess(cmake_version("cmake version 3.22.1"), setup.MINIMUM_CMAKE)
        self.assertIsNone(cmake_version("no such program"))

    def test_a_copy_without_git_data_fetches_the_libraries_first(self):
        self.assertIn("Tools/Deps.py", setup.build_commands(True, False)[0])
        self.assertEqual(len(setup.build_commands(True, True)), 1)
        self.assertNotIn("--release", setup.build_commands(False, True)[0])

    def test_the_building_page_names_the_same_linux_packages(self):
        page = (setup.ROOT / "Docs" / "BUILDING.md").read_text(encoding="utf-8")
        first = setup.APT_PACKAGES[0]
        command = first + page.split("sudo apt-get install " + first, 1)[1].split("\ncmake", 1)[0]
        self.assertEqual(command.replace("\\", " ").split(), setup.APT_PACKAGES)


if __name__ == "__main__":
    unittest.main()
