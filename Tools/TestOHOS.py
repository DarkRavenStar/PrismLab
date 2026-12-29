# Tools/TestOHOS.py
# Focused tests for OpenHarmony/HarmonyOS ABI selection and app packing.
import contextlib
import io
import os
import re
import stat
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import OHOS as ohos  # noqa: E402

tool_common = ohos.tool_common  # the module OHOS.py calls, so a mock of it is seen there

TRIPLES = {"arm64-v8a": "aarch64-linux-ohos", "x86_64": "x86_64-linux-ohos"}


def touch(path, text=""):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def write_elf(path, abi):
    machines = {"x86_64": 62, "arm64-v8a": 183}
    header = bytearray(20)
    header[:6] = b"\x7fELF\x02\x01"
    header[18:20] = machines[abi].to_bytes(2, "little")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(header)


class OHOSLibraryTests(unittest.TestCase):
    def test_elf_machine_must_match_abi(self):
        with tempfile.TemporaryDirectory() as folder:
            library = Path(folder) / "lib.so"

            for abi, other in (("x86_64", "arm64-v8a"), ("arm64-v8a", "x86_64")):
                write_elf(library, abi)
                ohos.check_elf_abi(library, abi)

                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    ohos.check_elf_abi(library, other)

            library.write_bytes(b"short")

            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                ohos.check_elf_abi(library, "x86_64")


class OHOSTemplateTests(unittest.TestCase):
    MODULE = '{\n  "module": {\n    "name": "entry",\n    "abilities": [],\n    "extensionAbilities": [ { "name": "Backup" } ]\n  }\n}\n'

    def test_the_api_version_is_read(self):
        self.assertEqual(ohos.sdk_api_version('{ "apiVersion": "12" }'), "12")

    def test_a_package_file_without_the_api_version_stops_with_a_message(self):
        errors = io.StringIO()

        with contextlib.redirect_stderr(errors), self.assertRaises(SystemExit):
            ohos.sdk_api_version('{ "version": "5.0" }')

        self.assertIn("apiVersion", errors.getvalue())

    def test_the_extension_abilities_are_cut_off(self):
        cut = ohos.module_without_extension_abilities(self.MODULE)
        self.assertNotIn("extensionAbilities", cut)
        self.assertIn('"abilities": []', cut)
        self.assertTrue(cut.rstrip().endswith("}\n}") or cut.endswith("  }\n}\n"))

    def test_a_template_without_extension_abilities_stops_with_a_message(self):
        plain = '{ "module": { "name": "entry" } }\n'
        errors = io.StringIO()

        with contextlib.redirect_stderr(errors), self.assertRaises(SystemExit):
            ohos.module_without_extension_abilities(plain)

        self.assertIn("extensionAbilities", errors.getvalue())

    def test_invalid_device_exit_code_stops_with_a_message(self):
        device = mock.Mock()
        device.shell.return_value = "output\nEXITCODE=truncated"
        errors = io.StringIO()

        with contextlib.redirect_stderr(errors), self.assertRaises(SystemExit):
            ohos.run_render(device, "")

        self.assertIn("invalid exit code", errors.getvalue())


class OHOSAbiTests(unittest.TestCase):
    def setUp(self):
        temporary_directory = tempfile.TemporaryDirectory()
        self.addCleanup(temporary_directory.cleanup)
        self.build = Path(temporary_directory.name)

    def write_cache(self, abi):
        touch(self.build / "CMakeCache.txt", f"OHOS_ARCH:STRING={abi}\n")

    def assert_fails(self, explicit_abi, *expected):
        errors = io.StringIO()

        with contextlib.redirect_stderr(errors), self.assertRaises(SystemExit):
            ohos.detect_abi(self.build, explicit_abi)

        for text in expected:
            self.assertIn(text, errors.getvalue())

    def test_abi_comes_from_cmake_cache(self):
        for abi in TRIPLES:
            self.write_cache(abi)
            self.assertEqual(ohos.detect_abi(self.build), abi)

    def test_default_is_x86_64(self):
        self.assertEqual(ohos.detect_abi(self.build), "x86_64")
        touch(self.build / "CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Debug\n")
        self.assertEqual(ohos.detect_abi(self.build), "x86_64")

    def test_explicit_abi(self):
        self.assertEqual(ohos.detect_abi(self.build, "arm64-v8a"), "arm64-v8a")
        self.write_cache("arm64-v8a")
        self.assertEqual(ohos.detect_abi(self.build, "arm64-v8a"), "arm64-v8a")

    def test_explicit_abi_must_match_cache(self):
        self.write_cache("arm64-v8a")
        self.assert_fails("x86_64", "x86_64", "arm64-v8a", "does not match")

    def test_unsupported_abi_fails(self):
        self.assert_fails("mips", "unsupported", "mips")
        self.write_cache("armeabi-v7a")
        self.assert_fails(None, "unsupported", "armeabi-v7a")

    def test_paths(self):
        root = Path("root")

        for abi, triple in TRIPLES.items():
            self.assertEqual(ohos.cxx_shared_path(root, abi), root / "llvm" / "lib" / triple / "libc++_shared.so")
            self.assertEqual(ohos.app_libs_dir(root, abi), root / "entry" / "libs" / abi)


class OHOSPackTests(unittest.TestCase):
    def check_pack(self, abi):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            build, shaders, sdk, work = root / "Build", root / "shaders", root / "sdk" / "native", root / "work"
            sdl, deveco = root / "SDL", root / "deveco"
            work.mkdir()
            deveco.mkdir()

            template = sdl / "openharmony-project"

            touch(
                template / "entry/src/main/module.json5",
                '{\n  "module": {\n    "deviceTypes": ["phone"],\n    "orientation": "landscape",\n    "extensionAbilities": []\n  }\n}\n',
            )

            touch(template / "entry/src/main/cpp/types/libSDL3/Index.d.ts", "provideArkTSObjects: (a: Object) => void;\n")

            for folder in ("AppScope", "hvigor"):
                (template / folder).mkdir()

            touch(build / "CMakeCache.txt", f"OHOS_ARCH:STRING={abi}\nSDL3_SOURCE_DIR:STATIC={sdl.as_posix()}\n")
            write_elf(build / "Bin/libmain.so", abi)
            write_elf(build / "sdl/libSDL3.so", abi)

            for folder in ("Fonts", "Tours"):
                touch(build / "Bin" / folder / "file")

            # What the shader build keeps beside the blobs for its own next run: the stamp names this machine's DXC and checkout.
            for name in ("shader.spv", "compile_shaders.stamp", "compile_shaders.outputs", "shader.spv.part"):
                touch(shaders / name)

            touch(sdk.parent / "toolchains/oh-uni-package.json", '{ "apiVersion": "20" }')

            for triple in TRIPLES.values():
                write_elf(sdk / "llvm/lib" / triple / "libc++_shared.so", next(key for key, value in TRIPLES.items() if value == triple))

            stripped = {}  # output -> input of every llvm-strip call

            def fake_run(command, **keywords):
                if command[1] == "-o":
                    output = Path(command[2])
                    self.assertTrue(output.parent.is_dir())
                    stripped[output] = Path(command[3])
                else:  # hvigor
                    touch(keywords["cwd"] / "entry/build/entry-unsigned.hap")

                return mock.Mock(returncode=0, stdout="", stderr="")

            # The SDK link is faked too: nothing outside the temporary folder is created.
            link = mock.patch("_winapi.CreateJunction") if os.name == "nt" else mock.patch.object(Path, "symlink_to")
            remove = mock.patch.object(ohos.os, "rmdir") if os.name == "nt" else mock.patch.object(Path, "unlink")
            environment = {"PRISMLAB_DEVECO": str(deveco), "PRISMLAB_OHOS_SWIFTSHADER": ""}

            with (
                mock.patch.dict(os.environ, environment),
                mock.patch.object(ohos.subprocess, "run", side_effect=fake_run),
                mock.patch.object(tool_common, "generate_preview_cache") as generate,
                link,
                remove,
            ):
                hap = ohos.pack(build, shaders, sdk, work)

            project = work / "project"
            libraries = project / "entry/libs" / abi
            rawfile = project / "entry/src/main/resources/rawfile"
            self.assertTrue((rawfile / "Examples/02_GlossyCarPaint.mtlx").is_file())
            self.assertTrue((rawfile / "Models/Bundled.txt").is_file())
            self.assertTrue((rawfile / "Models/FlightHelmet_1k.glb").is_file())
            self.assertTrue((rawfile / "Models/Courtyard.exr").is_file())
            self.assertTrue(hap.is_file())
            cmake = (ohos.tool_common.ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
            version = re.search(r"project\(prismlab VERSION ([0-9.]+)", cmake)[1]
            self.assertIn(f'"versionName": "{version}"', (project / "AppScope/app.json5").read_text(encoding="utf-8"))
            self.assertEqual(sorted(os.listdir(rawfile / "Shaders")), ["shader.spv"])
            generate.assert_called_once()
            self.assertTrue(libraries.is_dir())
            self.assertEqual([p.name for p in (project / "entry/libs").iterdir()], [abi])

            self.assertEqual(
                stripped,
                {
                    libraries / "libmain.so": build / "Bin/libmain.so",
                    libraries / "libSDL3.so": build / "sdl/libSDL3.so",
                    libraries / "libc++_shared.so": sdk / "llvm/lib" / TRIPLES[abi] / "libc++_shared.so",
                },
            )

    def test_pack_arm64(self):
        self.check_pack("arm64-v8a")

    def test_pack_x86_64(self):
        self.check_pack("x86_64")


def try_make_link(link, target):
    """A real link (a junction on Windows) for a test, or a skip where the host does not allow one."""

    try:
        return ohos.make_sdk_link(link, target)
    except OSError as error:
        raise unittest.SkipTest(f"links are not allowed here: {error}")


class OHOSSdkLinkTests(unittest.TestCase):
    def test_a_link_made_here_is_removed_without_touching_its_target(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            target, link = root / "sdk", root / "work" / "20"
            touch(target / "native" / "file.txt", "kept")
            link.parent.mkdir()
            self.assertTrue(try_make_link(link, target))
            self.assertTrue((link / "native" / "file.txt").is_file())
            ohos.remove_sdk_link(link)
            self.assertFalse(os.path.lexists(link))
            self.assertEqual((target / "native" / "file.txt").read_text(encoding="utf-8"), "kept")

    def test_a_folder_that_was_there_is_left_alone(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            existing = root / "20"
            existing.mkdir()
            self.assertFalse(ohos.make_sdk_link(existing, root))
            self.assertTrue(existing.is_dir())

    def test_a_dangling_link_that_was_there_is_left_alone_not_a_crash(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            missing, link = root / "moved-sdk", root / "20"

            try:
                os.symlink(missing, link, target_is_directory=True)
            except OSError as error:
                self.skipTest(f"symbolic links are not allowed here: {error}")

            self.assertFalse(link.exists())  # a dangling link does not exist as a target, but it is still there
            self.assertFalse(ohos.make_sdk_link(link, root))
            self.assertTrue(os.path.lexists(link))


class PreviewCacheDestinationTests(unittest.TestCase):
    def make_inputs(self, root):
        shaders = root / "shaders"
        touch(shaders / "a.spv")
        tool = root / "tool" / "PrismLabPreviewCache"
        touch(tool, "x")

        return shaders, tool

    def fake_run(self, command, **keywords):
        touch(Path(command[1]) / "cache.bin")

        return mock.Mock(returncode=0)

    def test_a_destination_that_holds_the_shaders_is_refused(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            shaders, tool = self.make_inputs(root)

            with self.assertRaises(SystemExit):
                tool_common.generate_preview_cache(shaders, shaders, tool)

            self.assertTrue((shaders / "a.spv").is_file())

    def test_repository_destination_is_refused(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            shaders, tool = self.make_inputs(Path(temporary_directory))

            with self.assertRaises(SystemExit):
                tool_common.generate_preview_cache(shaders, tool_common.ROOT, tool)

    def test_a_destination_that_is_a_link_loses_only_the_link(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            shaders, tool = self.make_inputs(root)
            elsewhere = root / "elsewhere"
            touch(elsewhere / "precious.txt", "keep")
            destination = root / "cache"
            try_make_link(destination, elsewhere)

            with mock.patch.object(tool_common.subprocess, "run", side_effect=self.fake_run):
                tool_common.generate_preview_cache(shaders, destination, tool)

            self.assertEqual((elsewhere / "precious.txt").read_text(encoding="utf-8"), "keep")
            self.assertFalse((elsewhere / "cache.bin").exists())
            self.assertTrue((destination / "cache.bin").is_file())
            self.assertFalse(tool_common.is_link(destination))

    def test_a_destination_that_is_a_link_to_a_file_loses_only_the_link(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            shaders, tool = self.make_inputs(root)
            precious = root / "precious.txt"
            touch(precious, "keep")
            destination = root / "cache"

            try:
                os.symlink(precious, destination)
            except OSError as error:
                self.skipTest(f"symbolic links are not allowed here: {error}")

            with mock.patch.object(tool_common.subprocess, "run", side_effect=self.fake_run):
                tool_common.generate_preview_cache(shaders, destination, tool)

            self.assertEqual(precious.read_text(encoding="utf-8"), "keep")
            self.assertTrue((destination / "cache.bin").is_file())

    def test_a_folder_link_is_removed_as_a_folder_and_a_file_link_as_a_file(self):
        for is_directory in (True, False):
            with (
                mock.patch.object(tool_common, "is_directory_link", return_value=is_directory),
                mock.patch.object(tool_common.os, "rmdir") as rmdir,
                mock.patch.object(tool_common.os, "unlink") as unlink,
            ):
                tool_common.remove_link("link")

            self.assertEqual((rmdir.call_count, unlink.call_count), (1, 0) if is_directory else (0, 1))

    def test_a_link_the_system_will_not_remove_stops_with_a_message(self):
        with mock.patch.object(tool_common.os, "unlink", side_effect=PermissionError("denied")):
            with mock.patch.object(tool_common, "is_directory_link", return_value=False):
                with self.assertRaises(SystemExit) as stop:
                    tool_common.remove_link("link")

        self.assertIn("cannot remove the link link", str(stop.exception))

    @unittest.skipUnless(os.name == "nt", "the file attributes of a link are a Windows matter")
    def test_a_directory_attribute_on_the_link_makes_it_a_folder_link(self):
        reparse = stat.FILE_ATTRIBUTE_REPARSE_POINT

        for attributes, wanted in ((stat.FILE_ATTRIBUTE_DIRECTORY | reparse, True), (reparse, False)):
            with mock.patch.object(tool_common.os, "lstat", return_value=mock.Mock(st_file_attributes=attributes)):
                self.assertEqual(tool_common.is_directory_link("link"), wanted)

    def test_a_plain_destination_is_emptied_and_filled(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            root = Path(temporary_directory)
            shaders, tool = self.make_inputs(root)
            destination = root / "cache"
            touch(destination / "old.bin")

            with mock.patch.object(tool_common.subprocess, "run", side_effect=self.fake_run):
                tool_common.generate_preview_cache(shaders, destination, tool)

            self.assertFalse((destination / "old.bin").exists())
            self.assertTrue((destination / "cache.bin").is_file())


if __name__ == "__main__":
    unittest.main()
