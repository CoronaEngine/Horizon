"""Execute ResourceManager's capacity policy without requiring a Vulkan device."""

from pathlib import Path
import shutil
import subprocess

import pytest


SOURCE = Path(__file__).resolve().parents[2] / "src/HardwareWrapperVulkan/HardwareVulkan/ResourceManager.cpp"


@pytest.fixture(scope="module")
def capacity_program(tmp_path_factory):
    compiler = shutil.which("g++") or shutil.which("clang++")
    if compiler is None:
        pytest.skip("Capacity policy regression requires g++ or clang++")
    source = SOURCE.read_text(encoding="utf-8-sig")
    start = source.index("    constexpr uint32_t kPreferredMaxResources")
    end = source.index("    for (uint32_t capacity : maxResourceCounts)", start)
    policy = source[start:end]
    directory = tmp_path_factory.mktemp("descriptor-capacity")
    cpp = directory / "capacity.cpp"
    exe = directory / "capacity.exe"
    cpp.write_text(r'''
#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
enum VkDescriptorType {
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
};
struct Properties {
    uint64_t maxUpdateAfterBindDescriptorsInAllPools;
    uint64_t maxPerStageUpdateAfterBindResources;
    uint64_t maxPerStageDescriptorUpdateAfterBindSampledImages = 1000000;
    uint64_t maxDescriptorSetUpdateAfterBindSampledImages = 1000000;
    uint64_t maxPerStageDescriptorUpdateAfterBindStorageBuffers = 1000000;
    uint64_t maxDescriptorSetUpdateAfterBindStorageBuffers = 1000000;
    uint64_t maxPerStageDescriptorUpdateAfterBindStorageImages = 1000000;
    uint64_t maxDescriptorSetUpdateAfterBindStorageImages = 1000000;
};
int main(int argc, char** argv) {
    if (argc != 4) return 2;
    Properties cachedIndexingProperties{std::stoull(argv[1]), std::stoull(argv[2])};
    cachedIndexingProperties.maxDescriptorSetUpdateAfterBindStorageBuffers = std::stoull(argv[3]);
    try {
__POLICY__
        for (auto count : maxResourceCounts) std::cout << count << ' ';
    } catch (const std::runtime_error& error) {
        std::cerr << error.what();
        return 1;
    }
}
'''.replace("__POLICY__", policy), encoding="utf-8")
    result = subprocess.run([compiler, "-std=c++20", str(cpp), "-o", str(exe)],
                            capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stdout + result.stderr
    return exe


@pytest.mark.parametrize("pool,stage,storage_limit,expected", [
    (1000000, 1000000, 1000000, [10000, 10000, 10000]),
    (60000, 60000, 1000000, [10000, 10000, 10000]),
    (10000, 10000, 1000000, [1666, 1666, 1666]),
    (6000, 1000000, 1000000, [1000, 1000, 1000]),
    (1000000, 1000000, 512, [10000, 512, 10000]),
    (0, 10000, 1000000, [1666, 1666, 1666]),
])
def test_descriptor_capacity_respects_device_budget(capacity_program, pool, stage, storage_limit, expected):
    result = subprocess.run([str(capacity_program), str(pool), str(stage), str(storage_limit)],
                            capture_output=True, text=True, timeout=10)
    assert result.returncode == 0, result.stderr
    assert list(map(int, result.stdout.split())) == expected


def test_unsupported_descriptor_indexing_is_rejected(capacity_program):
    result = subprocess.run([str(capacity_program), "0", "0", "1000000"],
                            capture_output=True, text=True, timeout=10)
    assert result.returncode == 1
    assert "does not support update-after-bind" in result.stderr
