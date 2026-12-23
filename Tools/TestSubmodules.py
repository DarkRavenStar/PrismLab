# Tools/TestSubmodules.py
"""Tests of the locked submodule fetch in Tools/ToolCommon.py and of Tools/Deps.py init, on a throwaway repository with one local
submodule.

Usage: python -I Tools/TestSubmodules.py
No network: the submodule is a second local repository (allowed for these git calls only, through the environment)."""

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.dont_write_bytecode = True

_spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(tool_common)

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
        (folder / "deps.tsv").write_text(f"name\tpath\turl\tcommit\tlicence\n{row}\n", encoding="utf-8")
        (folder / "Tools").mkdir(exist_ok=True)
        shutil.copy(Path(__file__).resolve().with_name("Deps.py"), folder / "Tools" / "Deps.py")
        script = [sys.executable, "-IB", str(folder / "Tools" / "Deps.py"), command]
        return subprocess.run(script, capture_output=True, text=True, timeout=FINISH_SECONDS)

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


if __name__ == "__main__":
    unittest.main()
