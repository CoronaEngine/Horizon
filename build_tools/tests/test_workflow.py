from __future__ import annotations

import json
import locale
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from build_tools.paths import REPO_ROOT

from build_tools import dev, workflow as workflow_module
from build_tools.workflow import (
    DEFAULT_TARGET_FAMILY,
    _cmake_bracket,
    _environment_value,
    _parse_json_environment,
    _set_environment_value,
    build_dir,
    configuration_slug,
    preset_name,
    safe_remove,
    target_family_slug,
)
from build_tools.dev import feature_cmake_options, target_family_for_target, target_family_for_targets


class WorkflowTests(unittest.TestCase):
    def test_build_tool_uses_configured_environment_and_preserves_arguments(self) -> None:
        launcher = REPO_ROOT / "build_tools/scripts/run_build_tool.py"
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            environment = root / "build environment.json"
            environment.write_text(json.dumps({'LIB': 'configured;libraries'}), encoding="utf-8")
            probe = root / "probe.py"
            probe.write_text(
                "import os, sys\n"
                "assert os.environ['LIB'] == 'configured;libraries'\n"
                "assert sys.argv[1:] == ['space in argument', 'semi;colon', 'quote\\\"value', 'trailing\\\\', 'close]=]bracket']\n"
                "print('configured environment reached build tool')\n", encoding="utf-8")
            result = subprocess.run(
                [sys.executable, str(launcher), str(environment), "", sys.executable, str(probe),
                 "space in argument", "semi;colon", 'quote"value', "trailing\\", "close]=]bracket"],
                env={**os.environ, "LIB": "stale-ide-libraries"}, capture_output=True,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(b"configured environment reached build tool", result.stdout + result.stderr)

    @unittest.skipUnless(sys.platform == "win32", "MSVC output encoding is Windows-specific")
    def test_build_tool_normalizes_includes_without_hiding_compiler_failure(self) -> None:
        launcher = REPO_ROOT / "build_tools/scripts/run_build_tool.py"
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            environment = root / "environment.json"
            environment.write_text("{}", encoding="utf-8")
            prefix_text = "注意: 包含文件:  "
            try:
                prefix_text.encode(locale.getencoding())
            except UnicodeEncodeError:
                prefix_text = "Hinweis: Einlesen der Datei:  "
            prefix = prefix_text.encode("utf-8").hex()
            probe = root / "compiler.py"
            probe.write_text(
                "import ctypes, sys\n"
                "cp = ctypes.windll.kernel32.GetConsoleOutputCP() or ctypes.windll.kernel32.GetACP()\n"
                f"sys.stdout.buffer.write(({prefix_text!r} + ' D:/project/header.h\\n').encode(f'cp{{cp}}'))\n"
                "print('error C2146: intentional failure', file=sys.stderr)\n"
                "sys.exit(2)\n", encoding="utf-8")
            for flags in (0, subprocess.CREATE_NO_WINDOW):
                with self.subTest(no_console=bool(flags)):
                    result = subprocess.run(
                        [sys.executable, str(launcher), str(environment), prefix, sys.executable, str(probe)],
                        capture_output=True, creationflags=flags,
                    )
                    output = result.stdout + result.stderr
                    self.assertEqual(result.returncode, 2)
                    self.assertIn(b"Note: including file: D:/project/header.h", output)
                    self.assertIn(b"error C2146: intentional failure", output)

    def test_json_environment_is_parsed_without_losing_values(self) -> None:
        environment = _parse_json_environment(
            '{"PATH": "/usr/bin", "TOKEN": "left=right", "MULTILINE": "a\\nb"}'
        )
        self.assertEqual(environment["TOKEN"], "left=right")
        self.assertEqual(environment["MULTILINE"], "a\nb")

    def test_ci_builds_submodules_without_conan(self) -> None:
        for relative in (
            ".github/workflows/core-tests.yml",
            ".github/workflows/hardware-tests.yml",
            ".github/workflows/function-corrector.yml",
        ):
            with self.subTest(workflow=relative):
                workflow = (REPO_ROOT / relative).read_text(encoding="utf-8")
                self.assertNotIn("conan", workflow.casefold())
                self.assertIn("submodules: recursive", workflow)
        workflow = (REPO_ROOT / ".github/workflows/core-tests.yml").read_text(encoding="utf-8")
        for runner in ("windows-latest", "ubuntu-latest", "macos-latest"):
            self.assertIn(runner, workflow)

    def test_configuration_paths_are_per_configuration_and_target_family(self) -> None:
        root = Path("C:/repo")
        self.assertEqual(configuration_slug("RelWithDebInfo"), "relwithdebinfo")
        self.assertEqual(
            build_dir(root, "MinSizeRel"),
            root / "build" / DEFAULT_TARGET_FAMILY / "minsizerel",
        )
        self.assertEqual(
            build_dir(root, "Debug", "ocarina-tests"),
            root / "build" / "ocarina-tests" / "debug",
        )
        self.assertEqual(preset_name("core", "RelWithDebInfo"), "core-relwithdebinfo")

    def test_unknown_configuration_is_rejected(self) -> None:
        with self.assertRaises(ValueError):
            configuration_slug("Profile")
        with self.assertRaises(ValueError):
            target_family_slug("everything")

    def test_target_families_match_cmake_targets(self) -> None:
        self.assertEqual(target_family_for_target("Horizon"), "engine")
        self.assertEqual(target_family_for_target("HorizonPackageArtifacts"), "engine")
        for target in (
            "HorizonExamples", "OcarinaRasterizationExample", "OcarinaRasterReadbackBenchmark", "OcarinaRasterScene"
        ):
            with self.subTest(target=target):
                self.assertEqual(target_family_for_target(target), "examples")
        self.assertEqual(target_family_for_target("horizon-test-hardware"), "engine")
        self.assertEqual(target_family_for_targets(["HorizonExamples", "horizon-tests"]), "examples")
        self.assertEqual(target_family_for_targets(["HorizonExamples", "horizon-test-hardware"]), "examples")
        self.assertEqual(target_family_for_targets(["horizon-tests", "horizon-test-hardware"]), "engine")
        self.assertEqual(target_family_for_target("ocarina-native"), "ocarina")
        self.assertEqual(target_family_for_target("ocarina-shader-assets"), "ocarina")
        self.assertEqual(target_family_for_targets(["ocarina-tests", "test-runtime-indirect-draw"]), "ocarina-tests")
        for target in ("ocarina-trace-mode-tests", "test-trace-modes"):
            self.assertEqual(target_family_for_target(target), "ocarina-tests")
            self.assertEqual(feature_cmake_options(targets=[target]), ["-DHORIZON_BUILD_TRACE_MODE_TESTS=ON"])
        self.assertEqual(feature_cmake_options(targets=["ocarina-tests"]), [])
        self.assertEqual(target_family_for_target("test-core-parsetype"), "ocarina-tests")
        self.assertEqual(target_family_for_target("horizon-hotfix-build-cmake"), "core")
        self.assertEqual(target_family_for_targets(["test-core-parsetype"]), "ocarina-tests")
        self.assertEqual(target_family_for_targets(["HorizonExamples", "ocarina-native"]), "examples")
        with self.assertRaises(ValueError):
            target_family_for_targets(["HorizonExamples", "test-core-parsetype"])

    def test_hotfix_targets_infer_the_core_build_on_every_platform(self) -> None:
        targets = ["horizon-hotfix", "horizon-hotfix-build-cmake", "horizon-hotfix-process-posix",
                   "horizon-hotfix-process-windows", "horizon-hotfix-runtime-fixture",
                   "horizon-test-hotfix-runtime"]
        for platform in ("win32", "linux", "darwin"):
            with self.subTest(platform=platform), patch.object(dev.sys, "platform", platform):
                self.assertEqual(target_family_for_targets(targets), "core")

    def test_retired_vision_hotfix_family_is_rejected(self) -> None:
        with self.assertRaises(ValueError):
            target_family_slug("vision-hotfix")

    def test_build_commands_keep_all_requested_targets(self):
        for command in ("build", "build-fast", "rebuild"):
            with self.subTest(command=command), patch.object(dev, "install"), \
                    patch.object(dev, "ensure_git"), patch.object(dev, "ensure_ninja"), \
                    patch.object(dev, "write_build_environment"), \
                    patch.object(dev, "cmake_configure"), patch.object(dev, "safe_remove"), \
                    patch.object(dev, "cmake_build") as build:
                dev.execute(dev.create_parser().parse_args([command, "ocarina-core", "ocarina-math"]))
                self.assertEqual(build.call_args.args[2], ["ocarina-core", "ocarina-math"])

    def test_feature_flags_become_cmake_cache_options(self) -> None:
        self.assertEqual(
            feature_cmake_options(["&:with_ocarina=True", "&:with_ocarina_tests=True", "&:with_tests=True"]),
            ["-DHORIZON_BUILD_OCARINA=ON", "-DHORIZON_BUILD_OCARINA_TESTS=ON", "-DHORIZON_BUILD_TESTS=ON"],
        )
        self.assertEqual(feature_cmake_options(), [])

    def test_install_prepares_slang_only_for_ocarina(self) -> None:
        for family in workflow_module.TARGET_FAMILIES:
            for extra in ([], ["&:with_ocarina=True"]):
                with self.subTest(family=family, extra=extra), \
                        patch.object(dev, "ensure_submodules") as submodules, \
                        patch.object(dev, "ensure_binary_dependencies") as binaries, \
                        patch.object(dev, "write_build_environment") as environment:
                    dev.install("Debug", family, extra_options=extra)
                    submodules.assert_called_once_with(REPO_ROOT)
                    if family in {"engine", "core"} and not extra:
                        binaries.assert_not_called()
                    else:
                        binaries.assert_called_once_with(REPO_ROOT)
                    environment.assert_called_once_with(REPO_ROOT, "Debug", family)

    def test_configure_forwards_feature_options_and_marks_bootstrap(self) -> None:
        with patch.object(workflow_module, "run_command") as run:
            workflow_module.cmake_configure(REPO_ROOT, "Debug", "core", ["-DHORIZON_BUILD_OCARINA=ON"])
        self.assertEqual(
            run.call_args.args[0],
            ("cmake", "--preset", "core-debug", "-DHORIZON_BUILD_OCARINA=ON"),
        )
        self.assertEqual(run.call_args.kwargs["env"][workflow_module.BOOTSTRAP_ENV], "1")

    def test_cmake_bracket_handles_embedded_delimiter(self) -> None:
        self.assertEqual(_cmake_bracket("a]]b"), "[=[a]]b]=]")

    def test_environment_keys_are_merged_case_insensitively(self) -> None:
        environment = {"PATH": "old", "Path": "duplicate", "OTHER": "value"}
        _set_environment_value(environment, "Path", "with-msvc")
        self.assertEqual(_environment_value(environment, "PATH"), "with-msvc")
        self.assertEqual(sum(key.casefold() == "path" for key in environment), 1)

    def test_safe_remove_refuses_outside_repository(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "repo"
            root.mkdir()
            with self.assertRaises(RuntimeError):
                safe_remove(root, root.parent)


if __name__ == "__main__":
    unittest.main()
