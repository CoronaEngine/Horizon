"""Exercise the Horizon dependency alias graph without a compiler or packaged SDKs."""

from pathlib import Path
from itertools import product
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from build_tools.paths import REPO_ROOT


class ImageDependencyTests(unittest.TestCase):
    def test_image_dependencies_follow_effective_ocarina_option(self):
        cmake = shutil.which("cmake")
        if not cmake:
            self.skipTest("CMake required; tests never install tools")
        for examples, ocarina in product((False, True), repeat=2):
            with self.subTest(examples=examples, ocarina=ocarina), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                modules = (REPO_ROOT / "build_tools/cmake").as_posix()
                (root / "CMakeLists.txt").write_text(
                    'cmake_minimum_required(VERSION 4.0)\n'
                    'project(ImageDependencies LANGUAGES NONE)\n'
                    f'list(APPEND CMAKE_MODULE_PATH "{modules}")\n'
                    'include(horizon_options)\n'
                    'include(horizon_dependencies)\n'
                    'foreach(_target quill::quill fmt::fmt xxHash::xxhash stb::stb tinyexr::tinyexr)\n'
                    '    add_library(${_target} INTERFACE IMPORTED GLOBAL)\n'
                    'endforeach()\n'
                    'include(horizon_core_dependencies)\n'
                    'include(horizon_image_dependencies)\n'
                    'if(TARGET horizon::stb)\n'
                    '    set(_stb_present ON)\n'
                    'else()\n'
                    '    set(_stb_present OFF)\n'
                    'endif()\n'
                    'if(TARGET horizon::tinyexr)\n'
                    '    set(_tinyexr_present ON)\n'
                    'else()\n'
                    '    set(_tinyexr_present OFF)\n'
                    'endif()\n'
                    'file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/result.txt"\n'
                    '    CONTENT "stb=${_stb_present}\\ntinyexr=${_tinyexr_present}\\n")\n',
                    encoding="utf-8")
                build = root / "build"
                result = subprocess.run(
                    [cmake, "-S", str(root), "-B", str(build),
                     f"-DHORIZON_BUILD_EXAMPLES={'ON' if examples else 'OFF'}",
                     f"-DHORIZON_BUILD_OCARINA={'ON' if ocarina else 'OFF'}"],
                    capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                expected = examples or ocarina
                self.assertEqual((build / "result.txt").read_text(encoding="utf-8").splitlines(),
                                 [f"stb={'ON' if expected else 'OFF'}", f"tinyexr={'ON' if expected else 'OFF'}"])


if __name__ == "__main__":
    unittest.main()
