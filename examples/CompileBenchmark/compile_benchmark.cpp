// Compile-time experiment for Ocarina's branch pruning.
//
// A scene is modelled as A algorithm variants and M material variants. Every
// algorithm/material pair is one shader permutation. "Opening" a scene means
// producing all A * M SPIR-V programs. A material revision changes only the
// material bodies; algorithm bodies stay byte-for-byte identical.
//
// Three acquisition strategies are measured:
//   monolithic    - compile A * M complete kernels for every revision.
//   pruned-local  - compile A branch-pruned stages (one per algorithm, with M
//                   material branches each), then link all A * M variants.
//   pruned-shared - compile one branch-pruned stage containing A algorithm
//                   branches and M material branches, then link A * M variants.
//
// The two pruned paths deliberately use the current public compiler flow.
// Timings are process-warm but cache-cold: every measurement uses a unique
// description and a fresh per-run cache directory, so no SPIR-V cache entry is
// reused. A material revision changes only material branches; algorithm code is
// identical across revisions.

#include "dsl/compiler/compute.h"
#include "dsl/compiler/shader_files.h"
#include "core/util/logging.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace ocarina;

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr size_t kMaxBranches = 64u;
constexpr size_t kMaxPermutations = 256u;

struct Options {
    int algorithms = 4;
    int materials = 4;
    int revisions = 3;
    int repeats = 1;
    bool monolithic = true;
    bool local_pruned = true;
    bool shared_pruned = true;
    bool keep_cache = false;
    int link_workers = 0;
};

struct Branch {
    bool enabled{};
    int kind{};
};

struct HostState {
    std::array<Branch, kMaxBranches> algorithms{};
    std::array<Branch, kMaxBranches> materials{};
    size_t algorithm_count{};
    size_t material_count{};
    int revision{};

    void select(size_t algorithm, size_t material) noexcept {
        for (size_t i = 0u; i < algorithm_count; ++i) algorithms[i].enabled = i == algorithm;
        for (size_t i = 0u; i < material_count; ++i) materials[i].enabled = i == material;
    }

    void select_material(size_t material) noexcept {
        for (size_t i = 0u; i < material_count; ++i) materials[i].enabled = i == material;
    }

    void select_none() noexcept {
        for (size_t i = 0u; i < algorithm_count; ++i) algorithms[i].enabled = false;
        for (size_t i = 0u; i < material_count; ++i) materials[i].enabled = false;
    }
};

struct Timing {
    double build_ms{};
    double compile_ms{};
    double link_ms{};

    [[nodiscard]] double total_ms() const noexcept { return build_ms + compile_ms + link_ms; }
};

// Fixed capabilities keep the experiment CPU-only and make the compile path
// independent of the GPU driver. The bodies below do not use ray tracing or
// optional float controls; these flags only select the same generic Slang path
// a desktop Vulkan target uses.
TargetCapabilities synthetic_capabilities() {
    TargetCapabilities caps{};
    caps.maxGroupCount = {65535u, 65535u, 65535u};
    caps.maxGroupSize = {1024u, 1024u, 64u};
    caps.maxGroupInvocations = 1024u;
    caps.maxPushBytes = 256u;
    caps.maxUniformBytes = 65536u;
    caps.subgroupSize = 32u;
    caps.subgroupBasic = true;
    caps.subgroupArithmetic = true;
    caps.subgroupBallot = true;
    caps.bufferDeviceAddress = true;
    caps.shaderInt64 = true;
    caps.shaderFloat64 = true;
    caps.shaderFloat16 = true;
    caps.shaderInt16 = true;
    caps.shaderInt8 = true;
    caps.storageBuffer8BitAccess = true;
    caps.storageBuffer16BitAccess = true;
    caps.shaderFmaFloat32 = true;
    return caps;
}

double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Algorithm variants represent the stable part of the shader graph. They do not
// depend on the material revision.
Float3 evaluate_algorithm(int kind, Float3 color, Float3 normal, Float2 uv, Uint index) {
    Float3 result = color;
    const float seed = static_cast<float>(kind % 7) * 0.13f;
    Float2 p = uv * (3.5f + 0.25f * static_cast<float>(kind % 4)) + make_float2(0.17f + seed, 0.31f);
    switch (kind % 4) {
        case 0: {
            Float3 accum = make_float3(0.f);
            $for (Uint i = 0u; i < 4u; ++i) {
                const Float t = cast<float>(i) * 0.37f;
                accum += make_float3(sin(p.x + t), cos(p.y - t), sin(p.x * 0.5f + p.y + t));
            }
            result = result * make_float3(0.88f, 0.94f, 1.f) + accum * 0.03f;
            break;
        }
        case 1: {
            Float3 n = normalize(normal + make_float3(0.05f, -0.08f, 0.14f));
            const Float ndv = max(dot(n, make_float3(0.f, 0.f, 1.f)), 0.f);
            const Float rim = pow(1.f - ndv, 3.f);
            result = result * (0.72f + 0.25f * ndv) + make_float3(0.7f, 0.8f, 1.f) * rim * 0.16f;
            break;
        }
        case 2: {
            const Float band = sin(p.x * 2.3f) * cos(p.y * 1.9f);
            result = pow(max(result, make_float3(0.f)), make_float3(0.92f + 0.02f * static_cast<float>(kind % 4)));
            result += make_float3(0.04f) * band;
            break;
        }
        default: {
            Float3 folded = make_float3(0.f);
            $for (Uint i = 0u; i < 3u; ++i) {
                const Float t = cast<float>(i);
                folded += make_float3(sin(p.x + t), cos(p.y + t * 0.7f), sin(p.x + p.y + t * 0.3f));
            }
            const Float lum = dot(result, make_float3(0.2126f, 0.7152f, 0.0722f));
            result = result * 0.76f + make_float3(lum) * 0.24f + folded * 0.025f;
            break;
        }
    }
    // Keep every algorithm slot distinguishable even when the four shapes repeat.
    return result + make_float3(seed * 0.06f, seed * 0.03f, seed * 0.02f) * max(cast<float>(index % 17u), 0.f);
}

// Material variants and revisions. The switch is evaluated on the host while
// Ocarina builds the AST; only the selected statements become part of the
// generated shader. Changing `revision` therefore models a new material
// definition without changing any algorithm branch.
Float3 evaluate_material(int kind, int revision, Float3 color, Float3 normal, Float2 uv, Uint index) {
    Float3 result = color;
    const float kindf = static_cast<float>(kind % 8);
    const float revisionf = static_cast<float>(revision + 1);
    Float2 p = uv * (2.4f + 0.18f * kindf) + make_float2(0.05f * revisionf, 0.09f * (kindf + 1.f));
    switch (revision % 3) {
        case 0: {
            Float3 layer = make_float3(0.f);
            $for (Uint i = 0u; i < 4u; ++i) {
                const Float t = cast<float>(i) * 0.21f;
                layer += make_float3(sin(p.x + t), cos(p.y - t * 0.7f), sin(p.x + p.y + t * 0.4f)) *
                         (0.05f + 0.01f * cast<float>(i)) * (0.75f + 0.05f * revisionf);
            }
            result = result * (0.62f + 0.03f * kindf) + layer + normal * 0.03f;
            break;
        }
        case 1: {
            Float3 n = normalize(normal + make_float3(0.08f, 0.11f, 0.19f));
            Float3 halfway = normalize(n + make_float3(0.f, 0.f, 1.f));
            const Float spec = pow(max(dot(n, halfway), 0.f), 24.f + 4.f * kindf);
            const Float fresnel = pow(1.f - max(dot(n, make_float3(0.f, 0.f, 1.f)), 0.f), 5.f);
            Float3 accum = make_float3(0.f);
            $for (Uint i = 0u; i < 4u; ++i) {
                const Float t = cast<float>(i);
                accum += make_float3(sin(p.x + t * 0.53f), cos(p.y + t * 0.27f), sin(p.x + p.y + t * 0.11f));
            }
            result = result * (0.58f + 0.12f * spec) + accum * 0.025f * revisionf +
                     make_float3(spec) * 0.13f + make_float3(fresnel) * 0.06f;
            break;
        }
        default: {
            Float3 accum = make_float3(0.f);
            $for (Uint i = 0u; i < 5u; ++i) {
                const Float t = cast<float>(i) * (0.23f + 0.01f * kindf);
                accum += make_float3(sin(p.x * (1.f + t)), cos(p.y * (1.f - t)), sin(p.x + p.y + t));
            }
            const Float grain = sin(dot(p, make_float2(12.9898f, 78.233f))) * 0.5f + 0.5f;
            result = result * (0.52f + 0.08f * grain) + accum * 0.035f * revisionf + make_float3(grain) * 0.04f;
            break;
        }
    }
    switch (kind % 4) {
        case 0: result *= make_float3(1.02f, 0.98f, 0.92f); break;
        case 1: result += make_float3(dot(result, make_float3(0.2f, 0.5f, 0.3f))) * 0.03f; break;
        case 2: result = result * 0.97f + make_float3(0.015f, 0.02f, 0.03f); break;
        default: result *= make_float3(0.96f, 1.f, 1.03f); break;
    }
    // Keep each material slot distinct even if its branch shape repeats.
    return result + make_float3(0.004f, 0.003f, 0.002f) * (kindf + revisionf) * cast<float>(index & 7u);
}

auto make_monolithic_kernel(int algorithm, int material, int revision) {
    return Kernel([algorithm, material, revision](BufferVar<float4> input, BufferVar<float4> output) {
        const Uint index = dispatch_id();
        const Float4 sample = input.read(index, false);
        const Uint lane = index % 256u;
        const Uint row = (index / 256u) % 256u;
        const Float2 uv = make_float2((cast<float>(lane) + 0.5f) * (1.f / 256.f),
                                      (cast<float>(row) + 0.5f) * (1.f / 256.f));
        const Float3 normal = normalize(make_float3(uv.x * 2.f - 1.f, uv.y * 2.f - 1.f, 1.f));
        Float3 color = evaluate_material(material, revision, sample.xyz(), normal, uv, index);
        color = evaluate_algorithm(algorithm, color, normal, uv, index);
        output.write(index, make_float4(color, 1.f));
    });
}

// One shared pruned stage for the whole algorithm/material grid. Algorithm
// branches and material branches become sibling Slang modules, so an algorithm
// module is shared by every material variant.
auto make_shared_pruned_kernel(HostState &host) {
    return Kernel([&host](BufferVar<float4> input, BufferVar<float4> output) {
        const Uint index = dispatch_id();
        const Float4 sample = input.read(index, false);
        const Uint lane = index % 256u;
        const Uint row = (index / 256u) % 256u;
        const Float2 uv = make_float2((cast<float>(lane) + 0.5f) * (1.f / 256.f),
                                      (cast<float>(row) + 0.5f) * (1.f / 256.f));
        const Float3 normal = normalize(make_float3(uv.x * 2.f - 1.f, uv.y * 2.f - 1.f, 1.f));
        Float3 color = sample.xyz();

        // Each host conditional becomes one pair of Slang modules. The loop is a
        // host loop: it creates the AST statements for the requested branch
        // count. The detectors keep references to the Branch entries, which live
        // in HostState until the linked variants are no longer used.
        for (size_t i = 0u; i < host.material_count; ++i) {
            Branch &branch = host.materials[i];
            const int kind = branch.kind;
            const int revision = host.revision;
            $if(branch.enabled) {
                color = evaluate_material(kind, revision, color, normal, uv, index);
            }
            $else {
            }
        }
        for (size_t i = 0u; i < host.algorithm_count; ++i) {
            Branch &branch = host.algorithms[i];
            const int kind = branch.kind;
            $if(branch.enabled) {
                color = evaluate_algorithm(kind, color, normal, uv, index);
            }
            $else {
            }
        }
        output.write(index, make_float4(color, 1.f));
    });
}

// One pruned stage per algorithm: this mirrors a renderer that owns a separate
// pipeline/shader per algorithm and only makes material variants branches of
// that shader. The fixed algorithm stays in the stage core and is therefore
// rebuilt for every material revision.
auto make_local_pruned_kernel(HostState &host, int algorithm) {
    return Kernel([&host, algorithm](BufferVar<float4> input, BufferVar<float4> output) {
        const Uint index = dispatch_id();
        const Float4 sample = input.read(index, false);
        const Uint lane = index % 256u;
        const Uint row = (index / 256u) % 256u;
        const Float2 uv = make_float2((cast<float>(lane) + 0.5f) * (1.f / 256.f),
                                      (cast<float>(row) + 0.5f) * (1.f / 256.f));
        const Float3 normal = normalize(make_float3(uv.x * 2.f - 1.f, uv.y * 2.f - 1.f, 1.f));
        Float3 color = sample.xyz();
        for (size_t i = 0u; i < host.material_count; ++i) {
            Branch &branch = host.materials[i];
            const int kind = branch.kind;
            const int revision = host.revision;
            $if(branch.enabled) {
                color = evaluate_material(kind, revision, color, normal, uv, index);
            }
            $else {
            }
        }
        color = evaluate_algorithm(algorithm, color, normal, uv, index);
        output.write(index, make_float4(color, 1.f));
    });
}

void configure_host(HostState &host, const Options &options) {
    host.algorithm_count = static_cast<size_t>(options.algorithms);
    host.material_count = static_cast<size_t>(options.materials);
    for (size_t i = 0u; i < host.algorithm_count; ++i) host.algorithms[i].kind = static_cast<int>(i);
    for (size_t i = 0u; i < host.material_count; ++i) host.materials[i].kind = static_cast<int>(i);
}

void require(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}

Timing measure_monolithic(const TargetCapabilities &caps, const Options &options, std::string_view run_id,
                          int repeat, int revision) {
    Timing timing;
    for (int algorithm = 0; algorithm < options.algorithms; ++algorithm) {
        for (int material = 0; material < options.materials; ++material) {
            const std::string name = std::format("compilebench_{}_mono_r{}_a{}_m{}_v{}", run_id, revision,
                                                 algorithm, material, repeat);
            const auto build_start = Clock::now();
            auto kernel = make_monolithic_kernel(algorithm, material, revision);
            timing.build_ms += elapsed_ms(build_start);
            const auto compile_start = Clock::now();
            auto program = compile_kernel(kernel, caps, name);
            timing.compile_ms += elapsed_ms(compile_start);
            const KernelVariant *variant = program.static_variant();
            require(variant != nullptr && !variant->compute.spirv.empty(),
                    "monolithic compile did not produce a static SPIR-V program: " + name);
        }
    }
    return timing;
}

Timing measure_local_pruned(const TargetCapabilities &caps, const Options &options, std::string_view run_id,
                            int repeat, int revision) {
    Timing timing;
    for (int algorithm = 0; algorithm < options.algorithms; ++algorithm) {
        HostState host;
        configure_host(host, options);
        host.revision = revision;
        host.select_none();

        const auto build_start = Clock::now();
        auto kernel = make_local_pruned_kernel(host, algorithm);
        timing.build_ms += elapsed_ms(build_start);
        const std::string name = std::format("compilebench_{}_local_r{}_a{}_m{}_v{}", run_id, revision,
                                             algorithm, options.materials, repeat);
        const auto compile_start = Clock::now();
        auto program = compile_kernel(kernel, caps, name);
        timing.compile_ms += elapsed_ms(compile_start);
        require(program.static_variant() == nullptr,
                "branch pruning was not activated for the local stage: " + name);

        const auto link_start = Clock::now();
        const size_t prepared = program.prepare_variants(
            static_cast<size_t>(options.materials),
            [&](size_t material) { host.select_material(material); },
            static_cast<uint32_t>(options.link_workers));
        timing.link_ms += elapsed_ms(link_start);
        require(prepared == static_cast<size_t>(options.materials),
                "local branch-pruned batch did not prepare every material variant: " + name);

        std::set<std::string> keys;
        for (int material = 0; material < options.materials; ++material) {
            host.select_material(static_cast<size_t>(material));
            const KernelVariant &variant = program.variant();
            require(!variant.compute.spirv.empty(), "local branch-pruned link did not produce SPIR-V: " + name);
            require(keys.insert(variant.key).second,
                    "two local material variants produced the same condition key: " + name);
        }
        require(keys.size() == static_cast<size_t>(options.materials),
                "local branch-pruned variant count does not match the material count: " + name);
    }
    return timing;
}

Timing measure_shared_pruned(const TargetCapabilities &caps, const Options &options, std::string_view run_id,
                             int repeat, int revision) {
    Timing timing;
    HostState host;
    configure_host(host, options);
    host.revision = revision;
    host.select_none();

    const auto build_start = Clock::now();
    auto kernel = make_shared_pruned_kernel(host);
    timing.build_ms += elapsed_ms(build_start);
    const std::string name = std::format("compilebench_{}_shared_r{}_a{}_m{}_v{}", run_id, revision,
                                         options.algorithms, options.materials, repeat);
    const auto compile_start = Clock::now();
    auto program = compile_kernel(kernel, caps, name);
    timing.compile_ms += elapsed_ms(compile_start);
    require(program.static_variant() == nullptr,
            "branch pruning was not activated (host branch condition was resolved statically): " + name);

    const size_t algorithm_count = static_cast<size_t>(options.algorithms);
    const size_t variant_count = algorithm_count * static_cast<size_t>(options.materials);
    const auto link_start = Clock::now();
    const size_t prepared = program.prepare_variants(
        variant_count,
        [&](size_t index) { host.select(index % algorithm_count, index / algorithm_count); },
        static_cast<uint32_t>(options.link_workers));
    timing.link_ms += elapsed_ms(link_start);
    require(prepared == variant_count,
            "branch-pruned batch did not prepare every algorithm/material variant: " + name);

    std::set<std::string> keys;
    for (int material = 0; material < options.materials; ++material) {
        for (int algorithm = 0; algorithm < options.algorithms; ++algorithm) {
            host.select(static_cast<size_t>(algorithm), static_cast<size_t>(material));
            const KernelVariant &variant = program.variant();
            require(!variant.compute.spirv.empty(), "branch-pruned link did not produce SPIR-V: " + name);
            require(keys.insert(variant.key).second,
                    "two branch-pruned variants produced the same condition key: " + name);
        }
    }
    require(keys.size() == variant_count,
            "branch-pruned variant count does not match the algorithm/material grid: " + name);
    return timing;
}

void warmup(const TargetCapabilities &caps, const Options &options, std::string_view run_id) {
    if (options.monolithic) {
        auto kernel = make_monolithic_kernel(0, 0, 0);
        auto program = compile_kernel(kernel, caps, std::format("compilebench_{}_warm_mono", run_id));
        require(program.static_variant() != nullptr, "monolithic warmup did not produce a static program");
    }
    if (options.local_pruned) {
        HostState host;
        host.material_count = 1u;
        host.materials[0].kind = 0;
        host.revision = 0;
        host.select_material(0u);
        auto kernel = make_local_pruned_kernel(host, 0);
        auto program = compile_kernel(kernel, caps, std::format("compilebench_{}_warm_local", run_id));
        require(program.static_variant() == nullptr, "branch pruning was not activated during local warmup");
        require(!program.variant().compute.spirv.empty(), "local branch-pruned warmup did not produce SPIR-V");
    }
    if (options.shared_pruned) {
        HostState host;
        host.algorithm_count = 1u;
        host.material_count = 1u;
        host.algorithms[0].kind = 0;
        host.materials[0].kind = 0;
        host.revision = 0;
        host.select(0u, 0u);
        auto kernel = make_shared_pruned_kernel(host);
        auto program = compile_kernel(kernel, caps, std::format("compilebench_{}_warm_shared", run_id));
        require(program.static_variant() == nullptr, "branch pruning was not activated during shared warmup");
        require(!program.variant().compute.spirv.empty(), "shared branch-pruned warmup did not produce SPIR-V");
    }
}

std::vector<std::string> split_slashes(std::string_view value) {
    std::vector<std::string> parts;
    size_t begin = 0u;
    while (begin <= value.size()) {
        size_t end = value.find_first_of("/\\", begin);
        if (end == std::string_view::npos) end = value.size();
        parts.emplace_back(value.substr(begin, end - begin));
        if (end == value.size()) break;
        begin = end + 1u;
    }
    return parts;
}

// True only for a strict descendant of `root`. This is used for the automatic
// cleanup of the private cache directory the benchmark itself creates.
bool is_strict_descendant(const fs::path &path, const fs::path &root) {
    const fs::path relative = path.lexically_relative(root);
    if (relative.empty() || relative.is_absolute()) return false;
    for (const auto &part : split_slashes(relative.generic_string())) {
        if (part == "..") return false;
    }
    return true;
}

std::string make_run_id() {
    std::random_device random;
    const uint64_t stamp = static_cast<uint64_t>(std::chrono::system_clock::now().time_since_epoch().count());
    const uint64_t salt = (static_cast<uint64_t>(random()) << 32u) ^ static_cast<uint64_t>(random());
    return std::format("{:x}{:x}", stamp, salt);
}

std::vector<size_t> run_order_by_total(const std::vector<double> &totals) {
    std::vector<size_t> order(totals.size());
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), [&](size_t lhs, size_t rhs) {
        return totals[lhs] < totals[rhs];
    });
    return order;
}

// Read one component from the median-total run. For an even repeat count the two
// central runs are averaged, which keeps every reported component additive.
double central_value(const std::vector<double> &values, const std::vector<size_t> &order) {
    if (order.empty()) return 0.0;
    const size_t middle = order.size() / 2u;
    if (order.size() % 2u) return values[order[middle]];
    return (values[order[middle - 1u]] + values[order[middle]]) * 0.5;
}

int parse_positive(std::string_view value, std::string_view option) {
    int parsed{};
    const auto *begin = value.data();
    const auto *end = begin + value.size();
    const auto [ptr, error] = std::from_chars(begin, end, parsed);
    if (error != std::errc{} || ptr != end || parsed <= 0)
        throw std::runtime_error(std::format("{} requires a positive integer, got '{}'", option, value));
    return parsed;
}

int parse_non_negative(std::string_view value, std::string_view option) {
    int parsed{};
    const auto *begin = value.data();
    const auto *end = begin + value.size();
    const auto [ptr, error] = std::from_chars(begin, end, parsed);
    if (error != std::errc{} || ptr != end || parsed < 0)
        throw std::runtime_error(std::format("{} requires a non-negative integer, got '{}'", option, value));
    return parsed;
}

Options parse_options(int argc, char **argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        auto value = [&]() -> std::string_view {
            if (i + 1 >= argc) throw std::runtime_error(std::format("{} requires a value", argument));
            return argv[++i];
        };
        if (argument == "--algorithms") options.algorithms = parse_positive(value(), argument);
        else if (argument == "--materials") options.materials = parse_positive(value(), argument);
        else if (argument == "--revisions") options.revisions = parse_positive(value(), argument);
        else if (argument == "--repeats") options.repeats = parse_positive(value(), argument);
        else if (argument == "--strategy") {
            const std::string_view strategy = value();
            if (strategy == "all") {
                options.monolithic = options.local_pruned = options.shared_pruned = true;
            } else if (strategy == "monolithic") {
                options.monolithic = true;
                options.local_pruned = options.shared_pruned = false;
            } else if (strategy == "local") {
                options.monolithic = options.shared_pruned = false;
                options.local_pruned = true;
            } else if (strategy == "shared") {
                options.monolithic = options.local_pruned = false;
                options.shared_pruned = true;
            } else if (strategy == "pruned") {
                options.monolithic = false;
                options.local_pruned = options.shared_pruned = true;
            } else {
                throw std::runtime_error(std::format(
                    "unknown strategy '{}'; expected all, monolithic, local, shared or pruned", strategy));
            }
        } else if (argument == "--keep-cache") options.keep_cache = true;
        else if (argument == "--link-workers") options.link_workers = parse_non_negative(value(), argument);
        else throw std::runtime_error(std::format("unknown option '{}'", argument));
    }
    if (options.algorithms > static_cast<int>(kMaxBranches) ||
        options.materials > static_cast<int>(kMaxBranches))
        throw std::runtime_error(std::format("--algorithms and --materials must each be at most {}", kMaxBranches));
    if (static_cast<size_t>(options.algorithms + options.materials) > kMaxBranches)
        throw std::runtime_error(std::format("algorithm + material branches must be at most {}", kMaxBranches));
    if (static_cast<size_t>(options.algorithms) * static_cast<size_t>(options.materials) > kMaxPermutations)
        throw std::runtime_error(std::format("algorithm * material permutations must be at most {}", kMaxPermutations));
    if (options.revisions > 32) throw std::runtime_error("--revisions must be at most 32");
    if (options.repeats > 100) throw std::runtime_error("--repeats must be at most 100");
    if (!options.monolithic && !options.local_pruned && !options.shared_pruned)
        throw std::runtime_error("at least one strategy must be selected");
    return options;
}

void print_usage(const char *program) {
    std::cout << "Usage: " << program << " [options]\n\n"
              << "Compile-time experiment for Ocarina branch pruning. A scene contains\n"
              << "algorithms x materials shader permutations. Material revisions change only\n"
              << "material bodies; algorithm bodies stay unchanged.\n\n"
              << "Options:\n"
              << "  --algorithms N   algorithm variants per scene (default 4, max 64)\n"
              << "  --materials N    material variants per scene (default 4, max 64)\n"
              << "  --revisions N    material revisions / scene opens (default 3, max 32)\n"
              << "  --repeats N      measured repetitions (default 1, max 100)\n"
              << "  --strategy S     all, monolithic, local, shared or pruned (default all)\n"
              << "                     local: one pruned stage per algorithm\n"
              << "                     shared: one pruned stage for all algorithms and materials\n"
              << "                     pruned: local + shared\n"
              << "  --link-workers N  worker limit for each pruned batch link (default 0 = auto)\n"
              << "  --keep-cache     keep the private per-run SPIR-V cache\n"
              << "  -h, --help       show this help\n";
}

struct RepeatTotals {
    double monolithic_build{};
    double monolithic_compile{};
    double local_build{};
    double local_compile{};
    double local_link{};
    double shared_build{};
    double shared_compile{};
    double shared_link{};
};

} // namespace

int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument == "-h" || argument == "--help") {
            print_usage(argv[0]);
            return 0;
        }
    }

    try {
        // Compiler timing lines would make the result table hard to read. Keep
        // warnings and errors visible, and measure without per-shader logging.
        log_level_warning();
        const Options options = parse_options(argc, argv);
        const TargetCapabilities caps = synthetic_capabilities();
        const std::string run_id = make_run_id();
        const fs::path cache = ShaderFiles::instance().set_cache_directory(
            fs::path(".compile-benchmark-cache") / run_id);
        const fs::path runtime = ShaderFiles::instance().runtime_directory();
        const bool cache_owned = is_strict_descendant(cache, runtime);

        std::cout << "Ocarina compile benchmark\n"
                  << "algorithms=" << options.algorithms << " materials=" << options.materials
                  << " permutations=" << options.algorithms * options.materials
                  << " revisions=" << options.revisions << " repeats=" << options.repeats
                  << " link_workers=" << options.link_workers << '\n'
                  << "cache=" << cache.string() << " (cold, unique names; process-warm)\n"
                  << "capabilities=synthetic-desktop-vulkan\n"
                  << std::fixed << std::setprecision(3);

        warmup(caps, options, run_id);

        std::vector<double> monolithic_builds, monolithic_compiles, monolithic_totals;
        std::vector<double> local_builds, local_stages, local_links, local_totals;
        std::vector<double> shared_builds, shared_stages, shared_links, shared_totals;
        for (int repeat = 0; repeat < options.repeats; ++repeat) {
            RepeatTotals totals;
            for (int revision = 0; revision < options.revisions; ++revision) {
                if (options.monolithic) {
                    const Timing timing = measure_monolithic(caps, options, run_id, repeat, revision);
                    totals.monolithic_build += timing.build_ms;
                    totals.monolithic_compile += timing.compile_ms;
                    std::cout << "strategy=monolithic repeat=" << repeat << " revision=" << revision
                              << " build=" << timing.build_ms << " compile=" << timing.compile_ms
                              << " total=" << timing.total_ms() << '\n';
                }
                if (options.local_pruned) {
                    const Timing timing = measure_local_pruned(caps, options, run_id, repeat, revision);
                    totals.local_build += timing.build_ms;
                    totals.local_compile += timing.compile_ms;
                    totals.local_link += timing.link_ms;
                    std::cout << "strategy=pruned-local repeat=" << repeat << " revision=" << revision
                              << " build=" << timing.build_ms << " stage=" << timing.compile_ms
                              << " link=" << timing.link_ms << " total=" << timing.total_ms() << '\n';
                }
                if (options.shared_pruned) {
                    const Timing timing = measure_shared_pruned(caps, options, run_id, repeat, revision);
                    totals.shared_build += timing.build_ms;
                    totals.shared_compile += timing.compile_ms;
                    totals.shared_link += timing.link_ms;
                    std::cout << "strategy=pruned-shared repeat=" << repeat << " revision=" << revision
                              << " build=" << timing.build_ms << " stage=" << timing.compile_ms
                              << " link=" << timing.link_ms << " total=" << timing.total_ms() << '\n';
                }
            }
            if (options.monolithic) {
                monolithic_builds.push_back(totals.monolithic_build);
                monolithic_compiles.push_back(totals.monolithic_compile);
                monolithic_totals.push_back(totals.monolithic_build + totals.monolithic_compile);
                std::cout << "repeat=" << repeat << " strategy=monolithic scenes=" << options.revisions
                          << " build=" << totals.monolithic_build << " compile=" << totals.monolithic_compile
                          << " total=" << totals.monolithic_build + totals.monolithic_compile << '\n';
            }
            if (options.local_pruned) {
                local_builds.push_back(totals.local_build);
                local_stages.push_back(totals.local_compile);
                local_links.push_back(totals.local_link);
                local_totals.push_back(totals.local_build + totals.local_compile + totals.local_link);
                std::cout << "repeat=" << repeat << " strategy=pruned-local scenes=" << options.revisions
                          << " build=" << totals.local_build << " stage=" << totals.local_compile
                          << " link=" << totals.local_link
                          << " total=" << totals.local_build + totals.local_compile + totals.local_link << '\n';
            }
            if (options.shared_pruned) {
                shared_builds.push_back(totals.shared_build);
                shared_stages.push_back(totals.shared_compile);
                shared_links.push_back(totals.shared_link);
                shared_totals.push_back(totals.shared_build + totals.shared_compile + totals.shared_link);
                std::cout << "repeat=" << repeat << " strategy=pruned-shared scenes=" << options.revisions
                          << " build=" << totals.shared_build << " stage=" << totals.shared_compile
                          << " link=" << totals.shared_link
                          << " total=" << totals.shared_build + totals.shared_compile + totals.shared_link << '\n';
            }
        }

        const auto monolithic_order = run_order_by_total(monolithic_totals);
        const auto local_order = run_order_by_total(local_totals);
        const auto shared_order = run_order_by_total(shared_totals);
        const double monolithic_build = central_value(monolithic_builds, monolithic_order);
        const double monolithic_compile = central_value(monolithic_compiles, monolithic_order);
        const double monolithic_total = central_value(monolithic_totals, monolithic_order);
        const double local_build = central_value(local_builds, local_order);
        const double local_stage = central_value(local_stages, local_order);
        const double local_link = central_value(local_links, local_order);
        const double local_total = central_value(local_totals, local_order);
        const double shared_build = central_value(shared_builds, shared_order);
        const double shared_stage = central_value(shared_stages, shared_order);
        const double shared_link = central_value(shared_links, shared_order);
        const double shared_total = central_value(shared_totals, shared_order);

        std::cout << "summary median (by total):";
        if (options.monolithic) {
            std::cout << " monolithic_build=" << monolithic_build << " monolithic_compile=" << monolithic_compile
                      << " monolithic_total=" << monolithic_total;
        }
        if (options.local_pruned) {
            std::cout << " pruned_local_build=" << local_build << " pruned_local_stage=" << local_stage
                      << " pruned_local_link=" << local_link
                      << " pruned_local_compile_total=" << local_stage + local_link
                      << " pruned_local_total=" << local_total;
        }
        if (options.shared_pruned) {
            std::cout << " pruned_shared_build=" << shared_build << " pruned_shared_stage=" << shared_stage
                      << " pruned_shared_link=" << shared_link
                      << " pruned_shared_compile_total=" << shared_stage + shared_link
                      << " pruned_shared_total=" << shared_total;
        }
        std::cout << '\n';

        if (options.monolithic && (options.local_pruned || options.shared_pruned)) {
            std::cout << "speedup_vs_monolithic:";
            if (options.local_pruned) {
                const double local_compile = local_stage + local_link;
                std::cout << " pruned_local_compile_only="
                          << (local_compile > 0.0 ? monolithic_compile / local_compile : 0.0)
                          << " pruned_local_total="
                          << (local_total > 0.0 ? monolithic_total / local_total : 0.0);
            }
            if (options.shared_pruned) {
                const double shared_compile = shared_stage + shared_link;
                std::cout << " pruned_shared_compile_only="
                          << (shared_compile > 0.0 ? monolithic_compile / shared_compile : 0.0)
                          << " pruned_shared_total="
                          << (shared_total > 0.0 ? monolithic_total / shared_total : 0.0);
            }
            std::cout << '\n';
        }

        if (options.local_pruned || options.shared_pruned) {
            if (options.local_pruned) {
                const double compile = local_stage + local_link;
                std::cout << "pruned_local_stage_share="
                          << (compile > 0.0 ? local_stage / compile : 0.0) << '\n';
            }
            if (options.shared_pruned) {
                const double compile = shared_stage + shared_link;
                std::cout << "pruned_shared_stage_share="
                          << (compile > 0.0 ? shared_stage / compile : 0.0) << '\n';
            }
            std::cout << "note: stage_share is the fraction of compile+link time used to (re)build all pruned "
                         "stages; it is an upper bound for module-reuse savings, while every linked variant still "
                         "needs final code generation.\n";
        }

        if (cache_owned && !options.keep_cache) {
            std::error_code error;
            fs::remove_all(cache, error);
            if (error) std::cerr << "warning: could not remove benchmark cache " << cache.string() << ": "
                                 << error.message() << '\n';
        } else {
            std::cout << "cache kept: " << cache.string() << '\n';
        }
    } catch (const std::exception &error) {
        std::cerr << "Ocarina compile benchmark: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
