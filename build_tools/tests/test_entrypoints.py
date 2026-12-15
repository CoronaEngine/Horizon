"""Public entry points, profile selection and command boundaries."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from build_tools import workflow
from build_tools.paths import REPO_ROOT


class EntryPointTests(unittest.TestCase):
    def test_raster_pairs_share_stage_outputs_and_track_only_their_inputs(self):
        cmake, ninja = shutil.which("cmake"), shutil.which("ninja")
        if not cmake or not ninja:
            self.skipTest("CMake and Ninja required")
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for name in ("shared.vert", "first.frag", "second.hlsl", "compute.slang"):
                (root / name).touch()
            (root / "consumer.h").write_text('#include SLANG(shared.vert)\n#include SLANG(compute.slang)\n')
            module = (REPO_ROOT / "build_tools/cmake/HeliconShaderCompile.cmake").as_posix()
            (root / "CMakeLists.txt").write_text(
                'cmake_minimum_required(VERSION 4.0)\nproject(PairedShaders NONE)\n'
                'set(HORIZON_SHADER_COMPILE_SCRIPTS_EXECUTABLE "${CMAKE_COMMAND}")\n'
                f'include("{module}")\n'
                'add_library(consumer OBJECT consumer.h)\nset_target_properties(consumer PROPERTIES LINKER_LANGUAGE C)\n'
                'helicon_compile_shaders(consumer OUTPUT_DIR generated RASTER_PAIRS\n'
                '    first.hpp shared.vert first.frag\n    second.hpp shared.vert second.hlsl)\n')
            build = root / "build"
            subprocess.run([cmake, "-S", str(root), "-B", str(build), "-G", "Ninja",
                            f"-DCMAKE_MAKE_PROGRAM={ninja}"], check=True, capture_output=True, timeout=30)

            for target, expected_stages, expected_pairs, expected_standalone in (
                    ("consumer_shaders", 3, 2, 1), ("generated/first.hpp", 2, 1, 0),
                    ("generated/second.hpp", 2, 1, 0)):
                with self.subTest(target=target):
                    result = subprocess.run([ninja, "-C", str(build), "-t", "commands", target],
                                            check=True, capture_output=True, text=True, timeout=30)
                    commands = result.stdout.splitlines()
                    self.assertEqual(sum(" -module-output " in line for line in commands), expected_stages)
                    self.assertEqual(sum(" -raster-pair " in line for line in commands), expected_pairs)
                    self.assertEqual(sum(" -l slang " in line and " -module-output " not in line
                                         for line in commands), expected_standalone)
                    self.assertEqual(any(" -l glsl " in line for line in commands), target != "generated/second.hpp")
                    self.assertEqual(any(" -l hlsl " in line for line in commands), target != "generated/first.hpp")

    def test_scripts_work_outside_the_repository(self):
        with tempfile.TemporaryDirectory() as temporary:
            result = subprocess.run(
                [sys.executable, "-B", str(REPO_ROOT / "build_tools/dev.py"), "--help"],
                cwd=temporary, capture_output=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(b"usage:", result.stdout)

    def test_root_presets_are_loadable_and_have_no_old_aliases(self):
        cmake = shutil.which("cmake")
        if not cmake:
            self.skipTest("CMake required")
        result = subprocess.run([cmake, "--list-presets", "-S", str(REPO_ROOT)],
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for family in workflow.TARGET_FAMILIES:
            for config in workflow.CONFIGURATIONS:
                self.assertIn(f'"{family}-{config.lower()}"', result.stdout)
        for config in workflow.CONFIGURATIONS:
            self.assertNotIn(f'"{config.lower()}"', result.stdout)

    def test_multi_target_build_keeps_prepared_environment_during_regeneration(self):
        with patch.object(workflow, "assert_cache_matches_repo"), \
                patch.object(workflow, "repair_ninja_cache"), \
                patch.object(workflow, "load_build_environment", return_value={}), \
                patch.object(workflow, "run_command") as run:
            workflow.cmake_build(REPO_ROOT, "Debug", ["Horizon", "Helicon"], "engine")
        self.assertEqual(run.call_args.args[0][-3:], ("--target", "Horizon", "Helicon"))
        self.assertEqual(run.call_args.kwargs["env"][workflow.BOOTSTRAP_ENV], "1")

    def test_ide_bootstrap_keeps_enabled_features(self):
        cmake = shutil.which("cmake")
        if not cmake:
            self.skipTest("CMake required")
        for features in ((), ("ocarina",), ("ocarina_tests",), ("tests",),
                         ("ocarina", "ocarina_tests", "tests")):
            with self.subTest(features=features), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                generators = root / "build/examples/release/generators"
                generators.mkdir(parents=True)
                (generators / "dev_build_environment.cmake").touch()
                (root / "horizon_ninja.cmake").write_text(
                    "function(horizon_configure_ninja)\nendfunction()\n", encoding="utf-8")
                venv = root / ".venv"
                python = venv / ("Scripts/python.exe" if os.name == "nt" else "bin/python")
                python.parent.mkdir(parents=True)
                python.touch()
                (venv / "pyvenv.cfg").touch()
                script = root / "bootstrap.cmake"
                script.write_text(
                    'cmake_minimum_required(VERSION 4.0)\n'
                    f'set(HORIZON_BUILD_TOOLS_DIR "{(REPO_ROOT / "build_tools").as_posix()}")\n'
                    f'set(CMAKE_MODULE_PATH "{root.as_posix()}")\n'
                    'set(HORIZON_DEV_CONFIGURATION Release CACHE STRING "")\n'
                    'set(HORIZON_DEV_TARGET_FAMILY examples CACHE STRING "")\n'
                    + ''.join(f'set(HORIZON_BUILD_{feature.upper()} {"ON" if feature in features else "OFF"})\n'
                              for feature in ("ocarina", "ocarina_tests", "tests"))
                    + 'macro(execute_process)\n'
                    '  cmake_parse_arguments(PROCESS "" "RESULT_VARIABLE;OUTPUT_VARIABLE;WORKING_DIRECTORY;COMMAND_ECHO" "COMMAND" ${ARGV})\n'
                    '  if(PROCESS_RESULT_VARIABLE)\n'
                    '    set(${PROCESS_RESULT_VARIABLE} 0)\n'
                    '    set_property(GLOBAL PROPERTY captured_bootstrap "${PROCESS_COMMAND}")\n'
                    '  endif()\n'
                    '  if(PROCESS_OUTPUT_VARIABLE)\n'
                    '    set(${PROCESS_OUTPUT_VARIABLE} "3.12")\n'
                    '  endif()\n'
                    'endmacro()\n'
                    'include("${HORIZON_BUILD_TOOLS_DIR}/cmake/horizon_dev_bootstrap.cmake")\n'
                    'horizon_dev_bootstrap()\n'
                    'get_property(command GLOBAL PROPERTY captured_bootstrap)\n'
                    'file(WRITE "${CMAKE_CURRENT_SOURCE_DIR}/command.txt" "${command}")\n',
                    encoding="utf-8")
                env = dict(os.environ)
                env.pop(workflow.BOOTSTRAP_ENV, None)
                env.pop("HORIZON_VENV", None)
                result = subprocess.run([cmake, "-P", str(script)], cwd=root,
                                        env=env, capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                command = (root / "command.txt").read_text(encoding="utf-8").split(";")
                self.assertEqual(command[command.index("--target-family") + 1], "examples")
                self.assertIn("--modify", command)
                for feature, flag in (("ocarina", "--with-ocarina"),
                                      ("ocarina_tests", "--with-ocarina-tests"),
                                      ("tests", "--with-tests")):
                    self.assertEqual(flag in command, feature in features, command)

    def test_environment_snapshot_preserves_escaped_values(self):
        values = {"PATH": 'C:/tool path;C:/quote"and\\slash', "LIB": "left;right"}
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            workflow.generators_dir(root, "Debug", "core").mkdir(parents=True)
            with patch.object(workflow, "load_build_environment", return_value=values):
                cmake = workflow.write_build_environment(root, "Debug", "core")
            self.assertEqual(json.loads(cmake.with_suffix(".json").read_text(encoding="utf-8")), values)
            self.assertEqual((cmake.parent / "build_host.txt").read_text(encoding="utf-8").strip(),
                             workflow.platform.system())


if __name__ == "__main__":
    unittest.main()
