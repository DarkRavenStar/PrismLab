# tools/test_android.py
# Focused tests for Android render output cleanup and timeouts.
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import android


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

    def test_render_timeout_depends_on_gpu_mode(self):
        self.assertEqual(android.render_timeout_seconds("host"), 120)
        self.assertEqual(android.render_timeout_seconds("swiftshader_indirect"), 300)
        self.assertEqual(android.render_timeout_seconds("SWIFTSHADER"), 300)

    def test_failed_stdout_cleanup_prevents_launch(self):
        with mock.patch.object(android, "adb", side_effect=[(0, ""), (1, "permission denied")]) as adb:
            exit_code, output = android.render_app_run({}, "emulator-5554", "caps", "--caps")
        self.assertIsNone(exit_code)
        self.assertIn("output cleanup failed: permission denied", output)
        self.assertEqual(adb.call_count, 2)

    def test_successful_run_reads_fresh_output(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            with mock.patch.object(android, "RENDER_LOG_DIR", Path(temporary_directory)), \
                    mock.patch.object(android, "adb", side_effect=[(0, ""), (0, ""), (0, "Starting"), (0, "EXIT=0\n")]), \
                    mock.patch.object(android.time, "sleep"):
                exit_code, output = android.render_app_run({}, "emulator-5554", "caps", "--caps")
            self.assertEqual(exit_code, 0)
            self.assertEqual(output, "EXIT=0\n")
            self.assertEqual((Path(temporary_directory) / "run-caps.txt").read_text(encoding="utf-8"), output)


if __name__ == "__main__":
    unittest.main()
