# Tools/TestAndroid.py
# Focused tests for Android render output cleanup and timeouts, fixed shader bundling and CompileShaders.py --spirv-only.
import argparse
import contextlib
import importlib.util
import io
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

# Loaded by path, as the tools load each other: isolated mode (python -I) keeps this folder off sys.path.
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

android = tool_common.load_tool("Android")  # the file name exactly: Linux file systems are case-sensitive
compile_shaders = tool_common.load_tool("CompileShaders")


class AndroidRenderTests(unittest.TestCase):
    def test_clear_render_outputs_keeps_shaders_and_unrelated_files(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            output_directory = Path(temporary_directory)
            artifacts = ("run-caps.txt", "android-actual.png", "emulator.log", "vkjson.txt", "logcat.txt", "report.txt")

            for name in artifacts + ("notes.txt",):
                (output_directory / name).write_text("old", encoding="utf-8")

            shaders = output_directory / "shaders"
            shaders.mkdir()
            (shaders / "shader.spv").write_bytes(b"shader")

            with mock.patch.object(android, "RENDER_LOG_DIR", output_directory):
                android.clear_render_outputs()

            for name in artifacts:
                self.assertFalse((output_directory / name).exists(), name)

            self.assertTrue((output_directory / "notes.txt").exists())
            self.assertTrue((shaders / "shader.spv").exists())

    def test_render_is_skipped_only_when_no_run_had_a_gpu(self):
        self.assertEqual(android.render_exit_code([0, 0]), 0)
        self.assertEqual(android.render_exit_code([77, 77]), 77)

        for codes in ([0, 77], [77, 1], [None, 0], []):
            self.assertEqual(android.render_exit_code(codes), 1)

    def test_render_timeout_depends_on_gpu_mode(self):
        self.assertEqual(android.render_timeout_seconds("host"), 120)
        self.assertEqual(android.render_timeout_seconds("swiftshader_indirect"), 300)
        self.assertEqual(android.render_timeout_seconds("SWIFTSHADER"), 300)

    def test_gpu_mode_is_host_on_an_api_29_image_unless_given(self):
        mode, reason = android.choose_gpu_mode(None, 29)
        self.assertEqual(mode, "host")
        self.assertIn("API 29", reason)
        self.assertEqual(android.choose_gpu_mode(None, 36), ("swiftshader_indirect", ""))
        self.assertEqual(android.choose_gpu_mode(None, 0), ("swiftshader_indirect", ""))  # an unknown level keeps the software GPU
        self.assertEqual(android.choose_gpu_mode("swiftshader_indirect", 29), ("swiftshader_indirect", ""))
        self.assertEqual(android.choose_gpu_mode("host", 36), ("host", ""))

    def test_image_api_level_is_read_from_the_avd_config(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            avd_home = Path(temporary_directory)

            for name, sysdir in (
                ("old", "system-images\\android-29\\google_apis\\x86_64\\"),
                ("new", "system-images/android-36/default/x86_64/"),
            ):
                (avd_home / f"{name}.avd").mkdir()
                (avd_home / f"{name}.avd" / "config.ini").write_text(f"image.sysdir.1={sysdir}\n", encoding="utf-8")

            (avd_home / "empty.avd").mkdir()
            (avd_home / "empty.avd" / "config.ini").write_text("hw.gpu.mode=auto\n", encoding="utf-8")
            found = {"avd_home": avd_home}
            self.assertEqual(android.image_api_level(found, "old"), 29)
            self.assertEqual(android.image_api_level(found, "new"), 36)
            self.assertEqual(android.image_api_level(found, "empty"), 0)
            self.assertEqual(android.image_api_level(found, "missing"), 0)

    def test_an_image_in_a_folder_of_its_own_is_read_there(self):  # avdmanager create avd -p FOLDER
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            avd_home, elsewhere, image = root / "avd", root / "elsewhere", root / "system-images" / "android-36" / "x86_64"

            for folder in (avd_home, elsewhere, image):
                folder.mkdir(parents=True)

            (avd_home / "prism.ini").write_text(f"avd.ini.encoding=UTF-8\npath={elsewhere}\ntarget=android-36\n", encoding="utf-8")
            (elsewhere / "config.ini").write_text("image.sysdir.1=system-images/android-36/x86_64/\n", encoding="utf-8")
            (image / "build.prop").write_text("ro.system.product.cpu.abilist=x86_64,arm64-v8a\n", encoding="utf-8")
            found = {"sdk": root, "avd_home": avd_home, "avds": ["prism"]}
            self.assertEqual(android.image_abis(found, "prism"), ["x86_64", "arm64-v8a"])
            self.assertEqual(android.choose_avd(found, "prism", "x86_64"), "prism")
            self.assertEqual(android.image_api_level(found, "prism"), 36)

    def test_failed_stdout_cleanup_prevents_launch(self):
        with mock.patch.object(android, "adb", side_effect=[(0, ""), (1, "permission denied")]) as adb:
            exit_code, output = android.render_app_run({}, "emulator-5554", "caps", "--caps")

        self.assertIsNone(exit_code)
        self.assertIn("output cleanup failed: permission denied", output)
        self.assertEqual(adb.call_count, 2)

    def test_successful_run_reads_fresh_output(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            with (
                mock.patch.object(android, "RENDER_LOG_DIR", Path(temporary_directory)),
                mock.patch.object(android, "adb", side_effect=[(0, ""), (0, ""), (0, "Starting"), (0, "EXIT=0\n")]),
                mock.patch.object(android.time, "sleep"),
            ):
                exit_code, output = android.render_app_run({}, "emulator-5554", "caps", "--caps")

            self.assertEqual(exit_code, 0)
            self.assertEqual(output, "EXIT=0\n")
            self.assertEqual((Path(temporary_directory) / "run-caps.txt").read_text(encoding="utf-8"), output)


class SPIRVOnlyTests(unittest.TestCase):
    def run_compiler(self, root, *flags, dxil_dir=None):
        """Runs compile_shaders.main on one two-stage shader with a fake DXC. Returns (suffixes compiled, dxil lookup mock, output)."""

        compiled = []

        def fake_compile(dxc, env, include_dirs, source, entry, stage, spirv, out, target_env):
            compiled.append(out.suffix)
            out.write_bytes(b"blob")

            return True

        output = io.StringIO()

        with (
            mock.patch.object(sys, "argv", ["CompileShaders.py", str(root / "src"), str(root / "out"), *flags]),
            mock.patch.object(compile_shaders, "find_dxc", return_value=Path("dxc")),
            mock.patch.object(compile_shaders, "find_dxil_dir", return_value=dxil_dir) as find_dxil_dir,
            mock.patch.object(compile_shaders, "compile_one", side_effect=fake_compile),
            mock.patch.object(compile_shaders.subprocess, "run", return_value=mock.Mock(stdout="1.0")),
            contextlib.redirect_stdout(output),
        ):
            self.exit_code = compile_shaders.main()

        return sorted(compiled), find_dxil_dir, output.getvalue()

    def make_sources(self, root):
        (root / "src").mkdir()
        (root / "src" / "A.hlsl").write_text("// shader: VSMain vs\n// shader: PSMain ps\n", encoding="utf-8")
        (root / "src" / "Lib.hlsli").write_text("// include", encoding="utf-8")

    def compile_one_with(self, root, returncode):
        """compile_shaders.compile_one with a fake DXC process that writes the -Fo file. Returns (result, the folder's file names)."""

        def fake_run(args, **_options):
            Path(args[args.index("-Fo") + 1]).write_bytes(b"blob")

            return mock.Mock(returncode=returncode, stdout="", stderr="")

        output = io.StringIO()

        with (
            mock.patch.object(compile_shaders.subprocess, "run", side_effect=fake_run),
            contextlib.redirect_stdout(output),
        ):
            result = compile_shaders.compile_one(Path("dxc"), {}, [], root / "A.hlsl", "VSMain", "vs", True, root / "A.VSMain.spv")

        return result, sorted(path.name for path in root.iterdir())

    def test_a_compiled_blob_appears_under_its_real_name_only(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            result, names = self.compile_one_with(Path(temporary_directory), 0)
            self.assertTrue(result)
            self.assertEqual(names, ["A.VSMain.spv"])

    def test_a_failed_compile_leaves_no_blob_and_no_partial_file(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            result, names = self.compile_one_with(Path(temporary_directory), 1)
            self.assertFalse(result)
            self.assertEqual(names, [])

    def test_an_unwritable_blob_fails_the_job_and_leaves_no_partial_file(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            (root / "A.VSMain.spv").mkdir()  # os.replace of a file onto a folder raises OSError, as an open blob does on Windows
            result, names = self.compile_one_with(root, 0)
            self.assertFalse(result)
            self.assertEqual(names, ["A.VSMain.spv"])  # only the folder: the .part file is gone

    def test_a_compiler_that_wrote_nothing_fails_the_job(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)

            with (
                mock.patch.object(compile_shaders.subprocess, "run", return_value=mock.Mock(returncode=0, stdout="", stderr="")),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                result = compile_shaders.compile_one(Path("dxc"), {}, [], root / "A.hlsl", "VSMain", "vs", True, root / "A.VSMain.spv")

            self.assertFalse(result)
            self.assertEqual(list(root.iterdir()), [])

    def check_dxc(self, found):
        """Runs `CompileShaders.py --check-dxc` with find_dxc mocked to `found`. Returns (exit code, output)."""

        output = io.StringIO()

        with (
            mock.patch.object(sys, "argv", ["CompileShaders.py", "--check-dxc"]),
            mock.patch.object(compile_shaders, "find_dxc", return_value=found),
            contextlib.redirect_stdout(output),
        ):
            return compile_shaders.main(), output.getvalue()

    def test_check_dxc_reports_a_missing_compiler_with_exit_2(self):
        exit_code, output = self.check_dxc(None)
        self.assertEqual(exit_code, 2)
        self.assertIn("SKIP compile_shaders: dxc not found", output)

    def test_check_dxc_reports_the_found_compiler(self):
        exit_code, output = self.check_dxc(Path("dxc"))
        self.assertEqual(exit_code, 0)
        self.assertEqual(output, "dxc dxc\n")

    def test_spirv_only_skips_dxil_and_copies_includes(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            self.make_sources(root)
            compiled, find_dxil_dir, output = self.run_compiler(root, "--spirv-only")
            self.assertEqual(self.exit_code, 0)
            self.assertEqual(compiled, [".spv", ".spv"])
            find_dxil_dir.assert_not_called()
            self.assertNotIn("SKIP", output)
            self.assertNotIn("FAIL", output)
            self.assertTrue((root / "out" / "Lib.hlsli").is_file())

    def test_switching_mode_rebuilds(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            self.make_sources(root)
            self.run_compiler(root, "--spirv-only")
            self.assertEqual(self.run_compiler(root, "--spirv-only")[0], [])
            # without the flag the stamp differs, so the up-to-date .spv blobs are built again
            self.assertEqual(self.run_compiler(root, dxil_dir=root)[0], [".dxil", ".dxil", ".spv", ".spv"])
            self.assertEqual(self.run_compiler(root, "--spirv-only")[0], [".spv", ".spv"])
            self.assertEqual(list((root / "out").glob("*.dxil")), [])

    def test_build_stamp_includes_mode(self):
        with mock.patch.object(compile_shaders.subprocess, "run", return_value=mock.Mock(stdout="1.0")):
            full = compile_shaders.build_stamp("dxc", [])
            spirv = compile_shaders.build_stamp("dxc", [], True)

        self.assertNotEqual(full, spirv)
        self.assertIn("spirv_only", spirv)
        self.assertNotIn("spirv_only", full)


class FixedShaderTests(unittest.TestCase):
    def setUp(self):
        temporary_directory = tempfile.TemporaryDirectory()
        self.addCleanup(temporary_directory.cleanup)
        self.root = Path(temporary_directory.name)
        self.host = self.root / "host"
        self.out = self.root / "shaders"
        self.out.mkdir()

    def make_header(self, folder, modified):
        path = self.host / folder / "GpuStructs.generated.hlsli"
        path.parent.mkdir(parents=True)
        path.write_text("", encoding="utf-8")
        os.utime(path, (modified, modified))

        return path

    def compile(self, code=0, writes_spv=True, **options):
        def fake_run(command, cwd, env, log_name):
            if writes_spv:
                (self.out / "A.VSMain.spv").write_bytes(b"spv")

            return code, "compiler output"

        output = io.StringIO()

        with (
            mock.patch.object(android, "run_logged", side_effect=fake_run) as run,
            mock.patch.object(android, "environment", return_value={}),
            contextlib.redirect_stdout(output),
        ):
            result = android.compile_fixed_shaders(self.host, self.out, {}, "shaders.log", **options)

        return result, run, output.getvalue()

    def test_uses_newest_header_and_flags(self):
        self.make_header(".cxx/old", 1000)
        newest = self.make_header(".cxx/new", 2000)
        result, run, _ = self.compile()
        command = run.call_args.args[0]
        self.assertTrue(result)
        self.assertEqual(command[command.index("--include-dir") + 1], str(newest.parent))
        self.assertIn("--spirv-only", command)
        self.assertIn("--allow-missing", command)
        self.assertIn(str(self.out), command)
        self.assertEqual(run.call_args.args[3], "shaders.log")

    def test_spirv_only_can_be_turned_off(self):
        self.make_header("a", 1000)
        self.assertNotIn("--spirv-only", self.compile(spirv_only=False)[1].call_args.args[0])

    def test_missing_header_exits(self):
        with self.assertRaisesRegex(SystemExit, "GpuStructs.generated.hlsli not found"):
            self.compile()

    def test_missing_dxc_warns_when_shaders_are_optional(self):
        self.make_header("a", 1000)
        result, _, output = self.compile(writes_spv=False)
        self.assertFalse(result)
        self.assertIn("warning: DXC not found; fixed GPU shaders were not bundled", output)

    def test_missing_dxc_exits_when_shaders_are_required(self):
        self.make_header("a", 1000)

        with self.assertRaisesRegex(SystemExit, "DXC is missing"):
            self.compile(writes_spv=False, require_shaders=True)

    def test_blobs_of_an_earlier_run_do_not_pass_for_required_shaders(self):
        self.make_header("a", 1000)
        (self.out / "Old.VSMain.spv").write_bytes(b"spv")
        command = self.compile(writes_spv=False, require_shaders=True)[1].call_args.args[0]
        self.assertNotIn("--allow-missing", command)  # CompileShaders.py then fails without DXC

    def test_compile_error_exits_even_when_shaders_are_optional(self):
        self.make_header("a", 1000)

        with self.assertRaisesRegex(SystemExit, "shader compilation failed"):
            self.compile(code=1)


class BuildApkTests(unittest.TestCase):
    def build(self, native_code=0, **options):
        """Runs build_apk with Gradle, the host generator and the shader steps faked. Returns the calls in order."""

        with tempfile.TemporaryDirectory() as temporary_directory:
            host = Path(temporary_directory)
            apk = host / "app" / "build" / "outputs" / "apk" / "debug" / "app-debug.apk"
            apk.parent.mkdir(parents=True)
            apk.write_bytes(b"apk")
            self.assets = host / "app" / "src" / "main" / "assets"
            calls = mock.Mock()
            self.output = io.StringIO()

            def fake_run(command, cwd, env, log_name):
                calls.gradle(command[2], log_name)

                return (native_code if command[2] == "externalNativeBuildDebug" else 0), ""

            with (
                mock.patch.object(android, "generate_host", return_value=host),
                mock.patch.object(android, "environment", return_value={}),
                mock.patch.object(android, "run_logged", side_effect=fake_run),
                mock.patch.object(android, "compile_fixed_shaders", calls.compile),
                mock.patch.object(android, "require_pre_rotation_blobs", calls.require),
                mock.patch.object(android.shutil, "copytree", calls.copytree),
                mock.patch.object(android.tool_common, "generate_preview_cache", calls.preview),
                contextlib.redirect_stdout(self.output),
            ):
                android.build_apk("x86_64", {}, **options)

            self.host = host

            return calls.mock_calls

    def test_default_build_compiles_shaders_between_gradle_runs(self):
        calls = self.build()

        self.assertEqual(
            calls,
            [
                mock.call.gradle("externalNativeBuildDebug", "gradle-native-x86_64.log"),
                mock.call.compile(self.host, self.assets / "Shaders", {}, "shaders-x86_64.log", spirv_only=True, require_shaders=False),
                mock.call.require(self.assets / "Shaders"),
                mock.call.gradle("assembleDebug", "gradle-x86_64.log"),
            ],
        )

    def test_failed_native_build_stops(self):
        with self.assertRaisesRegex(SystemExit, "gradle-native-x86_64.log"):
            self.build(native_code=1)

    def test_explicit_shaders_are_copied_with_preview_cache(self):
        calls = self.build(shaders="desktop-shaders", preview_cache_tool="tool")

        self.assertEqual(
            calls,
            [
                mock.call.copytree("desktop-shaders", self.assets / "Shaders", dirs_exist_ok=True, ignore=mock.ANY),
                mock.call.preview("desktop-shaders", self.assets / "preview_cache", "tool"),
                mock.call.require(self.assets / "Shaders"),
                mock.call.gradle("assembleDebug", "gradle-x86_64.log"),
            ],
        )

    def test_an_unreadable_apk_is_not_reported_as_misaligned(self):
        self.build()  # the fake APK is three bytes, not a zip file
        text = self.output.getvalue()
        self.assertIn("could not be read, so its 16 KB page alignment was not checked", text)
        self.assertNotIn("not aligned for 16 KB pages", text)

    def test_render_app_skips_editor_shaders(self):
        for shaders in (None, "desktop-shaders"):
            self.assertEqual(self.build(render_app=True, shaders=shaders), [mock.call.gradle("assembleDebug", "gradle-x86_64.log")])


class AppShaderAssetTests(unittest.TestCase):
    """What build_apk leaves in assets/Shaders. The shader build keeps notes for its own next run beside the blobs (the stamp
    names this machine's DXC and checkout): none of them may be packed."""

    PACKED = ["A.VSMain.spv", "PBRLighting.hlsli"]
    LEFT_BY_THE_SHADER_BUILD = PACKED + ["compile_shaders.stamp", "compile_shaders.outputs", "A.PSMain.spv.part"]

    def setUp(self):
        temporary_directory = tempfile.TemporaryDirectory()
        self.addCleanup(temporary_directory.cleanup)
        self.root = Path(temporary_directory.name)
        self.host = self.root / "host"
        self.assets = self.host / "app" / "src" / "main" / "assets"
        apk = self.host / "app" / "build" / "outputs" / "apk" / "debug" / "app-debug.apk"
        apk.parent.mkdir(parents=True)
        apk.write_bytes(b"apk")

    def fill(self, folder):
        folder.mkdir(parents=True, exist_ok=True)

        for name in self.LEFT_BY_THE_SHADER_BUILD:
            (folder / name).write_bytes(b"left by the shader build")

    def build(self, shaders=None):
        def fake_run(command, cwd, env, log_name):
            if log_name.startswith("shaders-"):  # CompileShaders.py: its output folder is the argument before --include-dir
                self.fill(Path(command[command.index("--include-dir") - 1]))

            return 0, ""

        with (
            mock.patch.object(android, "generate_host", return_value=self.host),
            mock.patch.object(android, "environment", return_value={}),
            mock.patch.object(android, "run_logged", side_effect=fake_run),
            mock.patch.object(android, "require_pre_rotation_blobs"),
            mock.patch.object(android.tool_common, "generate_preview_cache"),
            contextlib.redirect_stdout(io.StringIO()),
        ):
            android.build_apk("x86_64", {}, shaders=shaders)

    def test_a_copied_shader_folder_leaves_its_build_notes_behind(self):
        shaders = self.root / "desktop-shaders"
        self.fill(shaders)
        self.build(shaders=str(shaders))
        self.assertEqual(sorted(os.listdir(self.assets / "Shaders")), self.PACKED)
        self.assertEqual(sorted(os.listdir(shaders)), sorted(self.LEFT_BY_THE_SHADER_BUILD))  # the desktop build keeps its own

    def test_shaders_compiled_into_the_assets_leave_no_build_notes(self):
        header = self.host / "app" / ".cxx" / "GpuStructs.generated.hlsli"
        header.parent.mkdir(parents=True)
        header.write_text("", encoding="utf-8")
        self.build()
        self.assertEqual(sorted(os.listdir(self.assets / "Shaders")), self.PACKED)


class PreRotationBlobTests(unittest.TestCase):
    def test_a_missing_blob_stops_the_packing(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            shaders = Path(temporary_directory)
            (shaders / "Forward.VSMain.spv").write_bytes(b"other shader")  # other blobs do not stand in for it

            with self.assertRaisesRegex(SystemExit, "black screen.*PreRotation.VSImGuiTurned.spv"):
                android.require_pre_rotation_blobs(shaders)

            (shaders / android.PRE_ROTATION_BLOBS[0]).write_bytes(b"vertex")

            with self.assertRaisesRegex(SystemExit, "PreRotation.PSImGuiTurned.spv"):
                android.require_pre_rotation_blobs(shaders)

    def test_both_blobs_pass(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            shaders = Path(temporary_directory)

            for name in android.PRE_ROTATION_BLOBS:
                (shaders / name).write_bytes(b"blob")

            android.require_pre_rotation_blobs(shaders)

    def test_the_names_are_the_entries_the_editor_loads(self):
        source = (android.ROOT / "Source" / "Editor" / "VulkanPreRotation.cpp").read_text(encoding="utf-8")

        for name in android.PRE_ROTATION_BLOBS:
            _, entry, _ = name.split(".")
            self.assertIn(f'"{entry}"', source)


class BundledContentTests(unittest.TestCase):
    def test_tours_and_examples_are_copied_into_assets(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            assets = Path(temporary_directory) / "assets"
            android.copy_bundled_content(assets)
            tours = sorted(path.name for path in (assets / "Tours").iterdir())
            examples = sorted(path.name for path in (assets / "Examples").iterdir())
            self.assertIn("NodeEditorBasics.tour.json", tours)
            self.assertTrue(all(name.endswith(".tour.json") for name in tours))
            models = sorted(path.name for path in (assets / "Models").iterdir())
            self.assertIn("FlightHelmet_1k.glb", models)
            self.assertIn("Courtyard.exr", models)
            self.assertIn("Bundled.txt", models)
            self.assertIn("01_BrushedCopper.mtlx", examples)
            self.assertTrue(all(name.endswith(".mtlx") for name in examples))


class ManifestOrientationTests(unittest.TestCase):
    MANIFEST = (
        "<manifest>\n  <application>\n"
        '    <activity android:name="SDLTestActivity" android:screenOrientation="portrait"/>\n'
        '    <activity android:name="EditorActivity"\n        android:screenOrientation="fullSensor"\n'
        '        android:exported="true">\n    </activity>\n  </application>\n</manifest>\n'
    )

    def test_editor_activity_turns_between_the_landscape_sides_only(self):
        locked = android.lock_editor_orientation(self.MANIFEST)
        editor = locked[locked.index('<activity android:screenOrientation="sensorLandscape"') :]
        self.assertIn('android:name="EditorActivity"', editor[: editor.index(">")])
        self.assertEqual(locked.count("sensorLandscape"), 1)
        self.assertNotIn("fullSensor", locked)
        self.assertIn('android:name="SDLTestActivity" android:screenOrientation="portrait"', locked)  # other activities stay
        self.assertEqual(android.lock_editor_orientation(locked), locked)  # applying it again changes nothing

    def test_a_manifest_without_the_editor_activity_is_an_error(self):
        with self.assertRaises(SystemExit):
            android.lock_editor_orientation('<manifest><activity android:name="Other"/></manifest>')


class AppVersionTests(unittest.TestCase):
    GRADLE = '    defaultConfig {\n        versionCode 1\n        versionName "1.0"\n    }\n'  # as in SDL's template

    def test_the_app_has_the_version_of_the_project(self):
        text = android.set_app_version(self.GRADLE, "1.2.3")
        self.assertIn('versionName "1.2.3"', text)
        self.assertIn("versionCode 1002003\n", text)  # Android installs an update only over a lower code

    def test_the_project_version_is_read_from_cmake(self):
        self.assertRegex(tool_common.project_version(), r"^[0-9]+\.[0-9]+\.[0-9]+$")
        self.assertIn(f"project(prismlab VERSION {tool_common.project_version()} ", (tool_common.ROOT / "CMakeLists.txt").read_text())


class GradleNetworkTests(unittest.TestCase):
    PLUGIN_VERSION = "8.7.3"

    def setUp(self):
        temporary_directory = tempfile.TemporaryDirectory()
        self.addCleanup(temporary_directory.cleanup)
        self.root = Path(temporary_directory.name)
        self.host = self.root / "host"
        self.host.mkdir()
        (self.host / "build.gradle").write_text(
            f"dependencies {{ classpath 'com.android.tools.build:gradle:{self.PLUGIN_VERSION}' }}", encoding="utf-8"
        )

    def fill_cache(self, gradle_home, version, has_resource_packer=True):
        modules = gradle_home / "caches" / "modules-2" / "files-2.1" / "com.android.tools.build"
        (modules / "gradle" / version).mkdir(parents=True)

        if has_resource_packer:
            (modules / "aapt2" / f"{version}-12006047").mkdir(parents=True)

    def is_offline(self, **found):
        with (
            mock.patch.object(android, "environment", return_value={}),
            mock.patch.object(android.Path, "home", return_value=self.root / "home"),
            mock.patch.object(android, "run_logged", return_value=(0, "")) as run_logged,
        ):
            android.run_gradle(self.host, found, "assembleDebug", "gradle.log")

        return "--offline" in run_logged.call_args.args[0]

    def test_an_empty_cache_is_filled_from_the_network(self):
        gradle_home = self.root / "gradle"
        self.assertFalse(self.is_offline(gradle_home=None))  # Gradle's own default folder, which is not there yet
        self.assertFalse(self.is_offline(gradle_home=gradle_home))
        self.fill_cache(gradle_home, "9.2.0")  # the plugin of another project
        self.assertFalse(self.is_offline(gradle_home=gradle_home))

    def test_a_filled_cache_needs_no_network(self):
        gradle_home = self.root / "gradle"
        self.fill_cache(gradle_home, self.PLUGIN_VERSION)
        self.assertTrue(self.is_offline(gradle_home=gradle_home))
        self.fill_cache(self.root / "home" / ".gradle", self.PLUGIN_VERSION)
        self.assertTrue(self.is_offline(gradle_home=None))

    def test_a_cache_without_the_resource_packer_is_not_filled(self):
        gradle_home = self.root / "gradle"
        self.fill_cache(gradle_home, self.PLUGIN_VERSION, has_resource_packer=False)
        self.assertFalse(self.is_offline(gradle_home=gradle_home))

    def test_every_gradle_run_of_the_first_build_may_use_the_network(self):
        gradle_home = self.root / "gradle"
        apk = self.host / "app" / "build" / "outputs" / "apk" / "debug" / "app-debug.apk"
        commands = []

        def run_logged(command, *_):
            if not commands:
                self.fill_cache(gradle_home, self.PLUGIN_VERSION)  # what the first run leaves behind
                apk.parent.mkdir(parents=True)
                apk.write_bytes(b"")

            commands.append(command)

            return 0, ""

        with (
            contextlib.redirect_stdout(io.StringIO()),
            mock.patch.object(android, "environment", return_value={}),
            mock.patch.object(android, "generate_host", return_value=self.host),
            mock.patch.object(android, "compile_fixed_shaders"),
            mock.patch.object(android, "require_pre_rotation_blobs"),
            mock.patch.object(android, "run_logged", side_effect=run_logged),
        ):
            android.build_apk("x86_64", {"gradle_home": gradle_home, "is_offline": None})

        self.assertEqual(len(commands), 2)
        self.assertFalse(any("--offline" in command for command in commands))

    def test_the_options_decide_first(self):
        gradle_home = self.root / "gradle"
        self.assertTrue(self.is_offline(gradle_home=gradle_home, is_offline=True))
        self.fill_cache(gradle_home, self.PLUGIN_VERSION)
        self.assertFalse(self.is_offline(gradle_home=gradle_home, is_offline=False))

    def test_the_command_line_reaches_gradle(self):
        for options, expected in (([], None), (["--offline"], True), (["--online"], False)):
            with (
                mock.patch.object(sys, "argv", ["Android.py", "build", *options]),
                mock.patch.object(android, "discover", return_value={}),
                mock.patch.object(android, "build_apk") as build_apk,
            ):
                self.assertEqual(android.main(), 0)

            self.assertIs(build_apk.call_args.args[1]["is_offline"], expected)

    def test_a_failed_offline_build_names_the_option(self):
        output = io.StringIO()

        with contextlib.redirect_stdout(output), self.assertRaises(SystemExit):
            android.gradle_failed("No cached version of x available for offline mode.", "gradle.log")

        self.assertIn("--online", output.getvalue())


class NewMachineFolderTests(unittest.TestCase):
    """A machine with Android Studio alone: no ANDROID_AVD_HOME, no GRADLE_USER_HOME, no .tooling folder."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.home = Path(folder.name)
        kept = {key: value for key, value in os.environ.items() if key not in ("ANDROID_AVD_HOME", "GRADLE_USER_HOME")}

        for patch in (
            mock.patch.dict(os.environ, kept, clear=True),
            mock.patch.object(android.Path, "home", return_value=self.home),
            mock.patch.object(android, "WORKSPACE", self.home / "workspace"),
        ):
            patch.start()
            self.addCleanup(patch.stop)

    def test_a_gradle_folder_that_is_not_there_yet_is_the_one_in_use(self):
        named = self.home / "named"

        with mock.patch.dict(os.environ, {"GRADLE_USER_HOME": str(named)}):
            found = android.discover()

        self.assertEqual(Path(found["gradle_home"]), named)
        self.assertEqual(android.environment(found)["GRADLE_USER_HOME"], str(named))

    def test_an_emulator_image_of_android_studio_is_found(self):
        (self.home / ".android" / "avd").mkdir(parents=True)
        self.assertEqual(android.discover()["avd_home"], self.home / ".android" / "avd")

    def test_doctor_names_the_sdk_packages_that_are_not_installed(self):
        sdk = self.home / "sdk"
        sdk.mkdir(parents=True)
        output = io.StringIO()

        with mock.patch.object(android, "find_sdk", return_value=sdk), contextlib.redirect_stdout(output):
            android.doctor()

        for package in ("adb", "emulator"):
            line = next(line for line in output.getvalue().splitlines() if line.startswith(package))
            self.assertIn("MISSING", line)

    def test_doctor_does_not_call_the_folder_missing_that_gradle_creates(self):
        output = io.StringIO()

        with contextlib.redirect_stdout(output):
            android.doctor()

        line = next(line for line in output.getvalue().splitlines() if line.startswith("gradle_home"))
        self.assertNotIn("MISSING", line)
        self.assertIn(str(self.home / ".gradle"), line)


class FindNdkTests(unittest.TestCase):
    def test_the_newest_ndk_under_the_sdk_is_found_by_its_lowercase_cmake_folder(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            sdk = Path(temporary_directory)

            for version in ("26.1.10909125", "27.2.12479018"):
                toolchain = sdk / "ndk" / version / "build" / "cmake" / "android.toolchain.cmake"
                toolchain.parent.mkdir(parents=True)
                toolchain.write_text("", encoding="utf-8")

            environment = {key: value for key, value in os.environ.items() if key != "ANDROID_NDK_HOME"}

            with mock.patch.dict(os.environ, environment, clear=True):
                found = android.find_ndk(sdk)

            self.assertEqual(found, sdk / "ndk" / "27.2.12479018")

    def test_gradle_gets_the_version_and_the_folder_of_an_ndk_outside_the_sdk(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory) / "O'Brien"
            inside, outside = root / "sdk" / "ndk" / "28.2.13676358", root / "android-ndk-r28c"

            for folder in (inside, outside):
                folder.mkdir(parents=True)
                (folder / "source.properties").write_text("Pkg.Desc = Android NDK\nPkg.Revision = 28.2.13676358\n", encoding="utf-8")

            self.assertEqual(android.gradle_ndk_lines(root / "sdk", inside), 'ndkVersion = "28.2.13676358"')
            version, folder = android.gradle_ndk_lines(root / "sdk", outside).splitlines()
            self.assertEqual(version, 'ndkVersion = "28.2.13676358"')
            self.assertIn("ndkPath = '", folder)
            self.assertIn("O\\'Brien/android-ndk-r28c'", folder)


class CrossBuildPathTests(unittest.TestCase):
    def test_the_cmake_of_the_sdk_comes_after_the_one_of_the_user(self):  # 3.22 of the SDK cannot read CMakePresets.json
        toolchains = tool_common.load_tool("Toolchains")
        sdk_cmake = Path("sdk") / "cmake" / "3.22.1"
        found = {"ndk": Path("sdk") / "ndk" / "28.2.13676358", "sdk_cmake": sdk_cmake}
        fake = mock.Mock(discover=mock.Mock(return_value=found), environment=mock.Mock(return_value={"ANDROID_NDK_HOME": "ndk"}))

        with (
            mock.patch.object(toolchains.tool_common, "load_tool", return_value=fake),
            mock.patch.object(toolchains, "find_ninja", return_value=Path("ninja-folder")),
            mock.patch.dict(os.environ, {"PATH": "user-folder"}),
        ):
            folders = toolchains.environment(toolchains.resolve("android-arm64"))["PATH"].split(os.pathsep)

        self.assertEqual(folders, ["ninja-folder", "user-folder", str(sdk_cmake / "bin")])


class ToolchainRunTests(unittest.TestCase):
    def test_a_program_of_the_preset_folder_is_found(self):
        toolchains = tool_common.load_tool("Toolchains")

        with tempfile.TemporaryDirectory() as temporary_directory:
            script = Path(temporary_directory) / ("prismlab_probe.cmd" if os.name == "nt" else "prismlab_probe")
            script.write_text("@echo found\n" if os.name == "nt" else "#!/bin/sh\necho found\n", encoding="utf-8")
            script.chmod(0o755)
            info = {"wsl": None, "vsdev": False, "env": {}, "path": [Path(temporary_directory)]}
            code, output = toolchains.invoke("window", ["prismlab_probe"], temporary_directory, info)

        self.assertEqual((code, output.strip()), (0, "found"))

    def test_zig_outside_windows_says_that_it_is_windows_only(self):
        toolchains = tool_common.load_tool("Toolchains")

        with (
            mock.patch.object(toolchains, "find_zig", return_value=Path("zig")),
            mock.patch.object(toolchains, "find_ninja", return_value=Path("ninja")),
            mock.patch.object(toolchains, "find_mingw", return_value=None),
            mock.patch.object(toolchains.os, "name", "posix"),
        ):
            info = toolchains.resolve("zig")

        self.assertEqual((info["found"], info["detail"]), (False, "Windows only"))


class SdkCmakeTests(unittest.TestCase):
    def test_the_newest_cmake_folder_wins_by_number_not_by_text(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            sdk = Path(temporary_directory)

            for version in ("3.22.1", "3.9.0", "4.0.2"):
                bin_dir = sdk / "cmake" / version / "bin"
                bin_dir.mkdir(parents=True)
                (bin_dir / "ninja").touch()

            self.assertEqual(android.find_sdk_cmake(sdk), sdk / "cmake" / "4.0.2")
            (sdk / "cmake" / "4.0.2" / "bin" / "ninja").unlink()
            self.assertEqual(android.find_sdk_cmake(sdk), sdk / "cmake" / "3.22.1")

    def test_an_empty_or_missing_cmake_folder_is_not_found_instead_of_an_error(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            sdk = Path(temporary_directory)
            self.assertIsNone(android.find_sdk_cmake(sdk))
            (sdk / "cmake").mkdir()
            self.assertIsNone(android.find_sdk_cmake(sdk))
            (sdk / "cmake" / "stray.txt").write_text("", encoding="utf-8")
            self.assertIsNone(android.find_sdk_cmake(sdk))
            (sdk / "cmake" / "5.0" / "bin" / "ninja").mkdir(parents=True)
            self.assertIsNone(android.find_sdk_cmake(sdk))
            self.assertIsNone(android.find_sdk_cmake(None))


class EmulatorKillTests(unittest.TestCase):
    def test_a_hung_emulator_is_reported_not_raised(self):
        with mock.patch.object(android, "adb", side_effect=android.subprocess.TimeoutExpired("adb", 60)):
            self.assertFalse(android.kill_emulator({}, "emulator-5554"))

    def test_an_answering_emulator_is_killed(self):
        with mock.patch.object(android, "adb", return_value=(0, "")) as adb:
            self.assertTrue(android.kill_emulator({}, "emulator-5554"))

        adb.assert_called_once_with({}, "emulator-5554", "emu", "kill")

    def test_a_failed_kill_is_reported(self):
        with mock.patch.object(android, "adb", return_value=(1, "error")):
            self.assertFalse(android.kill_emulator({}, "emulator-5554"))

    def test_run_cleanup_kills_process_and_preserves_boot_timeout(self):
        process = mock.Mock()
        process.poll.return_value = None
        log = mock.mock_open()
        timeout = subprocess.TimeoutExpired("adb", 60)
        found = {"adb": "adb", "emulator": "emulator", "avd_home": "avd", "avds": ["test"]}

        with (
            mock.patch.object(android, "missing", return_value=[]),
            mock.patch.object(android, "choose_avd", return_value="test"),
            mock.patch.object(android, "build_apk", return_value=Path("app.apk")),
            mock.patch.object(android, "emulator_serial", return_value=None),
            mock.patch.object(android, "next_emulator_port", return_value=5554),
            mock.patch.object(android, "LOG_DIR"),
            mock.patch("builtins.open", log),
            mock.patch.object(android, "environment", return_value={}),
            mock.patch.object(android.subprocess, "Popen", return_value=process),
            mock.patch.object(android, "wait_for_emulator"),
            mock.patch.object(android, "adb", side_effect=timeout),
            mock.patch.object(android, "end_process_tree") as end_process_tree,
            self.assertRaises(subprocess.TimeoutExpired) as raised,
        ):
            android.run_on_emulator("x86_64", "test", found)

        self.assertIs(raised.exception, timeout)
        end_process_tree.assert_called_once_with(process)
        process.wait.assert_called_once_with(timeout=60)
        log().close.assert_called_once()

    def test_stop_emulators_survives_a_hung_emulator(self):
        found = {"adb": Path(__file__)}

        with (
            mock.patch.object(android, "emulator_serial", return_value="emulator-5554"),
            mock.patch.object(android, "adb", side_effect=android.subprocess.TimeoutExpired("adb", 60)),
            contextlib.redirect_stdout(io.StringIO()) as out,
        ):
            self.assertEqual(android.stop_emulators(found), 1)

        self.assertIn("not answering", out.getvalue())


class DeviceShellQuotingTests(unittest.TestCase):
    def test_a_plain_argument_is_one_quoted_word(self):
        self.assertEqual(android.device_shell_quoted("--scene pbr"), "'--scene pbr'")

    def test_a_single_quote_is_closed_escaped_and_reopened(self):
        self.assertEqual(android.device_shell_quoted("a'b; reboot"), "'a'\\''b; reboot'")

    def test_the_quoted_text_is_what_the_device_shell_reads_back(self):
        import shlex

        for text in ("--scene pbr", "it's", "a'; echo hi; '", "$HOME `id`"):
            self.assertEqual(shlex.split(android.device_shell_quoted(text)), [text])


# Phone packaging: the Vulkan uses-feature and the configuration changes the activity handles itself.
class PhonePackagingTests(unittest.TestCase):
    MANIFEST = (
        '<manifest>\n    <uses-feature android:glEsVersion="0x00020000" />\n  <application>\n'
        '    <activity android:name="OtherActivity" android:configChanges="orientation"/>\n'
        '    <activity android:name="EditorActivity"\n        android:configChanges="orientation|screenSize"\n'
        '        android:exported="true">\n    </activity>\n  </application>\n</manifest>\n'
    )

    TEMPLATE = android.SDL_DIR / "android-project" / "app" / "src" / "main" / "AndroidManifest.xml"

    def test_vulkan_feature_is_declared_but_not_required(self):
        declared = android.declare_phone_packaging(self.MANIFEST)
        self.assertEqual(declared.count("android.hardware.vulkan.version"), 1)
        self.assertIn('android:version="0x403000" android:required="false"', declared)
        self.assertLess(declared.index("glEsVersion"), declared.index("android.hardware.vulkan.version"))

    def test_editor_activity_gains_the_missing_changes_only(self):
        declared = android.declare_phone_packaging(self.MANIFEST)
        editor = declared[declared.index('android:name="EditorActivity"') :]
        self.assertIn('android:configChanges="orientation|screenSize|mcc|mnc|touchscreen"', editor[: editor.index(">")])
        self.assertIn('android:name="OtherActivity" android:configChanges="orientation"', declared)  # other activities stay

    def test_an_activity_without_the_attribute_gets_it(self):
        bare = self.MANIFEST.replace('\n        android:configChanges="orientation|screenSize"', "")
        declared = android.declare_phone_packaging(bare)
        self.assertIn('<activity android:configChanges="mcc|mnc|touchscreen" android:name="EditorActivity"', declared)

    def test_density_is_not_taken_over_without_a_hook(self):
        self.assertNotIn("density", android.EXTRA_CONFIG_CHANGES)

    def test_an_empty_attribute_gets_no_leading_pipe(self):
        declared = android.declare_phone_packaging(
            self.MANIFEST.replace('android:configChanges="orientation|screenSize"', 'android:configChanges=""')
        )
        self.assertIn('android:configChanges="mcc|mnc|touchscreen"', declared)

    def test_applying_it_twice_changes_nothing(self):
        once = android.declare_phone_packaging(self.MANIFEST)
        self.assertEqual(android.declare_phone_packaging(once), once)

    def test_a_template_without_the_anchors_is_an_error(self):
        with self.assertRaises(SystemExit):
            android.declare_phone_packaging(self.MANIFEST.replace("glEsVersion", "glEsVersionX"))

        with self.assertRaises(SystemExit):
            android.declare_phone_packaging('<manifest><uses-feature android:glEsVersion="0x00020000" /></manifest>')

    def test_the_real_sdl_template_takes_it(self):
        if not self.TEMPLATE.is_file():
            self.skipTest("the SDL source is not here (python -I Tools/Deps.py init)")

        template = self.TEMPLATE.read_text(encoding="utf-8").replace('android:name="SDLActivity"', 'android:name=".EditorActivity"')
        declared = android.declare_phone_packaging(android.lock_editor_orientation(template))
        self.assertIn("android.hardware.vulkan.version", declared)
        self.assertIn("|mcc|mnc|touchscreen", declared)
        self.assertEqual(android.declare_phone_packaging(declared), declared)


class RefusedFileTests(unittest.TestCase):
    TEMPLATE = android.SDL_DIR / "android-project" / android.SDL_ACTIVITY_FILE

    def test_a_refused_file_is_caught_like_a_missing_one(self):
        source = "try { open(); } catch (FileNotFoundException e) { return -1; }"
        self.assertIn("catch (FileNotFoundException | RuntimeException e) { return -1; }", android.catch_refused_files(source))

    def test_a_template_without_the_catch_or_with_two_is_an_error(self):
        for source in ("try { open(); }", android.SDL_CONTENT_FILE_CATCH * 2):
            with self.assertRaises(SystemExit):
                android.catch_refused_files(source)

    def test_the_real_sdl_activity_takes_it(self):
        if not self.TEMPLATE.is_file():
            self.skipTest("the SDL source is not here (python -I Tools/Deps.py init)")

        source = android.catch_refused_files(self.TEMPLATE.read_text(encoding="utf-8"))
        opening = source[source.index("int openFileDescriptor(") :]
        self.assertIn("RuntimeException e) {", opening[: opening.index("return -1;\n        }\n    }")])


class GenerateHostTests(unittest.TestCase):
    def test_generated_host_contains_assets_and_phone_manifest(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory) / "O'Brien"  # an apostrophe ends a Groovy string
            host = root / "host"
            generator = root / "sdl" / "build-scripts" / "create-android-project.py"
            generator.parent.mkdir(parents=True)
            generator.touch()
            activity = root / "Platform" / "Android" / "EditorActivity.java"
            activity.parent.mkdir(parents=True)
            activity.write_text("activity", encoding="utf-8")
            activity.with_name("CommandLine.java").write_text("splitter", encoding="utf-8")
            fonts = root / "ThirdParty" / "fonts"
            fonts.mkdir(parents=True)
            (fonts / "font.ttf").write_bytes(b"font")
            tours = root / "Source" / "Editor" / "Tours"
            tours.mkdir(parents=True)
            (tours / "sample.tour.json").write_text("{}", encoding="utf-8")
            examples = root / "Examples"
            examples.mkdir()
            (examples / "sample.mtlx").write_text("sample", encoding="utf-8")

            def create_project(*args, **kwargs):
                main = host / "app" / "src" / "main"
                (main / "java" / android.PACKAGE.replace(".", "/")).mkdir(parents=True)
                (main / "AndroidManifest.xml").write_text(PhonePackagingTests.MANIFEST, encoding="utf-8")
                (main / "res" / "values").mkdir(parents=True)
                (main / "res" / "values" / "strings.xml").write_text(
                    '<resources>\n    <string name="app_name">Game</string>\n</resources>\n', encoding="utf-8"
                )
                sdl_activity = host / android.SDL_ACTIVITY_FILE
                sdl_activity.parent.mkdir(parents=True)
                sdl_activity.write_text(android.SDL_CONTENT_FILE_CATCH, encoding="utf-8")

                (host / "app" / "build.gradle").write_text(
                    'compileSdkVersion 36\nndkVersion = "28.2.13676358"\nminSdkVersion 21\ntargetSdkVersion 36\n'
                    'versionCode 1\nversionName "1.0"\n'
                    'arguments "-DANDROID_PLATFORM=android-21", "-DANDROID_STL=c++_static"\n'
                    "abiFilters 'arm64-v8a'\npath 'jni/CMakeLists.txt'\n",
                    encoding="utf-8",
                )

                return subprocess.CompletedProcess([], 0, "", "")

            found = {"sdk": root, "ndk": root / "ndk", "jdk": root}

            with (
                mock.patch.object(android, "ROOT", root),
                mock.patch.object(android, "SDL_DIR", root / "sdl"),
                mock.patch.object(android, "missing", return_value=[]),
                mock.patch.object(android, "host_metagen", return_value=root / "metagen"),
                mock.patch.object(android, "host_dir", return_value=host),
                mock.patch.object(android, "environment", return_value={}),
                mock.patch.object(android.subprocess, "run", side_effect=create_project),
            ):
                android.generate_host("x86_64", found)

            gradle = (host / "app" / "build.gradle").read_text(encoding="utf-8")
            self.assertIn("O\\'Brien/CMakeLists.txt')", gradle)
            self.assertIn(f'versionName "{tool_common.project_version()}"', gradle)
            main = host / "app" / "src" / "main"
            sources = main / "java" / android.PACKAGE.replace(".", "/")

            for name in ("EditorActivity.java", "CommandLine.java"):
                self.assertTrue((sources / name).is_file(), name)

            # Listed names keep their case: Gradle reads "assets", and a Windows path check would accept "Assets".
            self.assertIn("assets", os.listdir(main))

            for name in ("Fonts/font.ttf", "Tours/sample.tour.json", "Examples/sample.mtlx"):
                self.assertTrue((main / "assets" / name).is_file(), name)

            manifest = (main / "AndroidManifest.xml").read_text(encoding="utf-8")
            self.assertIn("android.hardware.vulkan.version", manifest)
            self.assertIn("sensorLandscape", manifest)
            self.assertIn("mcc|mnc|touchscreen", manifest)
            strings = (main / "res" / "values" / "strings.xml").read_text(encoding="utf-8")
            self.assertIn('<string name="app_name">PrismLab</string>', strings)


class EditorActivitySourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):  # read here, not when the module loads: a missing file fails these tests, not the whole module
        cls.SOURCE = (android.ROOT / "Platform" / "Android" / "EditorActivity.java").read_text(encoding="utf-8")

    def test_activity_prefers_the_highest_refresh_rate_mode(self):
        self.assertIn("preferredDisplayModeId", self.SOURCE)
        self.assertIn("Build.VERSION_CODES.M", self.SOURCE)
        self.assertIn("getRefreshRate()", self.SOURCE)

    def test_activity_stays_sensor_landscape(self):
        self.assertIn("SCREEN_ORIENTATION_SENSOR_LANDSCAPE", self.SOURCE)
        self.assertIn("sensorLandscape", android.lock_editor_orientation(ManifestOrientationTests.MANIFEST))

    def test_activity_keeps_access_to_picked_documents(self):  # SDL keeps it for a picked folder only
        self.assertIn("onActivityResult", self.SOURCE)
        self.assertIn("takePersistableUriPermission", self.SOURCE)
        self.assertIn("super.onActivityResult(requestCode, resultCode, data)", self.SOURCE)


class EditorHostSourceTests(unittest.TestCase):
    def test_the_back_key_reaches_the_editor(self):
        """SDL leaves Back to the system unless this hint is set, and Android 16 then closes the app without a key event."""

        host = (android.ROOT / "Source" / "Editor" / "EditorHostWindow.cpp").read_text(encoding="utf-8")
        self.assertIn('SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");', host)


class CommandLineSplitTests(unittest.TestCase):
    # one intent extra "args" per case, and the arguments main() gets from it
    CASES = [
        ("--scene showcase", ["--scene", "showcase"]),
        ("  --smoke   ", ["--smoke"]),
        ("--import '/sdcard/My Files/a.mtlx'", ["--import", "/sdcard/My Files/a.mtlx"]),
        ('--open "/sdcard/My Files/it\'s.prismdoc"', ["--open", "/sdcard/My Files/it's.prismdoc"]),
        ('--name "a \\"b\\" c"', ["--name", 'a "b" c']),
        ("a\\ b c\\d", ["a b", "c\\d"]),
        ('--title ""', ["--title", ""]),
        ("'left open", ["left open"]),
        ("   ", []),
    ]

    DRIVER = (
        "package org.prismlab.editor;\n"
        "public class Driver {\n"
        "    public static void main(String[] lines) {\n"
        "        for (String line : lines) {\n"
        '            System.out.println(String.join("\\u0001", CommandLine.split(line)) + "\\u0002"\n'
        "                + CommandLine.split(line).length);\n"
        "        }\n"
        "    }\n"
        "}\n"
    )

    def test_quoted_arguments_stay_whole(self):
        jdk = android.find_jdk()

        if jdk is None:
            self.skipTest("no JDK 17 or 21 here")

        source = android.ROOT / "Platform" / "Android" / "CommandLine.java"
        suffix = ".exe" if os.name == "nt" else ""

        with tempfile.TemporaryDirectory() as folder:
            driver = Path(folder) / "Driver.java"
            driver.write_text(self.DRIVER, encoding="utf-8")
            compile_command = [str(jdk / "bin" / ("javac" + suffix)), "-d", folder, str(source), str(driver)]
            subprocess.run(compile_command, check=True, capture_output=True, text=True)
            run_command = [str(jdk / "bin" / ("java" + suffix)), "-cp", folder, "org.prismlab.editor.Driver"]
            lines = [line for line, _ in self.CASES]
            output = subprocess.run(run_command + lines, check=True, capture_output=True, text=True).stdout

        results = []

        for row in output.splitlines():
            joined, count = row.split("\x02")
            results.append(joined.split("\x01") if int(count) else [])

        self.assertEqual(results, [expected for _, expected in self.CASES])


class WindowSizeTests(unittest.TestCase):
    def test_valid(self):
        self.assertEqual(tool_common.parse_size("1280x720"), "1280x720")

    def test_invalid(self):
        for value in ("", "0x720", "1280x0", "-1x720", "1280X720", "1280x720extra", " 1280x720", "2147483648x1"):
            with self.subTest(value=value), self.assertRaises(argparse.ArgumentTypeError):
                tool_common.parse_size(value)

    def test_launcher_rejects_invalid_and_conflicting_options(self):
        tools = Path(__file__).resolve().parent

        for script, command, required in (("Android.py", "show", []), ("OHOS.py", "app", ["--build", "unused", "--shaders", "unused"])):
            for flags in (["--size", "bad"], ["--size", "1280x720", "--fullscreen"]):
                with self.subTest(script=script, flags=flags):
                    result = subprocess.run(
                        [sys.executable, "-I", str(tools / script), command, *required, *flags], capture_output=True, text=True
                    )
                    self.assertEqual(result.returncode, 2)
                    self.assertIn("error:", result.stderr)


if __name__ == "__main__":
    unittest.main()
