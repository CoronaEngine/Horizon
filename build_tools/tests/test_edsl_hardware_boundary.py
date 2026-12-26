"""Verify the C++ EDSL uses the public hardware API, including through its headers."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from build_tools.paths import REPO_ROOT as ROOT
from build_tools.workflow import _cache_value


SOURCE = ROOT / "src"
MODULES = ("ast", "core", "dsl", "generator", "math")
EDSL_DIRS = tuple(SOURCE / name for name in MODULES)
TESTS = ROOT / "tests"
CLIENT_DIRS = (
    ROOT / "examples", TESTS / "codegen", TESTS / "debug", TESTS / "io", TESTS / "math",
    TESTS / "resources", TESTS / "runtime", TESTS / "trace_modes",
)
# The shared core directory also contains white-box hardware tests.
CLIENT_FILES = (
    TESTS / "package/edsl.cpp", TESTS / "core/test_shader_compile_options_api.cpp",
    TESTS / "backend_test.h", TESTS / "cornell_box.h", TESTS / "tiny_obj_loader.h",
    TESTS / "core/function_corrector_calls.cpp", TESTS / "core/function_corrector_parameters.cpp",
    TESTS / "core/function_corrector_visitors.cpp", TESTS / "core/platform_fixture.cpp",
    TESTS / "core/test_allocator.cpp", TESTS / "core/test_function_corrector.cpp",
    TESTS / "core/test_half.cpp", TESTS / "core/test_logging.cpp", TESTS / "core/test_parse_type.cpp",
    TESTS / "core/test_platform.cpp", TESTS / "core/test_precision_caps.cpp", TESTS / "core/test_trait.cpp",
)
SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".inl"}
# Slang source strings use vk:: attributes. Inspect C++ tokens, not quoted
# shader source or comments. Preserve newlines for actionable diagnostics.
LEXEME = re.compile(
    r'(?P<include>^[ \t]*#[ \t]*(?:include|import)[ \t]*[<"](?P<header>[^>"\n]+)[>"])'
    r'|//[^\n]*|/\*.*?\*/|R"(?P<tag>[^()\s\\]{0,16})\(.*?\)(?P=tag)"'
    r'|"(?:\\.|[^"\\\n])*"|(?<!\w)\'(?:\\.|[^\'\\\n])*\'',
    re.MULTILINE | re.DOTALL,
)
SDK_HEADER = re.compile(
    r"(?:^|/)(?:volk|vulkan|vulkan-headers|vulkan-memory-allocator|vk_video)/"
    r"|(?:^|/)(?:volk|vk_mem_alloc|vulkan(?:_core)?)\.h(?:pp)?$",
    re.IGNORECASE,
)
PRIVATE_HEADER = re.compile(
    r"(?:^|/)(?:rhi|backends?|HardwareWrapper|HardwareVulkan|PipelineVulkan|DisplayVulkan)/"
    r"|(?:^|/)(?:HardwareContext|HardwareUtilsVulkan|rhi|backend)\.h(?:pp)?$|"
    + SDK_HEADER.pattern, re.IGNORECASE,
)
NATIVE = re.compile(
    r"\b(?:VK_\w+|VMA_\w+|VOLK_\w+|(?:PFN_)?(?:vk|Vk|volk|vma|Vma)[A-Z]\w*|"
    r"HardwareContext|getHardwareContext|HardwareBackendAccess|HardwareExecutorVulkan|"
    r"ResourceManager|DeviceManager|BindingSnapshot|PipelineBinding|ResourceAccessList|"
    r"(?:Compute|Raster|RayTrace)PipelineVulkan|VulkanImportInfo|vulkanSurfaceFormat|rhi|RHI)\b"
)
# Horizon.h declares these opaque friends and the surface format query.
# Even that header must not introduce actual native API types or calls.
API_DECLARATIONS = {
    "HardwareBackendAccess", "ResourceManager", "BindingSnapshot", "PipelineBinding",
    "vulkanSurfaceFormat",
}


OLD_DSL_HEADER = re.compile(r"(?:^|/)(?:dsl/(?:execute|resources|tensor)/|gpu_test\.h$)", re.IGNORECASE)
TEST_RUNTIME = re.compile(
    r"\bKernelCase\b|\btest\s*::\s*(?:buffer|upload|download|fill|compile|dispatch|"
    r"texture_locks|printer_buffer|retrieve|ShaderFilesTestAccess)\b"
)
OLD_DSL_API = re.compile(
    r"\b(?:ShaderInvoke|CommandBatch|DslBuffer|DslTexture|DslBindless|ResourceHandles)\b"
    r"|\b(?:class|struct)\s+(?:Device|Stream|Command|Shader|Swapchain|Managed|RasterPipeline)\b"
    r"|\bocarina\s*::\s*(?:Device|Stream|Command|Shader|Swapchain|Managed|RasterPipeline)\b"
)
# The compiler may inspect native descriptors, layouts and resource metadata.
# Native allocation and command recording belong at the call site.
GPU_ALIAS = re.compile(
    r"\busing\s+(\w+)\s*=\s*(?:::)?(Hardware(?:Buffer|Image)|(?:Compute|Raster|RayTrace)Pipeline\s*<\s*>)\s*;"
)
GPU_WORK = re.compile(
    r"\bHardwareExecutor\b(?!\s*::\s*Descriptor\b)|\bHardwareDisplayer\b"
    r"|\bHardware(?:Buffer|Image)\b\s*(?:\w+\s*)?[({](?!\s*[)}])"
    r"|\b(?:Compute|Raster|RayTrace)Pipeline\s*<\s*>\s*(?!\s*::)(?:\w+|[({])"
    r"|\bmake_(?:shared|unique)\s*<\s*(?:::)?(?:Hardware(?:Buffer|Image)|(?:Compute|Raster|RayTrace)Pipeline\s*<\s*>)\s*>\s*\("
    r"|\b(?:deviceLocal|parameterUpload|createDeviceLocal|capabilities)\s*\("
    r"|\bHardwareBuffer\s*::\s*(?:upload|readback)\s*\("
    r"|(?:\.|->)\s*(?:dispatch|drawIndexed|copyFrom|copyTo|copyFromData|copyToData|"
    r"getMappedData|flushMapped|commit|present)\s*\(|(?:\.|->)\s*wait\s*\(\s*(?:\)|&)"
)


def violations(text: str, *, public_header: bool = False, compiler: bool = False) -> list[str]:
    errors = []

    def mask(match: re.Match) -> str:
        header = match["header"]
        if header and any(p.search(header.replace("\\", "/")) for p in (PRIVATE_HEADER, OLD_DSL_HEADER)):
            line = text.count("\n", 0, match.start()) + 1
            errors.append(f"{line}: forbidden include {header}")
        return " " + "\n" * match[0].count("\n")

    code = LEXEME.sub(mask, text)
    for number, line in enumerate(code.splitlines(), 1):
        for match in NATIVE.finditer(line):
            if not public_header or match[0] not in API_DECLARATIONS:
                errors.append(f"{number}: native or private symbol {match[0]}")
    if public_header:
        return errors
    patterns = [OLD_DSL_API, TEST_RUNTIME]
    if compiler:
        # A type alias may be used to name legal nested types (e.g. Compute::RuntimeShader).
        # Expand the alias at use sites before checking for actual construction.
        for alias, native in GPU_ALIAS.findall(code):
            code = re.sub(r"\b" + re.escape(alias) + r"\b", " ".join(native.split()), code)
        patterns.append(GPU_WORK)
    for pattern in patterns:
        for match in pattern.finditer(code):
            line = code.count("\n", 0, match.start()) + 1
            errors.append(f"{line}: unexpected GPU runtime API {match[0]}")
    return errors


def compiled_violations(build: Path, configuration: str) -> list[str]:
    """Inspect compiler-reported headers of built EDSL units, excluding stale targets."""
    build = build.resolve()
    cache = build / "CMakeCache.txt"
    generator = _cache_value(cache, "CMAKE_GENERATOR")
    if not generator:
        return [f"Missing CMAKE_GENERATOR in {cache}"]
    if generator not in ("Ninja", "Ninja Multi-Config"):
        print(f"Compiled dependency check unavailable for {generator}; checking source only")
        return []
    multi = generator == "Ninja Multi-Config"
    units = {}
    for record in json.loads((build / "compile_commands.json").read_text(encoding="utf-8-sig")):
        directory = Path(record["directory"])
        source = directory / record["file"]
        if (source not in (SOURCE / "main.cpp", *CLIENT_FILES) and
                not any(directory in source.parents for directory in EDSL_DIRS + CLIENT_DIRS)):
            continue
        relative = source.relative_to(ROOT)
        obj = directory / record["output"].replace("\\", "/")
        output = obj.relative_to(build)
        if multi and configuration not in output.parts:
            continue
        # The CI target builds the libraries, but not necessarily the umbrella DLL.
        if obj.is_file():
            units[output.as_posix()] = relative.as_posix()
    if not any(name.startswith("src/dsl/") for name in units.values()):
        return ["No compiled EDSL units found in " + str(build)]

    manifest = f"build-{configuration}.ninja" if multi else "build.ninja"
    ninja = _cache_value(cache, "CMAKE_MAKE_PROGRAM") or "ninja"
    report = subprocess.check_output([ninja, "-f", manifest, "-t", "deps", *units],
                                     cwd=build, encoding="utf-8", errors="replace")
    errors = []
    seen = set()
    current = None
    for line in report.replace("\\", "/").splitlines():
        if not line.startswith("    "):
            obj, _, detail = line.partition(": #deps ")
            current = obj if obj in units and "(VALID)" in detail else None
            if current and detail.startswith("0,"):
                # Header-free units still have a valid Ninja dependency record.
                seen.add(current)
        elif current:
            seen.add(current)
            header = line.strip()
            if OLD_DSL_HEADER.search(header):
                errors.append(f"{units[current]}: obsolete EDSL header {header}")
            if not PRIVATE_HEADER.search(header):
                continue
            # External standard libraries can themselves have a "backends" tree.
            path = (build / header).resolve()
            if path.is_relative_to(ROOT):
                if not PRIVATE_HEADER.search(path.relative_to(ROOT).as_posix()):
                    continue
            elif not SDK_HEADER.search(header):
                continue
            errors.append(f"{units[current]}: forbidden compiled dependency {header}")
    errors.extend(f"{obj}: missing or stale Ninja dependencies" for obj in sorted(units.keys() - seen))
    if not errors:
        print(f"Checked compiled dependencies of {len(units)} EDSL objects")
    return errors


class EdslHardwareBoundary(unittest.TestCase):
    def test_cpp_dependencies(self):
        errors = []
        files = [SOURCE / "main.cpp", ROOT / "include/Horizon.h", *CLIENT_FILES]
        # Clients issue native commands, but share the same public-header boundary.
        for directory in EDSL_DIRS + CLIENT_DIRS:
            files.extend(path for path in directory.rglob("*") if path.suffix in SUFFIXES)
        for path in sorted(files):
            rel = path.relative_to(ROOT).as_posix()
            for issue in violations(path.read_text(encoding="utf-8-sig"),
                                    public_header=rel == "include/Horizon.h",
                                    compiler=any(directory in path.parents for directory in EDSL_DIRS)):
                errors.append(f"{rel}:{issue}")
        self.assertFalse(errors, "\n" + "\n".join(errors))

    def test_no_legacy_modules(self):
        for name in ("rhi", "backends", "dsl/execute", "dsl/resources", "dsl/tensor", "tests/gpu_test.h"):
            self.assertFalse((SOURCE / name).exists(), f"Do not restore src/{name}")

    @patch("builtins.print")
    def test_compiled_dependencies(self, _print):
        with tempfile.TemporaryDirectory() as temporary, patch("subprocess.check_output") as run:
            build = Path(temporary).resolve()
            cache = build / "CMakeCache.txt"
            cache.write_text("CMAKE_GENERATOR:INTERNAL=Ninja Multi-Config\n"
                             "CMAKE_MAKE_PROGRAM:FILEPATH=custom-ninja\n", encoding="utf-8")
            obj = "Release/driver.obj"
            records = []
            for source, output in (("dsl/driver.cpp", obj), ("dsl/driver.cpp", "Debug/driver.obj"),
                                   ("HardwareWrapper/device.cpp", "Release/device.obj")):
                (build / output).parent.mkdir(exist_ok=True)
                (build / output).touch()
                records.append(dict(directory=str(build), file=str(SOURCE / source), output=output))
            (build / "compile_commands.json").write_text(json.dumps(records), encoding="utf-8")
            run.return_value = ("Release\\driver.obj: #deps 2, deps mtime 1 (VALID)\n"
                                f"    {ROOT / 'include/Horizon.h'}\n    /usr/include/c++/backends/foo.h\n")
            self.assertEqual(compiled_violations(build, "Release"), [])
            self.assertEqual(run.call_args.args[0], ["custom-ninja", "-f", "build-Release.ninja", "-t", "deps", obj])
            run.return_value += (f"    {SOURCE / 'HardwareWrapper/inner.h'}\n"
                                 "    C:\\SDK\\vulkan\\vulkan_core.h\n")
            self.assertEqual(len(compiled_violations(build, "Release")), 2)
            run.return_value += f"    {SOURCE / 'dsl/execute/device.h'}\n"
            self.assertEqual(len(compiled_violations(build, "Release")), 3)
            run.return_value = f"{obj}: deps not found\n"
            self.assertIn("missing", compiled_violations(build, "Release")[0])
            run.return_value = f"{obj}: #deps 1, deps mtime 2 (STALE)\n    public.h\n"
            self.assertIn("stale", compiled_violations(build, "Release")[0])
            client = "Release/test.obj"
            (build / client).touch()
            records.append(dict(directory=str(build), file=str(ROOT / "tests/runtime/test.cpp"), output=client))
            (build / "compile_commands.json").write_text(json.dumps(records), encoding="utf-8")
            run.return_value = (f"{obj}: #deps 1, deps mtime 2 (VALID)\n    public.h\n"
                                f"{client}: #deps 1, deps mtime 2 (VALID)\n    {SOURCE / 'HardwareWrapper/inner.h'}\n")
            self.assertEqual(len(errors := compiled_violations(build, "Release")), 1)
            self.assertIn("tests/runtime/test.cpp: forbidden compiled dependency", errors[0])
            run.return_value = (f"{obj}: #deps 1, deps mtime 2 (VALID)\n    public.h\n"
                                f"{client}: #deps 0, deps mtime 2 (VALID)\n")
            self.assertEqual(compiled_violations(build, "Release"), [])
            cache.write_text("CMAKE_GENERATOR:INTERNAL=Xcode\n", encoding="utf-8")
            run.reset_mock()
            self.assertEqual(compiled_violations(build, "Release"), [])
            run.assert_not_called()

    def test_runtime_detector(self):
        for snippet in ('#include "dsl/execute/device.h"', 'class Stream {};', 'ocarina::Device d;',
                        'auto value = ShaderInvoke();', '#include "dsl/resources/texture.h"',
                        '#include "tests/gpu_test.h"', 'test::buffer<float>(4);', 'test::dispatch(gpu, shader);',
                        'struct KernelCase {};'):
            self.assertTrue(violations(snippet), snippet)
        for snippet in ('HardwareExecutor gpu;', 'HardwareBuffer a(4, usage);', 'HardwareImage{info};',
                        'HardwareBuffer::deviceLocal(1, 4, usage);', 'ComputePipeline<> pipeline{code};',
                        'buffer.createDeviceLocal(usage, data, count, stride);',
                        'HardwareBuffer::upload(4, &word);', 'HardwareBuffer::readback(4);',
                        'auto command = pipe.dispatch(groups);', 'gpu.commit().wait();', 'gpu.wait(&producer);',
                        'using C = ::ComputePipeline<>; C pipeline{code};',
                        'auto b = std::make_shared<HardwareBuffer>(n, usage);',
                        'src.copyTo(dst);', 'auto caps = ComputePipeline<>::capabilities();'):
            self.assertTrue(violations(snippet, compiler=True), snippet)
            self.assertFalse(violations(snippet), snippet)
        self.assertFalse(violations(
            '// gpu.commit();\nHardwareExecutor::Descriptor x; HardwareBuffer empty{};\n'
            'using C = ::ComputePipeline<>; C::RuntimeShader shader; auto info = image.viewInfo();'
            'cv.wait(lock); // test::dispatch()\n', compiler=True))

    def test_detector(self):
        for snippet in (
            '# include "../rhi/device.h"', '#include <backends/vulkan_compute/vk_device.h>',
            r'#include "HardwareWrapper\HardwareContext.h"', '#include <vulkan/vulkan.hpp>',
            '#include <volk.h>', '#include "vk_mem_alloc.h"', 'getHardwareContext();',
            'VkDevice device;', 'vkCmdDispatch(cb, 1, 1, 1);', 'PFN_vkGetInstanceProcAddr load;',
            'auto stage = VK_SHADER_STAGE_COMPUTE_BIT;', 'volkInitialize();', 'VmaAllocator allocator;',
        ):
            with self.subTest(snippet=snippet):
                self.assertTrue(violations(snippet))
        self.assertTrue(violations("VkBuffer buffer;", public_header=True))
        self.assertTrue(violations("struct VulkanImportInfo {};", public_header=True))
        self.assertTrue(violations("#define VK_NO_PROTOTYPES", public_header=True))
        self.assertFalse(violations(
            '#include <Horizon.h>\n// VkDevice\n/* vkCmdDispatch */\n'
            'auto shader = R"slang([[vk::push_constant]] T vkExample;)slang";\n'
            'HardwareExecutor executor; auto caps = ComputePipeline<>::capabilities();'
        ))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--configuration", default="RelWithDebInfo")
    args = parser.parse_args()
    if args.build_dir:
        issues = compiled_violations(args.build_dir, args.configuration)
        if issues:
            raise SystemExit("\n".join(issues))
    unittest.main(argv=[sys.argv[0]])
