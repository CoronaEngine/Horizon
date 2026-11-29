"""Provision tools in the running Python's environment and fail before work."""

from contextlib import contextmanager, ExitStack
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from build_tools import conan_cache, dev, git_tool, ninja_tool, workflow
from build_tools.file_lock import file_lock
from build_tools.paths import REPO_ROOT

TOOLS = ((git_tool, "git", "git version 2.50.0\n"), (ninja_tool, "ninja", "1.13.2\n"))


def make_tool(prefix, name):
    suffix = ".exe" if os.name == "nt" else ""
    subdirectory = "Scripts" if os.name == "nt" else "bin"
    path = prefix / subdirectory / f"{name}{suffix}"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.touch()
    return path


class ProvisioningTests(unittest.TestCase):
    @contextmanager
    def environment(self, module):
        with tempfile.TemporaryDirectory() as temporary, ExitStack() as stack:
            prefix = Path(temporary).resolve() / "venv"
            prefix.mkdir()
            stack.enter_context(patch.object(sys, "prefix", str(prefix)))
            stack.enter_context(patch.object(module.shutil, "which", return_value=None))
            stack.enter_context(patch.dict(os.environ, {"PATH": str(prefix / "empty")}))
            yield prefix

    def test_reuses_tools_from_path_environment_and_cache(self):
        for module, name, version in TOOLS:
            # Git is a system prerequisite (PATH only); Ninja can also come from
            # the environment pip installs into, or from the build directory cache.
            sources = ("path",) if name == "git" else ("path", "environment", "cache")
            for source in sources:
                with self.subTest(tool=name, source=source), self.environment(module) as prefix:
                    executable = make_tool(prefix if source == "environment" else prefix.parent / "external", name)
                    if source == "path":
                        module.shutil.which.return_value = str(executable)
                    with patch.object(module.subprocess, "run", return_value=
                                      subprocess.CompletedProcess([], 0, version)) as run:
                        args = [str(executable)] if source == "cache" else []
                        self.assertEqual(getattr(module, f"ensure_{name}")(*args), executable)
                    run.assert_called_once()
                    self.assertEqual(run.call_args.args[0], [str(executable), "--version"])
                    if source != "path":
                        self.assertEqual(os.environ["PATH"].split(os.pathsep)[0], str(executable.parent))

    def test_installs_missing_ninja_from_pypi(self):
        with self.environment(ninja_tool) as prefix:
            installs = []

            def run(command, **kwargs):
                if command[:4] == [ninja_tool.sys.executable, "-m", "pip", "install"]:
                    installs.append(command)
                    make_tool(prefix, "ninja")
                    return subprocess.CompletedProcess(command, 0)
                return subprocess.CompletedProcess(command, 0, "1.13.2\n")

            with patch.object(ninja_tool.subprocess, "run", side_effect=run):
                executable = ninja_tool.ensure_ninja()

            self.assertEqual(len(installs), 1)
            self.assertEqual(installs[0], [ninja_tool.sys.executable, "-m", "pip", "install",
                                           "--disable-pip-version-check", "--quiet", "ninja>=1.11"])
            self.assertEqual(executable, make_tool(prefix, "ninja").resolve())
            self.assertEqual(os.environ["PATH"].split(os.pathsep)[0], str(executable.parent))

    def test_failed_or_incomplete_installation_is_not_accepted(self):
        for fails in (False, True):
            with self.subTest(fails=fails), self.environment(ninja_tool):
                effect = subprocess.CalledProcessError(9, ["pip"]) if fails else None
                with patch.object(ninja_tool.subprocess, "run", side_effect=effect,
                                  return_value=subprocess.CompletedProcess([], 0, "1.13.2\n")):
                    with self.assertRaisesRegex(RuntimeError,
                                                "exit code 9" if fails else "not usable"):
                        ninja_tool.ensure_ninja()

    def test_missing_git_is_not_installed(self):
        with self.environment(git_tool):
            with patch.object(git_tool.subprocess, "run") as run:
                with self.assertRaisesRegex(RuntimeError, "Git was not found on PATH"):
                    git_tool.ensure_git()
            run.assert_not_called()

    def test_waiter_rechecks_tool_before_installing(self):
        with self.environment(ninja_tool) as prefix:
            @contextmanager
            def installed_while_waiting(path, timeout=600):
                make_tool(prefix, "ninja")
                yield

            with patch.object(ninja_tool, "file_lock", installed_while_waiting), \
                    patch.object(ninja_tool.subprocess, "run", return_value=
                                 subprocess.CompletedProcess([], 0, "1.13.2\n")) as run:
                ninja_tool.ensure_ninja()
            # Only the version probe ran: the waiter found the tool and skipped pip.
            run.assert_called_once()
            self.assertEqual(run.call_args.args[0][-1], "--version")

    def test_unrunnable_tools_are_rejected(self):
        for module, name, _ in TOOLS:
            for error in (OSError("broken"), subprocess.TimeoutExpired(name, 30)):
                with self.subTest(tool=name, error=error), self.environment(module) as prefix:
                    make_tool(prefix, name)
                    with patch.object(module.subprocess, "run", side_effect=error):
                        self.assertIsNone(getattr(module, f"find_{name}")(prefix))

    def test_ninja_rejects_wrong_version_output(self):
        for value, accepted in (("1.13.2\n", True), ("1.13.2.git\n", True),
                                ("cmake version 4.0.3\n", False), ("", False), ("1.2\nnoise", False)):
            with self.subTest(value=value), patch.object(ninja_tool.subprocess, "run", return_value=
                                                        subprocess.CompletedProcess([], 0, value)):
                self.assertEqual(ninja_tool.probe_ninja("ninja"), accepted)

    def test_environment_lock_excludes_another_process_and_releases(self):
        script = (
            "import sys\nfrom pathlib import Path\n"
            "from build_tools.file_lock import file_lock\n"
            "try:\n with file_lock(Path(sys.argv[1]), timeout=0.1): pass\n"
            "except RuntimeError:\n sys.exit(7)\n"
        )
        with tempfile.TemporaryDirectory() as temporary:
            prefix = Path(temporary)
            command = [sys.executable, "-B", "-c", script, str(prefix / "horizon-tools.lock")]
            with file_lock(prefix / "horizon-tools.lock"):
                result = subprocess.run(command, cwd=REPO_ROOT, capture_output=True, timeout=15)
                self.assertEqual(result.returncode, 7, result.stderr)
            result = subprocess.run(command, cwd=REPO_ROOT, capture_output=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stderr)


class CommandBoundaryTests(unittest.TestCase):
    def test_build_commands_prepare_tools_before_work(self):
        for command in ("install", "_bootstrap", "configure", "build", "build-fast", "rebuild", "update"):
            for tool in ("git", "ninja"):
                with self.subTest(command=command, tool=tool), ExitStack() as stack:
                    stack.enter_context(patch.object(dev, "ensure_git"))
                    stack.enter_context(patch.object(dev, "ensure_ninja"))
                    stack.enter_context(patch.object(dev, f"ensure_{tool}", side_effect=RuntimeError("tool failed")))
                    operations = [stack.enter_context(patch.object(dev, name)) for name in
                                  ("install", "cmake_configure", "cmake_build", "safe_remove")]
                    with self.assertRaisesRegex(RuntimeError, "tool failed"):
                        dev.execute(dev.create_parser().parse_args([command]))
                    for operation in operations:
                        operation.assert_not_called()

    def test_status_only_prepares_git_and_clean_needs_neither(self):
        for command in ("status", "clean"):
            with self.subTest(command=command), patch.object(dev, "ensure_git") as git, \
                    patch.object(dev, "ensure_ninja") as ninja, patch.object(dev, "run_command"), \
                    patch.object(dev, "clean_repo"):
                dev.execute(dev.create_parser().parse_args([command]))
            self.assertEqual(git.call_count, int(command == "status"))
            ninja.assert_not_called()

    def test_cache_update_prepares_both_tools_before_install(self):
        calls = Mock()
        with patch.object(conan_cache, "ensure_git", calls.git), \
                patch.object(conan_cache, "ensure_ninja", calls.ninja), \
                patch.object(conan_cache, "conan_install", calls.install):
            conan_cache.update_cache(conan_cache.create_parser().parse_args(["update", "fmt/12.1.0"]))
        self.assertEqual([call[0] for call in calls.mock_calls], ["git", "ninja", "install"])

    def test_build_repairs_stale_ninja_before_starting(self):
        for working in (False, True):
            with self.subTest(working=working), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                directory = workflow.build_dir(root, "Debug", "core")
                directory.mkdir(parents=True)
                (directory / "CMakeCache.txt").write_text(
                    "CMAKE_GENERATOR:INTERNAL=Ninja Multi-Config\nCMAKE_MAKE_PROGRAM:FILEPATH=cached-ninja\n")
                calls = Mock()
                with patch.object(workflow, "probe_ninja", return_value=working), \
                        patch.object(workflow, "write_cmake_build_environment", calls.save), \
                        patch.object(workflow, "cmake_configure", calls.configure), \
                        patch.object(workflow, "load_conan_build_environment", return_value={}), \
                        patch.object(workflow, "run_command", calls.build):
                    workflow.cmake_build(root, "Debug", ["horizon-tests"], "core")
                self.assertEqual([call[0] for call in calls.mock_calls],
                                 ["build"] if working else ["save", "configure", "build"])
                self.assertEqual(workflow.cached_ninja(root, "Debug", "core"), "cached-ninja")


if __name__ == "__main__":
    unittest.main()
