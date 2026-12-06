import argparse
import unittest
import subprocess
import sys
from pathlib import Path

import window_size


class WindowSizeTests(unittest.TestCase):
    def test_valid(self):
        self.assertEqual(window_size.parse_size("1280x720"), "1280x720")

    def test_invalid(self):
        for value in ("", "0x720", "1280x0", "-1x720", "1280X720", "1280x720extra",
                      " 1280x720", "2147483648x1"):
            with self.subTest(value=value), self.assertRaises(argparse.ArgumentTypeError):
                window_size.parse_size(value)

    def test_launcher_rejects_invalid_and_conflicting_options(self):
        tools = Path(__file__).resolve().parent
        for script, command, required in (("android.py", "show", []),
                                          ("ohos.py", "app", ["--build", "unused", "--shaders", "unused"])):
            for flags in (["--size", "bad"], ["--size", "1280x720", "--fullscreen"]):
                with self.subTest(script=script, flags=flags):
                    result = subprocess.run([sys.executable, "-I", str(tools / script), command, *required, *flags],
                                            capture_output=True, text=True)
                    self.assertEqual(result.returncode, 2)
                    self.assertIn("error:", result.stderr)


if __name__ == "__main__":
    unittest.main()
