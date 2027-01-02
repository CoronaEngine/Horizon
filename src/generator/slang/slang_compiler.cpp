#include "slang_compiler.h"
#include "software_trace_config.h"
#include "spirv_target.h"
#include "spirv_cache.h"
#include "sdf_wavefront.h"
#include "sdf_wavefront_di.h"
#include "fma_squares.h"

#include "ast_to_slang_source.h"
#include "ast/function_requirements.h"
#include "core/util/switch_profile.h"
#include "core/util/util.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

// Slang public API
#include <slang.h>
#include <slang-com-ptr.h>

namespace ocarina {

namespace {

using spirv::read_spirv;
using spirv::write_cache_file;

thread_local ShaderCompilationBatch *current_batch = nullptr;

// Increment on changes to the generated code or resource binding convention.
constexpr unsigned slang_source_cache_version = 19u;
// Increment when changing the per-module IR cache format or key composition.
constexpr uint32_t slang_module_ir_cache_version = 1u;
constexpr size_t slang_module_ir_max_entries = 256u;
constexpr size_t slang_module_ir_max_bytes = 64u * 1024u * 1024u;
// Route any implicit Slang descriptor heap outside Ocarina's explicit sets.
// Such heaps can be synthesized during lowering and escape module reflection.
constexpr uint32_t library_heap_set = RuntimeShaderLayout::parameterSet + 1u;

string read_source(const fs::path &path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

fs::path module_ir_path(const SlangCompilerConfig &config, uint64_t key) {
    return config.cache_directory / "slang_modules" /
           ocarina::format("ocarina_module_{:x}.slang-module", key);
}

vector<std::byte> read_module_ir(const fs::path &path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const auto size = file.tellg();
    if (size <= 0) return {};
    vector<std::byte> blob(static_cast<size_t>(size));
    file.seekg(0);
    file.read(reinterpret_cast<char *>(blob.data()), static_cast<std::streamsize>(blob.size()));
    if (!file) return {};
    return blob;
}

// Front-end Slang operations must stay serialized. The caller keeps its
// compiler mutex while this runs, and distinct linked components then generate
// backend code in parallel. Local threads avoid reusing the global thread pool
// when this is invoked from an engine worker thread.
template<typename F>
void parallel_for_local(size_t count, uint32_t max_workers, F &&function) {
    if (!count) return;
    const auto hardware = std::thread::hardware_concurrency();
    const size_t requested = max_workers ? size_t(max_workers) : size_t(hardware ? hardware : 1u);
    const size_t concurrency = std::max<size_t>(1u, std::min(count, requested));
    if (concurrency == 1u) {
        for (size_t index = 0u; index < count; ++index) function(index);
        return;
    }
    std::atomic<size_t> next{0u};
    std::exception_ptr failure;
    std::mutex failure_mutex;
    auto worker = [&]() noexcept {
        try {
            for (;;) {
                const auto index = next.fetch_add(1u);
                if (index >= count) break;
                function(index);
            }
        } catch (...) {
            std::lock_guard lock(failure_mutex);
            if (!failure) failure = std::current_exception();
        }
    };
    vector<std::thread> threads;
    try {
        threads.reserve(concurrency - 1u);
        for (size_t index = 1u; index < concurrency; ++index) {
            try {
                threads.emplace_back(worker);
            } catch (...) {
                break;
            }
        }
    } catch (...) {
        // Thread creation failed; the caller still processes all remaining jobs.
    }
    worker();
    for (auto &thread : threads) thread.join();
    if (failure) std::rethrow_exception(failure);
}

uint64_t builtin_hash(const fs::path &directory) {
    uint64_t key = slang_source_cache_version;
    for (const auto *name : {"slang_device_math.slang", "slang_device_resource.slang",
                             "slang_software_sdf.slang", "slang_global_sdf.slang", "slang_dynamic_grid.slang"}) {
        const auto path = directory / name;
        auto source = read_source(path);
        OC_ERROR_IF(source.empty(), "Missing Slang builtin: ", path.string());
        key = hash64(key, source);
    }
    return key;
}

string shader_defines(const SlangCompilerConfig &config, const ShaderCompileOptions &options,
                      ShaderExecutionMode mode, uint3 group) {
    const auto fma_mode = options.float32_fma_mode;
    OC_ERROR_IF(fma_mode == Float32FmaMode::Native && !config.supports_native_float32_fma,
                "Native FP32 FMA unavailable on this device");
    string defines = ocarina::format(
        "#define OC_RAY_QUERY {}\n#define OC_RAY_PIPELINE {}\n#define OC_SOFTWARE_TRACE {}\n"
        "#define OC_WORKGROUP_X {}\n#define OC_WORKGROUP_Y {}\n#define OC_WORKGROUP_Z {}\n",
        int(mode == ShaderExecutionMode::ComputeRayQuery), int(mode == ShaderExecutionMode::RayTracingPipeline),
        int(mode == ShaderExecutionMode::ComputeSoftwareTrace), group.x, group.y, group.z);
    if (mode == ShaderExecutionMode::ComputeSoftwareTrace && detail::software_clipmap_enabled()) {
        // Bake the process-wide lattice size into the shader and its cache key.
        defines += ocarina::format("#define OC_SOFTWARE_CLIPMAP 1\n#define OC_SDF_CELLS {}u\n",
                                   detail::software_sdf_resolution());
        if (detail::software_sdf_fast()) defines += "#define OC_SDF_FAST 1\n";
        if (config.supports_warp32) defines += "#define OC_SDF_WAVE_RESOLVE 1\n";
        if (const auto *tail = std::getenv("OC_SDF_SHORT_TAIL"); tail && string_view(tail) == "1")
            defines += "#define OC_SDF_SHORT_TAIL 1\n";
        if (const auto *serial = std::getenv("OC_SDF_DI_SERIAL"); serial && string_view(serial) == "1")
            defines += "#define OC_SDF_DI_SERIAL 1\n";
    }
    if (fma_mode == Float32FmaMode::Native ||
        (fma_mode == Float32FmaMode::Auto && config.supports_native_float32_fma))
        defines += "#define OC_NATIVE_FLOAT32_FMA 1\n";
    if (options.sampled_texture_inputs) defines += "#define OC_SAMPLED_TEXTURE_INPUTS 1\n";
    return defines;
}

string device_builtins() {
    return spirv::resource_preamble() +
           "#include \"slang_device_resource.slang\"\n#include \"slang_device_math.slang\"\n";
}

constexpr uint32_t float_width_mask(uint32_t width) noexcept {
    return width == 16u ? 1u : width == 32u ? 2u : width == 64u ? 4u : 0u;
}

void set_float_control_mode(vector<uint32_t> &spirv, uint32_t capability,
                            uint32_t mode, uint32_t widths) noexcept {
    // Capabilities precede entry points; execution modes precede debug/types.
    constexpr uint32_t op_capability = 17u, op_entry_point = 15u;
    constexpr uint32_t op_execution_mode = 16u, op_execution_mode_id = 331u;
    vector<uint32_t> entry_points;
    vector<uint64_t> preserved_entries;
    size_t capability_end = 5u, execution_modes_end = 5u;
    bool has_capability = false;
    for (size_t offset = 5u; offset < spirv.size();) {
        const uint32_t count = spirv[offset] >> 16u, op = spirv[offset] & 0xffffu;
        OC_ERROR_IF(count == 0u || count > spirv.size() - offset, "Malformed Slang SPIR-V instruction");
        if (op == op_capability) {
            capability_end = offset + count;
            has_capability |= count == 2u && spirv[offset + 1u] == capability;
        } else if (op == op_entry_point) {
            OC_ERROR_IF(count < 4u, "Malformed Slang SPIR-V entry point");
            entry_points.push_back(spirv[offset + 2u]);
            execution_modes_end = offset + count;
        } else if (op == op_execution_mode || op == op_execution_mode_id) {
            execution_modes_end = offset + count;
            if (op == op_execution_mode && count == 4u) {
                uint32_t existing_mode = spirv[offset + 2u], width = spirv[offset + 3u];
                if (existing_mode == mode)
                    preserved_entries.push_back((uint64_t(spirv[offset + 1u]) << 32u) | width);
                OC_ERROR_IF(mode == 4462u && existing_mode == 4463u && (widths & float_width_mask(width)),
                            "Fused operations require RTE but the shader requests RTZ");
            }
        }
        offset += count;
    }
    vector<uint32_t> modes;
    for (uint32_t entry : entry_points) for (uint32_t width : {16u, 32u, 64u}) {
        uint64_t key = (uint64_t(entry) << 32u) | width;
        if ((widths & float_width_mask(width)) &&
            std::find(preserved_entries.begin(), preserved_entries.end(), key) == preserved_entries.end())
            modes.insert(modes.end(), {(4u << 16u) | op_execution_mode, entry, mode, width});
    }
    if (modes.empty()) return;
    spirv.insert(spirv.begin() + execution_modes_end, modes.begin(), modes.end());
    if (!has_capability)
        spirv.insert(spirv.begin() + capability_end, {(2u << 16u) | op_capability, capability});
}

void require_half_fused_rounding(vector<uint32_t> &spirv, uint32_t supported_widths,
                                 bool independent_float32, bool preserve_float16) noexcept {
    constexpr uint32_t op_type_float = 22u;
    uint32_t used_widths = 0u;
    for (size_t offset = 5u; offset < spirv.size();) {
        uint32_t count = spirv[offset] >> 16u, op = spirv[offset] & 0xffffu;
        OC_ERROR_IF(count == 0u || count > spirv.size() - offset, "Malformed Slang SPIR-V instruction");
        if (op == op_type_float && count >= 3u) used_widths |= float_width_mask(spirv[offset + 2u]);
        offset += count;
    }
    // Half TwoSum requires round-to-nearest-even in float32.
    const uint32_t required_widths = independent_float32 ? float_width_mask(32u) : used_widths;
    OC_ERROR_IF((required_widths & supported_widths) != required_widths,
                "Half fused operations require RTE for every dependent floating-point width used by the shader");
    set_float_control_mode(spirv, 4467u, 4462u, required_widths);
    // Half adapters transfer their input/output bits through real float16 values.
    // RTE alone does not preserve the sign of zero at those typed boundaries.
    if (used_widths & 1u) {
        OC_ERROR_IF(!preserve_float16, "Half fused operations require float16 signed-zero/NaN/Inf preservation");
        set_float_control_mode(spirv, 4466u, 4461u, 1u);
    }
}

void decorate_glsl_fma(vector<uint32_t> &spirv) noexcept {
    // Preserve NoContraction for calls that still lower to GLSL.std.450 Fma.
    constexpr uint32_t op_ext_inst_import = 11u, op_ext_inst = 12u, op_decorate = 71u;
    constexpr uint32_t glsl_fma = 50u, no_contraction = 42u;
    uint32_t glsl_set = 0u;
    size_t annotation_end = 0u;
    vector<uint32_t> fused_results, decorated_results;
    for (size_t offset = 5u; offset < spirv.size();) {
        const uint32_t count = spirv[offset] >> 16u, op = spirv[offset] & 0xffffu;
        OC_ERROR_IF(count == 0u || count > spirv.size() - offset, "Malformed Slang SPIR-V instruction");
        if (op == op_ext_inst_import && count >= 3u) {
            string_view name(reinterpret_cast<const char *>(spirv.data() + offset + 2u), (count - 2u) * 4u);
            if (name.substr(0u, name.find('\0')) == "GLSL.std.450") glsl_set = spirv[offset + 1u];
        } else if (op == op_decorate && count == 3u && spirv[offset + 2u] == no_contraction)
            decorated_results.push_back(spirv[offset + 1u]);
        else if (op == op_ext_inst && count >= 5u && glsl_set != 0u &&
                 spirv[offset + 3u] == glsl_set && spirv[offset + 4u] == glsl_fma)
            fused_results.push_back(spirv[offset + 2u]);
        // Types follow the complete annotations section in the logical layout.
        if (annotation_end == 0u && op >= 19u && op <= 39u) annotation_end = offset;
        offset += count;
    }
    vector<uint32_t> decorations;
    for (uint32_t result : fused_results) {
        if (std::find(decorated_results.begin(), decorated_results.end(), result) == decorated_results.end())
            decorations.insert(decorations.end(), {(3u << 16u) | op_decorate, result, no_contraction});
    }
    if (decorations.empty()) return;
    OC_ERROR_IF(annotation_end == 0u, "Slang SPIR-V has no type declarations");
    spirv.insert(spirv.begin() + annotation_end, decorations.begin(), decorations.end());
}

void normalize_ray_query_extensions(vector<uint32_t> &spirv) noexcept {
    // Slang also declares SPV_KHR_ray_tracing when constructing an acceleration
    // structure from its address. SPV_KHR_ray_query provides that instruction
    // itself; a query-only module must not require a ray tracing pipeline.
    constexpr uint32_t op_extension = 10u;
    constexpr uint32_t op_capability = 17u;
    constexpr uint32_t ray_query_khr = 4472u;
    constexpr uint32_t ray_tracing_khr = 4479u;
    bool has_query = false, has_pipeline = false;
    for (size_t offset = 5; offset < spirv.size();) {
        const uint32_t count = spirv[offset] >> 16u;
        const uint32_t op = spirv[offset] & 0xffffu;
        OC_ERROR_IF(count == 0 || count > spirv.size() - offset, "Malformed Slang SPIR-V instruction");
        if (op == op_capability && count == 2) {
            has_query |= spirv[offset + 1] == ray_query_khr;
            has_pipeline |= spirv[offset + 1] == ray_tracing_khr;
        }
        offset += count;
    }
    if (!has_query || has_pipeline) return;
    for (size_t offset = 5; offset < spirv.size();) {
        const uint32_t count = spirv[offset] >> 16u;
        const uint32_t op = spirv[offset] & 0xffffu;
        if (op == op_extension && count > 1) {
            string_view name(reinterpret_cast<const char *>(spirv.data() + offset + 1), (count - 1u) * 4u);
            if (name.substr(0, name.find('\0')) == "SPV_KHR_ray_tracing") {
                spirv.erase(spirv.begin() + offset, spirv.begin() + offset + count);
                continue;
            }
        }
        offset += count;
    }
}

#ifdef __APPLE__
// MoltenVK translates SPIR-V through SPIRV-Cross, which folds an OpLoad from a
// PhysicalStorageBuffer pointer into the expression at its use site. That
// re-evaluates the load after any intervening store to an aliasing address and
// breaks shaders that read and later write the same buffer (for example
// `points[i].xz() = points[i].zx()` or a read/barrier/write sequence). SPIR-V
// SSA semantics require the load to happen at its original program point, so
// mark only the loads whose value is observed after a later physical store;
// other loads keep full MSL optimization freedom.
void mark_physical_storage_loads_volatile(vector<uint32_t> &spirv) noexcept {
    constexpr uint32_t op_type_pointer = 32u;
    constexpr uint32_t op_function_parameter = 55u;
    constexpr uint32_t op_function_call = 57u;
    constexpr uint32_t op_variable = 59u;
    constexpr uint32_t op_load = 61u;
    constexpr uint32_t op_store = 62u;
    constexpr uint32_t op_access_chain = 65u;
    constexpr uint32_t op_in_bounds_access_chain = 66u;
    constexpr uint32_t op_ptr_access_chain = 67u;
    constexpr uint32_t op_in_bounds_ptr_access_chain = 70u;
    constexpr uint32_t op_copy_object = 83u;
    constexpr uint32_t op_convert_u_to_ptr = 120u;
    constexpr uint32_t op_bitcast = 124u;
    constexpr uint32_t op_select = 169u;
    constexpr uint32_t op_phi = 245u;
    constexpr uint32_t storage_class_physical_storage_buffer = 5349u;
    constexpr uint32_t memory_access_volatile = 0x1u;

    if (spirv.size() < 5u || spirv[0] != 0x07230203u) return;

    std::unordered_set<uint32_t> physical_pointer_types;
    std::unordered_map<uint32_t, uint32_t> id_types;
    for (size_t offset = 5u; offset < spirv.size();) {
        const uint32_t count = spirv[offset] >> 16u;
        const uint32_t op = spirv[offset] & 0xffffu;
        if (count == 0u || count > spirv.size() - offset) return;
        if (op == op_type_pointer && count >= 4u &&
            spirv[offset + 2u] == storage_class_physical_storage_buffer)
            physical_pointer_types.insert(spirv[offset + 1u]);
        switch (op) {
            case op_function_parameter:
            case op_function_call:
            case op_variable:
            case op_load:
            case op_access_chain:
            case op_in_bounds_access_chain:
            case op_ptr_access_chain:
            case op_in_bounds_ptr_access_chain:
            case op_copy_object:
            case op_convert_u_to_ptr:
            case op_bitcast:
            case op_select:
            case op_phi:
                if (count >= 3u) id_types[spirv[offset + 2u]] = spirv[offset + 1u];
                break;
            default:
                break;
        }
        offset += count;
    }

    if (physical_pointer_types.empty()) return;

    struct PhysicalLoad {
        size_t offset;
        size_t last_use;
    };
    vector<PhysicalLoad> loads;
    vector<size_t> stores;
    std::unordered_map<uint32_t, size_t> load_by_result;
    for (size_t offset = 5u; offset < spirv.size();) {
        const uint32_t count = spirv[offset] >> 16u;
        const uint32_t op = spirv[offset] & 0xffffu;
        if (count == 0u || count > spirv.size() - offset) return;
        if (op == op_load && count >= 5u) {
            const auto pointer_type = id_types.find(spirv[offset + 3u]);
            if (pointer_type != id_types.end() &&
                physical_pointer_types.count(pointer_type->second) != 0u) {
                load_by_result[spirv[offset + 2u]] = loads.size();
                loads.push_back({offset, offset});
            }
        } else if (op == op_store && count >= 3u) {
            const auto pointer_type = id_types.find(spirv[offset + 1u]);
            if (pointer_type != id_types.end() &&
                physical_pointer_types.count(pointer_type->second) != 0u)
                stores.push_back(offset);
        }
        offset += count;
    }
    if (loads.empty() || stores.empty()) return;

    // Record the last instruction that consumes each physical load's value.
    for (size_t offset = 5u; offset < spirv.size();) {
        const uint32_t count = spirv[offset] >> 16u;
        const uint32_t op = spirv[offset] & 0xffffu;
        if (count == 0u || count > spirv.size() - offset) return;
        for (uint32_t word = 1u; word < count; ++word) {
            const auto load = load_by_result.find(spirv[offset + word]);
            if (load != load_by_result.end() && offset > loads[load->second].last_use)
                loads[load->second].last_use = offset;
        }
        offset += count;
    }

    for (const PhysicalLoad &load : loads) {
        const bool reordered = std::any_of(stores.begin(), stores.end(), [&](size_t store) {
            return store > load.offset && store < load.last_use;
        });
        if (reordered) spirv[load.offset + 4u] |= memory_access_volatile;
    }
}
#endif

// Captured per stage because the pruned linker can outlive its compiler.
struct FloatControls {
    bool requires_half_rte{};
    bool square_rte{};
    bool preserve_float16{};
    uint32_t rte_widths{};
    bool independent_float32_rounding{};

    FloatControls() = default;
    FloatControls(const SlangCompilerConfig &config, bool half_rte)
        : requires_half_rte(half_rte), preserve_float16(config.preserve_float16),
          rte_widths(config.rte_widths), independent_float32_rounding(config.independent_float32_rounding) {
        OC_ERROR_IF(half_rte && (!config.preserve_float32 || !(rte_widths & 2u)),
                    "Half fused operations require float32 RTE and signed-zero/NaN/Inf preservation on this device");
    }

    uint64_t cache_key(uint64_t builtins, slang::IGlobalSession *session, const ShaderLibraries &libraries) const {
        const string_view build_tag{session->getBuildTagString()};
        auto key = hash64(builtins, build_tag,
                          string_view("spirv_1_5-precise-triangle-payload-v1"),
                          requires_half_rte, preserve_float16, rte_widths, independent_float32_rounding);
        // The generated stage contains the imports, but the implementation is
        // in the serialized modules. Check their SDK even on a disk cache hit.
        if (!libraries.empty()) key = hash64(key, library_heap_set);
        for (const auto &library : libraries) {
            OC_ERROR_IF(library->build_tag != build_tag, "Rebuild shader library ", library->name,
                        " with the runtime Slang SDK (", build_tag, ")");
            key = hash64(key, library->hash);
        }
#ifdef __APPLE__
        key = hash64(key, string_view("moltenvk-volatile-loads"));
#endif
        return key;
    }
};

void validate_library_stage(const vector<uint32_t> &spirv, ShaderExecutionMode mode) {
    constexpr uint32_t op_entry_point = 15u, op_decorate = 71u, op_control_barrier = 224u;
    constexpr uint32_t descriptor_set = 34u;
    uint32_t entries = 0;
    for (size_t offset = 5u; offset < spirv.size();) {
        const uint32_t count = spirv[offset] >> 16u, op = spirv[offset] & 0xffffu;
        OC_ERROR_IF(count == 0u || count > spirv.size() - offset, "Malformed Slang SPIR-V instruction");
        if (op == op_entry_point) ++entries;
        if (op == op_decorate && count == 4u && spirv[offset + 2u] == descriptor_set)
            OC_ERROR_IF(spirv[offset + 3u] >= library_heap_set,
                        "Shader libraries cannot introduce implicit descriptor heaps");
        OC_ERROR_IF(op == op_control_barrier && mode == ShaderExecutionMode::RayTracingPipeline,
                    "Shader library workgroup barriers are incompatible with native ray tracing");
        offset += count;
    }
    OC_ERROR_IF(entries != 1u, "Expected exactly one Ocarina entry point after shader library linking");
}

void finalize_spirv(vector<uint32_t> &spirv, ShaderExecutionMode mode, const FloatControls &controls,
                    bool has_libraries) {
    if (has_libraries) validate_library_stage(spirv, mode);
    if (mode == ShaderExecutionMode::ComputeRayQuery) normalize_ray_query_extensions(spirv);
    if (controls.square_rte) {
        set_float_control_mode(spirv, 4467u, 4462u, 2u);
        set_float_control_mode(spirv, 4466u, 4461u, 2u);
    }
    if (controls.requires_half_rte) {
        // Half fused operations use FP32 arithmetic internally.
        set_float_control_mode(spirv, 4466u, 4461u, 2u);
        require_half_fused_rounding(spirv, controls.rte_widths, controls.independent_float32_rounding,
                                    controls.preserve_float16);
    }
    decorate_glsl_fma(spirv);
#ifdef __APPLE__
    mark_physical_storage_loads_volatile(spirv);
#endif
}

struct Stage {
    ShaderStage stage;
    const char *label;
    const char *entry;
};
constexpr Stage compute_stages[] = {{ShaderStage::Compute, "compute", "main"}};
constexpr Stage native_stages[] = {
    {ShaderStage::RayGen, "raygen", "main"},
    {ShaderStage::Miss, "miss", "ocMiss"},
    {ShaderStage::ClosestHit, "closesthit", "ocClosestHit"},
};

const char *mode_label(ShaderExecutionMode mode) noexcept {
    switch (mode) {
        case ShaderExecutionMode::Compute: return "compute";
        case ShaderExecutionMode::ComputeRayQuery: return "query";
        case ShaderExecutionMode::RayTracingPipeline: return "pipeline";
        case ShaderExecutionMode::ComputeSoftwareTrace: return "software";
    }
    OC_ERROR("Unknown Slang execution mode");
    return "";
}

void report_diagnostics(slang::IBlob *diagnostics) {
    if (diagnostics && diagnostics->getBufferSize())
        OC_WARNING_FORMAT("Slang diagnostics:\n{}", static_cast<const char *>(diagnostics->getBufferPointer()));
}

void load_libraries(slang::ISession *session, const ShaderLibraries &libraries) {
    for (const auto &library : libraries) {
        Slang::ComPtr<slang::IBlob> blob, diagnostics;
        blob.attach(slang_createBlob(library->ir.data(), library->ir.size()));
        OC_ERROR_IF(!blob, "Cannot allocate shader library ", library->name);
        const auto path = library->name + ".slang-module";
        // The session owns the loaded module through linking, including
        // delayed selection of a pruned branch.
        auto *module = session->loadModuleFromIRBlob(library->name.c_str(), path.c_str(), blob.get(),
                                                     diagnostics.writeRef());
        report_diagnostics(diagnostics.get());
        OC_ERROR_IF(!module, "Cannot load Slang library ", library->name);
        OC_ERROR_IF(module->getDefinedEntryPointCount() != 0,
                    "Shader libraries cannot define entry points: ", library->name);
        const auto layout = module->getLayout();
        OC_ERROR_IF(!layout || layout->getParameterCount() != 0,
                    "Shader libraries cannot introduce global parameters: ", library->name);
    }
}

// Keep the ordinary kernel and its continuations together. No companion
// files, process-wide pipeline registry or public RuntimeShader extensions.
vector<uint32_t> compile_wavefront(slang::ISession *session, slang::IModule *module,
                                   const sdf_wavefront::Program &program) {
    const auto count = program.entries.size() + 1;
    std::array<Slang::ComPtr<slang::IEntryPoint>, 8> entries;
    std::array<slang::IComponentType *, 9> components{module};
    if (count > entries.size()) return {};
    for (size_t i = 0; i < count; ++i) {
        const char *name = i ? program.entries[i - 1].c_str() : "main";
        if (SLANG_FAILED(module->findEntryPointByName(name, entries[i].writeRef())) || !entries[i]) return {};
        components[i + 1] = entries[i].get();
    }
    Slang::ComPtr<slang::IComponentType> linked;
    Slang::ComPtr<slang::IBlob> diagnostics, blob;
    auto result = session->createCompositeComponentType(components.data(), SlangInt(count + 1),
                                                        linked.writeRef(), diagnostics.writeRef());
    report_diagnostics(diagnostics.get());
    if (SLANG_FAILED(result) || !linked) return {};
    result = linked->getTargetCode(0, blob.writeRef(), diagnostics.writeRef());
    report_diagnostics(diagnostics.get());
    if (SLANG_FAILED(result) || !blob || blob->getBufferSize() % sizeof(uint32_t)) return {};
    const auto *words = static_cast<const uint32_t *>(blob->getBufferPointer());
    return {words, words + blob->getBufferSize() / sizeof(uint32_t)};
}

vector<uint32_t> compile_entry(slang::ISession *session, slang::IModule *module, const Stage &stage,
                               bool has_imports) {
    Slang::ComPtr<slang::IEntryPoint> entry;
    auto result = module->findEntryPointByName(stage.entry, entry.writeRef());
    OC_ERROR_IF(SLANG_FAILED(result) || !entry, "Slang entry point missing: ", stage.entry);
    slang::IComponentType *components[] = {module, entry.get()};
    Slang::ComPtr<slang::IComponentType> linked;
    Slang::ComPtr<slang::IBlob> diagnostics, blob;
    result = session->createCompositeComponentType(components, 2, linked.writeRef(), diagnostics.writeRef());
    report_diagnostics(diagnostics.get());
    OC_ERROR_IF(SLANG_FAILED(result) || !linked, "Slang composition failed for ", stage.entry);
    if (has_imports) {
        Slang::ComPtr<slang::IComponentType> composite = std::move(linked);
        result = composite->link(linked.writeRef(), diagnostics.writeRef());
        report_diagnostics(diagnostics.get());
        OC_ERROR_IF(SLANG_FAILED(result) || !linked, "Slang library link failed for ", stage.entry);
    }
    result = linked->getEntryPointCode(0, 0, blob.writeRef(), diagnostics.writeRef());
    report_diagnostics(diagnostics.get());
    OC_ERROR_IF(SLANG_FAILED(result) || !blob, "Slang SPIR-V generation failed for ", stage.entry);
    const auto *words = static_cast<const uint32_t *>(blob->getBufferPointer());
    return {words, words + blob->getBufferSize() / sizeof(uint32_t)};
}

}// namespace

ShaderCompilationBatch::ShaderCompilationBatch() noexcept
    : previous_(std::exchange(current_batch, this)) {}

ShaderCompilationBatch::~ShaderCompilationBatch() noexcept {
    current_batch = previous_;
    if (!mutex_) return;
    std::lock_guard lock(*mutex_);
    for (auto *session : sessions_) {
        if (!session) continue;
        OC_INFO_FORMAT("Slang batch releasing session with {} modules", session->getLoadedModuleCount());
        session->release();
    }
    global_->release();
}

SlangShaderCompiler::SlangShaderCompiler(SlangCompilerConfig config) noexcept
    : config_(std::move(config)) {}

bool SlangShaderCompiler::load_module_ir(uint64_t key, vector<std::byte> &blob) const {
    if (const auto it = module_ir_blobs_.find(key); it != module_ir_blobs_.end()) {
        blob = it->second;
        return true;
    }
    auto data = read_module_ir(module_ir_path(config_, key));
    if (data.empty()) return false;
    blob = data;
    remember_module_ir(key, data);
    return true;
}

void SlangShaderCompiler::remember_module_ir(uint64_t key, const vector<std::byte> &blob) const {
    if (blob.empty() || blob.size() > slang_module_ir_max_bytes) return;
    if (const auto it = module_ir_blobs_.find(key); it != module_ir_blobs_.end()) {
        module_ir_bytes_ -= it->second.size();
        it->second = blob;
        module_ir_bytes_ += blob.size();
        return;
    }
    while (!module_ir_order_.empty() &&
           (module_ir_blobs_.size() >= slang_module_ir_max_entries ||
            module_ir_bytes_ + blob.size() > slang_module_ir_max_bytes)) {
        const auto oldest = module_ir_order_.front();
        module_ir_order_.pop_front();
        if (const auto it = module_ir_blobs_.find(oldest); it != module_ir_blobs_.end()) {
            module_ir_bytes_ -= it->second.size();
            module_ir_blobs_.erase(it);
        }
    }
    module_ir_blobs_.emplace(key, blob);
    module_ir_order_.push_back(key);
    module_ir_bytes_ += blob.size();
}

void SlangShaderCompiler::store_module_ir(uint64_t key, const vector<std::byte> &blob) const {
    if (blob.empty()) return;
    const auto path = module_ir_path(config_, key);
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    write_cache_file(path, blob.data(), blob.size());
    remember_module_ir(key, blob);
}

void SlangShaderCompiler::drop_module_ir(uint64_t key) const {
    if (const auto it = module_ir_blobs_.find(key); it != module_ir_blobs_.end()) {
        module_ir_bytes_ -= it->second.size();
        module_ir_blobs_.erase(it);
        module_ir_order_.erase(std::remove(module_ir_order_.begin(), module_ir_order_.end(), key),
                               module_ir_order_.end());
    }
    std::error_code error;
    fs::remove(module_ir_path(config_, key), error);
}

SlangShaderCompiler::~SlangShaderCompiler() noexcept {
    if (global_session_) global_session_->release();
    if (library_global_session_) library_global_session_->release();
}

slang::ISession *SlangShaderCompiler::acquire_session(ShaderExecutionMode mode,
                                                     const ShaderLibraries &libraries) const noexcept {
    auto *batch = current_batch;
    // A replacement compiler may have different target capabilities. Never
    // reuse its predecessor's modules or intern different versions of a library.
    if (!batch || !libraries.empty() || (batch->mutex_ && batch->mutex_ != compile_mutex_))
        return create_session(mode, libraries);
    if (!batch->mutex_) {
        batch->mutex_ = compile_mutex_;
        batch->global_ = global_for(libraries);
        batch->global_->addRef();
    }
    auto &session = batch->sessions_[static_cast<size_t>(mode)];
    if (!session) session = create_session(mode, libraries);
    session->addRef();
    return session;
}

slang::IGlobalSession *SlangShaderCompiler::global_for(const ShaderLibraries &libraries) const noexcept {
    // GLSL IR may reference the optional 'glsl' standard module. Keep the
    // default compiler independent of that component for programs without libraries.
    auto &global = libraries.empty() ? global_session_ : library_global_session_;
    if (!global) {
        SlangGlobalSessionDesc desc;
        desc.enableGLSL = !libraries.empty();
        auto result = slang::createGlobalSession(&desc, &global);
        OC_ERROR_IF(SLANG_FAILED(result) || !global, "Slang global session creation failed");
    }
    return global;
}

slang::ISession *SlangShaderCompiler::create_session(ShaderExecutionMode mode,
                                                   const ShaderLibraries &libraries) const noexcept {
    auto *global = global_for(libraries);
    slang::TargetDesc target{};
    target.format = SLANG_SPIRV;
    target.profile = global->findProfile("spirv_1_5");
    target.floatingPointMode = SLANG_FLOATING_POINT_MODE_PRECISE;

    // Slang's texture intrinsics carry these standard-library requirements even
    // when they only emit ordinary image operations. Declaring them avoids an
    // implicit profile upgrade; SPIR-V still declares only capabilities in use.
    // Warp operations validate ballot subgroup support during source emission;
    // ray queries are enabled separately.
    vector<const char *> capabilities{
        "SPV_KHR_non_semantic_info", "SPV_GOOGLE_user_type",
        "spvDerivativeControl", "spvImageQuery", "spvImageGatherExtended",
        "spvSparseResidency", "spvMinLod", "spvFragmentFullyCoveredEXT",
        "spvGroupNonUniform", "spvGroupNonUniformBallot", "spvGroupNonUniformArithmetic"};
    if (mode == ShaderExecutionMode::ComputeRayQuery) capabilities.push_back("spvRayQueryKHR");
    if (mode == ShaderExecutionMode::RayTracingPipeline) capabilities.push_back("spvRayTracingKHR");
    vector<slang::CompilerOptionEntry> options;
    for (const auto *name : capabilities) {
        auto cap = global->findCapability(name);
        OC_ERROR_IF(cap == SLANG_CAPABILITY_UNKNOWN, "Unknown Slang capability: ", name);
        slang::CompilerOptionEntry option{};
        option.name = slang::CompilerOptionName::Capability;
        option.value.intValue0 = cap;
        options.push_back(option);
    }
    slang::CompilerOptionEntry entry_names{};
    entry_names.name = slang::CompilerOptionName::VulkanUseEntryPointName;
    entry_names.value.intValue0 = 1;
    options.push_back(entry_names);
    if (!libraries.empty()) {
        slang::CompilerOptionEntry heap_space{};
        heap_space.name = slang::CompilerOptionName::BindlessSpaceIndex;
        heap_space.value.intValue0 = library_heap_set;
        options.push_back(heap_space);
    }
    target.compilerOptionEntries = options.data();
    target.compilerOptionEntryCount = uint32_t(options.size());

    // The caller supplies the directory shared by installed and in-tree builds.
    string builtin_dir = config_.builtin_directory.string();
    const char *search_paths[] = {builtin_dir.c_str()};

    slang::SessionDesc session_desc{};
    session_desc.targets                 = &target;
    session_desc.targetCount             = 1;
    session_desc.searchPaths             = search_paths;
    session_desc.searchPathCount         = 1;
    session_desc.defaultMatrixLayoutMode = SLANG_MATRIX_LAYOUT_ROW_MAJOR;
    session_desc.allowGLSLSyntax = !libraries.empty();

    slang::ISession *session = nullptr;
    auto result = global->createSession(session_desc, &session);
    OC_ERROR_IF(SLANG_FAILED(result) || !session, "Slang target session creation failed");
    load_libraries(session, libraries);
    return session;
}

ShaderProgram SlangShaderCompiler::compile_program(const Function &function, uint3 workgroup_size,
                                                      const ShaderCompilationContext &context,
                                                      const FunctionRequirements *requirements) const noexcept {
    OC_ERROR_IF(function.has_raster_interface(),
                "Raster shader compilation requires a raster pipeline");
    switch_profile::Scope profile{"SlangShaderCompiler::compile_program", "slang"};
    std::lock_guard lock(*compile_mutex_);
    const auto mode = context.execution_mode;
    const bool native = mode == ShaderExecutionMode::RayTracingPipeline;
    const bool query = mode == ShaderExecutionMode::ComputeRayQuery;
    OC_ERROR_IF(query && !config_.has_ray_query, "Slang ray query unavailable on device");
    OC_ERROR_IF(native && !config_.has_ray_tracing_pipeline, "Slang native ray tracing pipeline unavailable on device");
    const char *label = mode_label(mode);
    const auto builtins = builtin_hash(config_.builtin_directory);
    auto defines = shader_defines(config_, context.options, mode, workgroup_size);
    // Optional throughput experiment for ordinary compute only. Keep explicit
    // software/native modes, all trace kernels and default rounding strict.
    if (mode == ShaderExecutionMode::Compute && !config_.supports_native_float32_fma &&
        context.options.float32_fma_mode == Float32FmaMode::Auto) {
        if (const auto *env = std::getenv("OC_ALLOW_UNFUSED_FMA"); env && string_view(env) == "1")
            defines += "#define OC_ALLOW_UNFUSED_FMA 1\n";
    }
    const auto cache_dir = config_.cache_directory / "slang_cache";
    const auto *wave_override = std::getenv("OC_SDF_WAVEFRONT");
    const auto *di_override = std::getenv("OC_SDF_DI");
    const bool di_candidate = context.description == "ReSTIR DI visibility and spatiotemporal reuse" &&
                              (!di_override || string_view(di_override) != "0");
    const bool wave_candidate = mode == ShaderExecutionMode::ComputeSoftwareTrace &&
        (context.description == "ReSTIR GI shared PT initial candidates" || di_candidate) && config_.supports_warp32 &&
        (!wave_override || string_view(wave_override) != "0");
    const bool reuse = context.options.reuse_static_program && !native && requirements && !requirements->has_host_branches;
    uint64_t identity{};
    if (reuse) {
        // Code, not captured addresses, determines the module. The caller builds
        // a fresh KernelCode (including its descriptor layout) on every edit.
        const auto &libs = requirements->libraries;
        const auto dependencies = FloatControls{config_, false}.cache_key(builtins, global_for(libs), libs);
        identity = hash64(function.hash(), requirements->expression_types, function.grid_dim(),
                          context.argument_uniform_bytes, context.description, mode, defines, dependencies, wave_candidate);
        if (auto it = compute_files_.find(identity); it != compute_files_.end()) {
            auto spirv = read_spirv(cache_dir / (it->second + ".spv"));
            if (!spirv.empty()) {
                OC_INFO_FORMAT("shader SPIR-V program reuse: {}.spv", it->second);
                return {mode, {{ShaderStage::Compute, "main", std::move(spirv)}}};
            }
            compute_files_.erase(it);
        }
    }
    auto [body, function_name, requires_half_rte, libraries] = AstToSlangSource::generate(
        function, context, config_.code_obfuscation, config_.supports_warp32);
    OC_ERROR_IF(body.empty(), "Slang source missing for ", function_name);
    FloatControls controls{config_, requires_half_rte};
    if (config_.independent_float32_rounding && (config_.rte_widths & 2u) && config_.preserve_float32 &&
        defines.find("OC_NATIVE_FLOAT32_FMA") == string::npos && defines.find("OC_ALLOW_UNFUSED_FMA") == string::npos &&
        slang_fma::specialize(body)) {
        controls.square_rte = true;
        defines += "#define OC_FMA_SQUARES 1\n";
    }
    const string source = defines + device_builtins() + body;
    auto wavefront = wave_candidate && libraries.empty()
        ? (di_candidate ? sdf_wavefront::lower_di(source) : sdf_wavefront::lower(source)) : std::nullopt;
    const auto &compiled_source = wavefront ? wavefront->source : source;
    const auto stages = native ? span<const Stage>(native_stages) : span<const Stage>(compute_stages);
    auto key = hash64(controls.cache_key(builtins, global_for(libraries), libraries),
                      compiled_source, context.description, string_view(label));
    for (const auto &stage : stages) key = hash64(key, stage.stage, string_view(stage.entry));
    const string program_key = ocarina::format("{}_{}_{:x}", function_name, label, key);
    fs::create_directories(cache_dir);
    Slang::ComPtr<slang::ISession> session;
    Slang::ComPtr<slang::IModule> module;
    ShaderProgram program{mode, {}};
    for (const auto &stage : stages) {
        const string name = ocarina::format("{}_{}_{}", program_key, stage.label, stage.entry);
        const auto path = cache_dir / (name + ".spv");
        const auto diagnostic = cache_dir / (name + ".slang");
        if (!fs::exists(diagnostic)) write_cache_file(diagnostic, compiled_source.data(), compiled_source.size());
        auto spirv = read_spirv(path);
        if (spirv.empty()) {
            OC_INFO_FORMAT("shader SPIR-V cache miss: {}.spv", name);
            const auto start = std::chrono::steady_clock::now();
            if (!module) {
                session.attach(acquire_session(mode, libraries));
                Slang::ComPtr<slang::IBlob> diagnostics;
                module = session->loadModuleFromSourceString(program_key.c_str(), nullptr, compiled_source.c_str(), diagnostics.writeRef());
                report_diagnostics(diagnostics.get());
                if (wavefront) {
                    if (module) spirv = compile_wavefront(session.get(), module.get(), *wavefront);
                    if (spirv.empty()) {
                        OC_WARNING("SDF staging unavailable, compiling the synchronous entry");
                        module = session->loadModuleFromSourceString((program_key + "_direct").c_str(), nullptr,
                                                                     source.c_str(), diagnostics.writeRef());
                        report_diagnostics(diagnostics.get());
                    }
                }
                OC_ERROR_IF(!module, "Slang source failed for ", diagnostic.string());
            }
            if (spirv.empty()) spirv = compile_entry(session.get(), module.get(), stage, !libraries.empty());
            finalize_spirv(spirv, mode, controls, !libraries.empty());
            write_cache_file(path, spirv.data(), spirv.size() * sizeof(uint32_t));
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            OC_INFO_FORMAT("task Slang compile {}.slang is take {} ms", name, ms);
        } else {
            OC_INFO_FORMAT("shader SPIR-V cache hit: {}.spv", name);
        }
        if (reuse) {
            if (compute_files_.size() >= 64u) compute_files_.clear();
            compute_files_.emplace(identity, name);
        }
        program.modules.push_back({stage.stage, stage.entry, std::move(spirv)});
    }
    return program;
}

ShaderProgram SlangShaderCompiler::compile_raster_program(const Function &vertex,
                                                            const Function &fragment,
                                                            const ShaderCompilationContext &context) const noexcept {
    switch_profile::Scope profile{"SlangShaderCompiler::compile_raster_program", "slang"};
    std::lock_guard lock(*compile_mutex_);
    const auto builtins = builtin_hash(config_.builtin_directory);
    auto emitted = AstToSlangSource::generate_raster_pipeline(
        vertex, fragment, context, config_.code_obfuscation, config_.supports_warp32);
    OC_ERROR_IF(emitted.vertex.source.empty() || emitted.fragment.source.empty(),
                "Raster Slang source generation failed for ", context.description);

    constexpr Stage raster_stages[] = {
        {ShaderStage::Vertex, "vertex", "main"},
        {ShaderStage::Fragment, "fragment", "main"},
    };
    const EmittedSlangSource *bodies[] = {&emitted.vertex, &emitted.fragment};
    const string preamble = shader_defines(config_, context.options, ShaderExecutionMode::Compute,
                                           make_uint3(1u)) + device_builtins();

    const auto cache_dir = config_.cache_directory / "slang_cache";
    fs::create_directories(cache_dir);
    ShaderProgram program{ShaderExecutionMode::Compute, {}};
    for (size_t index = 0u; index < 2u; ++index) {
        const auto &libraries = bodies[index]->libraries;
        const FloatControls controls{config_, bodies[index]->requires_half_rte};
        const string source = preamble + bodies[index]->source;
        const auto key = hash64(controls.cache_key(builtins, global_for(libraries), libraries),
                                source, raster_stages[index].stage);
        const string name = ocarina::format(
            "ocarina_raster_{}_{}_{:x}", context.description, index == 0u ? "vert" : "frag", key);
        const auto path = cache_dir / (name + ".spv");
        const auto diagnostic = cache_dir / (name + ".slang");
        if (!fs::exists(diagnostic)) write_cache_file(diagnostic, source.data(), source.size());
        auto spirv = read_spirv(path);
        if (spirv.empty()) {
            OC_INFO_FORMAT("raster shader SPIR-V cache miss: {}.spv", name);
            const auto start = std::chrono::steady_clock::now();
            Slang::ComPtr<slang::ISession> session;
            session.attach(acquire_session(ShaderExecutionMode::Compute, libraries));
            Slang::ComPtr<slang::IBlob> diagnostics;
            auto *module = session->loadModuleFromSourceString(name.c_str(), nullptr, source.c_str(), diagnostics.writeRef());
            report_diagnostics(diagnostics.get());
            OC_ERROR_IF(!module, "Slang raster source failed for ", diagnostic.string());
            spirv = compile_entry(session.get(), module, raster_stages[index], !libraries.empty());
            finalize_spirv(spirv, program.execution_mode, controls, !libraries.empty());
            write_cache_file(path, spirv.data(), spirv.size() * sizeof(uint32_t));
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            OC_INFO_FORMAT("task Slang raster compile {}.slang is take {} ms", name, ms);
        } else {
            OC_INFO_FORMAT("raster shader SPIR-V cache hit: {}.spv", name);
        }
        program.modules.push_back({raster_stages[index].stage, raster_stages[index].entry, std::move(spirv)});
    }
    return program;
}

// ── Branch pruning ───────────────────────────────────────────────────────────

struct SlangPrunedStage::State {
    // Slang may retain source locations while modules are alive; keep every
    // module source string until after the modules and session are released.
    vector<string> module_sources;
    std::shared_ptr<std::mutex> compiler_mutex;
    Slang::ComPtr<slang::IGlobalSession> global_session;
    Slang::ComPtr<slang::ISession> session;
    Slang::ComPtr<slang::IModule> header;
    Slang::ComPtr<slang::IModule> core;
    Slang::ComPtr<slang::IEntryPoint> entry_point;
    struct Branch {
        Slang::ComPtr<slang::IModule> true_module;
        Slang::ComPtr<slang::IModule> false_module;
    };
    vector<Branch> branches;
    vector<std::function<bool()>> detectors;
    ShaderExecutionMode mode{ShaderExecutionMode::Compute};
    ShaderStage stage{ShaderStage::Compute};
    bool has_libraries{};
    string cache_prefix;
    fs::path cache_dir;
    FloatControls controls;
    // Compute has one final variant per branch key. Only raster needs to reuse
    // a stage when the other stage's branch outcomes change.
    std::unordered_map<string, vector<uint32_t>> raster_variants;
};

SlangPrunedStage::SlangPrunedStage(std::shared_ptr<State> state) noexcept
    : state_(std::move(state)) {}

SlangPrunedStage::~SlangPrunedStage() noexcept = default;

const vector<std::function<bool()>> &SlangPrunedStage::conditions() const noexcept {
    return state_->detectors;
}

ShaderProgram SlangPrunedStage::link(const vector<bool> &conditions) const noexcept {
    OC_ERROR_IF(state_->detectors.size() != conditions.size(),
                "Branch pruning condition count mismatch for '", state_->cache_prefix, "'");
    string bits;
    bits.reserve(conditions.size());
    for (bool value : conditions) bits.push_back(value ? '1' : '0');
    std::lock_guard lock(*state_->compiler_mutex);
    vector<uint32_t> spirv;
    if (auto iter = state_->raster_variants.find(bits); iter != state_->raster_variants.end()) {
        spirv = iter->second;
    } else {
        const auto path = state_->cache_dir / (state_->cache_prefix + "_" + bits + ".spv");
        spirv = read_spirv(path);
        if (!spirv.empty()) {
            OC_INFO_FORMAT("pruned shader SPIR-V cache hit: {}", path.string());
        }
    }
    if (spirv.empty()) {
        const string name = state_->cache_prefix + "_" + bits;
        OC_INFO_FORMAT("pruned shader SPIR-V cache miss: {}.spv", name);
        const auto start = std::chrono::steady_clock::now();
        vector<slang::IComponentType *> components;
        components.reserve(3u + state_->branches.size());
        components.push_back(state_->core.get());
        components.push_back(state_->entry_point.get());
        components.push_back(state_->header.get());
        for (size_t index = 0u; index < state_->branches.size(); ++index) {
            components.push_back(conditions[index] ? state_->branches[index].true_module.get()
                                                   : state_->branches[index].false_module.get());
        }
        Slang::ComPtr<slang::IComponentType> composite;
        Slang::ComPtr<slang::IBlob> diagnostics;
        auto result = state_->session->createCompositeComponentType(
            components.data(), SlangInt(components.size()), composite.writeRef(), diagnostics.writeRef());
        report_diagnostics(diagnostics.get());
        OC_ERROR_IF(SLANG_FAILED(result) || !composite, "Slang branch composition failed for ", name);
        Slang::ComPtr<slang::IComponentType> linked;
        Slang::ComPtr<slang::IBlob> link_diagnostics;
        result = composite->link(linked.writeRef(), link_diagnostics.writeRef());
        report_diagnostics(link_diagnostics.get());
        OC_ERROR_IF(SLANG_FAILED(result) || !linked, "Slang branch link failed for ", name);
        Slang::ComPtr<slang::IBlob> code_diagnostics, blob;
        result = linked->getEntryPointCode(0, 0, blob.writeRef(), code_diagnostics.writeRef());
        report_diagnostics(code_diagnostics.get());
        OC_ERROR_IF(SLANG_FAILED(result) || !blob, "Slang SPIR-V generation failed for ", name);
        const auto *words = static_cast<const uint32_t *>(blob->getBufferPointer());
        spirv.assign(words, words + blob->getBufferSize() / sizeof(uint32_t));
        finalize_spirv(spirv, state_->mode, state_->controls, state_->has_libraries);
        const auto path = state_->cache_dir / (name + ".spv");
        write_cache_file(path, spirv.data(), spirv.size() * sizeof(uint32_t));
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        OC_INFO_FORMAT("task Slang link {} is take {} ms", name, ms);
    }
    if (state_->stage != ShaderStage::Compute) state_->raster_variants.try_emplace(std::move(bits), spirv);
    ShaderProgram program{state_->mode, {}};
    program.modules.push_back({state_->stage, "main", std::move(spirv)});
    return program;
}

vector<bool> SlangPrunedStage::evaluate_conditions() const {
    vector<bool> conditions;
    conditions.reserve(state_->detectors.size());
    for (const auto &test : state_->detectors) conditions.push_back(test());
    return conditions;
}

vector<ShaderProgram> SlangPrunedStage::link_many(const vector<vector<bool>> &conditions,
                                                  uint32_t workers) const {
    if (conditions.empty()) return {};
    struct Job {
        string bits;
        string name;
        vector<uint32_t> spirv;
        Slang::ComPtr<slang::IComponentType> linked;
        bool failed{};
    };
    vector<Job> jobs;
    jobs.reserve(conditions.size());
    const auto batch_start = std::chrono::steady_clock::now();
    std::lock_guard lock(*state_->compiler_mutex);
    for (const auto &condition_set : conditions) {
        OC_ERROR_IF(state_->detectors.size() != condition_set.size(),
                    "Branch pruning condition count mismatch for '", state_->cache_prefix, "'");
        Job job;
        job.bits.reserve(condition_set.size());
        for (bool value : condition_set) job.bits.push_back(value ? '1' : '0');
        job.name = state_->cache_prefix + "_" + job.bits;
        if (auto iter = state_->raster_variants.find(job.bits); iter != state_->raster_variants.end()) {
            job.spirv = iter->second;
        } else {
            const auto path = state_->cache_dir / (job.name + ".spv");
            job.spirv = read_spirv(path);
            if (!job.spirv.empty()) OC_INFO_FORMAT("pruned shader SPIR-V cache hit: {}", path.string());
        }
        jobs.push_back(std::move(job));
    }
    vector<size_t> pending;
    pending.reserve(jobs.size());
    for (size_t index = 0u; index < jobs.size(); ++index) {
        auto &job = jobs[index];
        if (!job.spirv.empty()) continue;
        OC_INFO_FORMAT("pruned shader SPIR-V cache miss: {}.spv", job.name);
        const auto &condition_set = conditions[index];
        vector<slang::IComponentType *> components;
        components.reserve(3u + state_->branches.size());
        components.push_back(state_->core.get());
        components.push_back(state_->entry_point.get());
        components.push_back(state_->header.get());
        for (size_t branch = 0u; branch < state_->branches.size(); ++branch) {
            components.push_back(condition_set[branch] ? state_->branches[branch].true_module.get()
                                                       : state_->branches[branch].false_module.get());
        }
        Slang::ComPtr<slang::IComponentType> composite;
        Slang::ComPtr<slang::IBlob> diagnostics;
        auto result = state_->session->createCompositeComponentType(
            components.data(), SlangInt(components.size()), composite.writeRef(), diagnostics.writeRef());
        report_diagnostics(diagnostics.get());
        OC_ERROR_IF(SLANG_FAILED(result) || !composite, "Slang branch composition failed for ", job.name);
        Slang::ComPtr<slang::IComponentType> linked;
        Slang::ComPtr<slang::IBlob> link_diagnostics;
        result = composite->link(linked.writeRef(), link_diagnostics.writeRef());
        report_diagnostics(link_diagnostics.get());
        OC_ERROR_IF(SLANG_FAILED(result) || !linked, "Slang branch link failed for ", job.name);
        job.linked = ocarina::move(linked);
        pending.push_back(index);
    }
    parallel_for_local(pending.size(), workers, [&](size_t pending_index) {
        auto &job = jobs[pending[pending_index]];
        Slang::ComPtr<slang::IBlob> diagnostics, blob;
        const auto result = job.linked->getEntryPointCode(0, 0, blob.writeRef(), diagnostics.writeRef());
        report_diagnostics(diagnostics.get());
        if (SLANG_FAILED(result) || !blob) {
            job.failed = true;
            return;
        }
        const auto *words = static_cast<const uint32_t *>(blob->getBufferPointer());
        job.spirv.assign(words, words + blob->getBufferSize() / sizeof(uint32_t));
        finalize_spirv(job.spirv, state_->mode, state_->controls, state_->has_libraries);
        const auto path = state_->cache_dir / (job.name + ".spv");
        write_cache_file(path, job.spirv.data(), job.spirv.size() * sizeof(uint32_t));
    });
    for (const auto &job : jobs) {
        if (job.failed) OC_ERROR("Slang SPIR-V generation failed for ", job.name);
    }
    if (!pending.empty()) {
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - batch_start).count();
        OC_INFO_FORMAT("task Slang link {} variants ({} cache misses) is take {} ms",
                       jobs.size(), pending.size(), ms);
    }
    vector<ShaderProgram> programs;
    programs.reserve(jobs.size());
    for (auto &job : jobs) {
        if (state_->stage != ShaderStage::Compute)
            state_->raster_variants.try_emplace(std::move(job.bits), job.spirv);
        ShaderProgram program{state_->mode, {}};
        program.modules.push_back({state_->stage, "main", std::move(job.spirv)});
        programs.push_back(std::move(program));
    }
    return programs;
}

std::shared_ptr<SlangPrunedStage> SlangShaderCompiler::compile_pruned_impl(
    const Function &vertex, const Function &fragment, bool raster, bool vertex_stage,
    uint3 workgroup_size, const ShaderCompilationContext &context) const noexcept {
    std::lock_guard lock(*compile_mutex_);
    const auto mode = raster ? ShaderExecutionMode::Compute : context.execution_mode;
    OC_ERROR_IF(mode == ShaderExecutionMode::RayTracingPipeline,
                "Branch pruning is not supported with the native ray tracing pipeline; "
                "use Compute, ComputeRayQuery, or ComputeSoftwareTrace");
    const bool query = mode == ShaderExecutionMode::ComputeRayQuery;
    OC_ERROR_IF(query && !config_.has_ray_query, "Slang ray query unavailable on device");
    const ShaderStage stage_flag = raster
        ? (vertex_stage ? ShaderStage::Vertex : ShaderStage::Fragment)
        : ShaderStage::Compute;
    const string label = raster ? (vertex_stage ? "vertex" : "fragment") : mode_label(mode);

    EmittedSlangPrunedStage emitted;
    if (raster) {
        auto pipeline = AstToSlangSource::generate_raster_pruned(
            vertex, fragment, context, config_.code_obfuscation, config_.supports_warp32);
        emitted = vertex_stage ? ocarina::move(pipeline.vertex) : ocarina::move(pipeline.fragment);
    } else {
        emitted = AstToSlangSource::generate_pruned(
            vertex, context, config_.code_obfuscation, config_.supports_warp32);
    }
    const auto builtins = builtin_hash(config_.builtin_directory);
    const FloatControls controls{config_, emitted.requires_half_rte};
    const string defines = shader_defines(config_, context.options, mode, workgroup_size);
    const string header_source = defines + device_builtins() + emitted.header_source;
    const string core_source = defines + emitted.core_source;
    vector<string> true_sources, false_sources;
    true_sources.reserve(emitted.branches.size());
    false_sources.reserve(emitted.branches.size());
    for (const auto &branch : emitted.branches) {
        true_sources.push_back(defines + branch.true_source);
        false_sources.push_back(defines + branch.false_source);
    }

    const auto dependency_key = controls.cache_key(builtins, global_for(emitted.libraries), emitted.libraries);
    // Module identity is deliberately independent of the stage description and
    // of the other branch bodies. Header dependencies are folded into core and
    // branch keys because those modules import type_header.
    const auto module_environment = hash64(
        slang_module_ir_cache_version, dependency_key, builtins, static_cast<uint32_t>(mode),
        static_cast<uint32_t>(stage_flag), string_view(label), config_.supports_warp32,
        config_.supports_native_float32_fma, config_.has_ray_query, config_.has_ray_tracing_pipeline,
        config_.preserve_float32, config_.preserve_float16, config_.rte_widths,
        config_.independent_float32_rounding, config_.code_obfuscation, context.argument_uniform_bytes, defines);
    const auto header_key = hash64(module_environment, string_view("type_header"), header_source);
    auto key = hash64(dependency_key, header_source, core_source,
                      context.description, string_view(label), stage_flag);
    for (size_t index = 0u; index < emitted.branches.size(); ++index) {
        key = hash64(key, true_sources[index], false_sources[index]);
    }

    const auto cache_dir = config_.cache_directory / "slang_cache";
    fs::create_directories(cache_dir);
    const string cache_prefix = raster
        ? ocarina::format("ocarina_pruned_raster_{}_{}_{:x}", context.description, label, key)
        : ocarina::format("ocarina_pruned_{}_{:x}", emitted.function_name, key);

    const auto diagnostic = cache_dir / (cache_prefix + ".slang");
    if (!fs::exists(diagnostic)) {
        string debug = "// type_header\n" + header_source + "\n// core\n" + core_source + "\n";
        for (size_t index = 0u; index < emitted.branches.size(); ++index) {
            debug += "// branch_" + std::to_string(index) + " true\n" + true_sources[index] +
                     "\n// branch_" + std::to_string(index) + " false\n" + false_sources[index] + "\n";
        }
        write_cache_file(diagnostic, debug.data(), debug.size());
    }

    Slang::ComPtr<slang::ISession> session;
    session.attach(create_session(mode, emitted.libraries));
    auto load_module = [&](const string &name, const string &source, uint64_t module_key) {
        vector<std::byte> cached;
        if (load_module_ir(module_key, cached)) {
            Slang::ComPtr<slang::IBlob> blob, diagnostics;
            blob.attach(slang_createBlob(cached.data(), cached.size()));
            if (blob) {
                // ISession keeps ownership of loaded modules; the returned pointer is
                // borrowed, so let ComPtr add its own reference instead of attaching.
                Slang::ComPtr<slang::IModule> module;
                module = session->loadModuleFromIRBlob(name.c_str(), nullptr, blob.get(), diagnostics.writeRef());
                if (module) return module;
            }
            drop_module_ir(module_key);
        }
        Slang::ComPtr<slang::IBlob> diagnostics;
        Slang::ComPtr<slang::IModule> module;
        module = session->loadModuleFromSourceString(name.c_str(), nullptr, source.c_str(), diagnostics.writeRef());
        report_diagnostics(diagnostics.get());
        OC_ERROR_IF(!module, "Slang branch-pruning module failed to load: ", name);
        Slang::ComPtr<slang::IBlob> serialized;
        const auto serialize_result = module->serialize(serialized.writeRef());
        if (!SLANG_FAILED(serialize_result) && serialized && serialized->getBufferSize() > 0) {
            vector<std::byte> blob(static_cast<size_t>(serialized->getBufferSize()));
            std::memcpy(blob.data(), serialized->getBufferPointer(), blob.size());
            store_module_ir(module_key, blob);
        }
        return module;
    };
    const auto modules_start = std::chrono::steady_clock::now();
    Slang::ComPtr<slang::IModule> header = load_module("type_header", header_source, header_key);
    auto state = std::make_shared<SlangPrunedStage::State>();
    for (size_t index = 0u; index < emitted.branches.size(); ++index) {
        SlangPrunedStage::State::Branch branch;
        const string true_name = "branch_" + std::to_string(index) + "_true";
        const string false_name = "branch_" + std::to_string(index) + "_false";
        const auto true_key = hash64(module_environment, true_name, true_sources[index], header_key);
        const auto false_key = hash64(module_environment, false_name, false_sources[index], header_key);
        branch.true_module = load_module(true_name, true_sources[index], true_key);
        branch.false_module = load_module(false_name, false_sources[index], false_key);
        state->branches.push_back(ocarina::move(branch));
    }
    const auto core_key = hash64(module_environment, string_view("core_source"), core_source, header_key);
    Slang::ComPtr<slang::IModule> core = load_module("core_source", core_source, core_key);
    Slang::ComPtr<slang::IEntryPoint> entry;
    auto result = core->findEntryPointByName("main", entry.writeRef());
    OC_ERROR_IF(SLANG_FAILED(result) || !entry, "Slang branch-pruning entry point missing: main");
    const double modules_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - modules_start).count();
    OC_INFO_FORMAT("task Slang pruned modules {} is take {} ms", cache_prefix, modules_ms);

    state->module_sources.push_back(header_source);
    state->module_sources.push_back(core_source);
    for (size_t index = 0u; index < emitted.branches.size(); ++index) {
        state->module_sources.push_back(true_sources[index]);
        state->module_sources.push_back(false_sources[index]);
    }
    state->compiler_mutex = compile_mutex_;
    state->has_libraries = !emitted.libraries.empty();
    state->global_session = session->getGlobalSession();
    state->session = session;
    state->header = header;
    state->core = core;
    state->entry_point = entry;
    state->detectors.reserve(emitted.branches.size());
    for (auto &branch : emitted.branches) state->detectors.push_back(ocarina::move(branch.condition_detector));
    state->mode = mode;
    state->stage = stage_flag;
    state->cache_prefix = cache_prefix;
    state->cache_dir = cache_dir;
    state->controls = controls;
    return std::make_shared<SlangPrunedStage>(ocarina::move(state));
}

std::shared_ptr<SlangPrunedStage> SlangShaderCompiler::compile_pruned_stage(
    const Function &function, uint3 workgroup_size, const ShaderCompilationContext &context) const noexcept {
    OC_ERROR_IF(function.has_raster_interface(),
                "Raster shader compilation requires a raster pipeline");
    return compile_pruned_impl(function, function, false, false, workgroup_size, context);
}

std::shared_ptr<SlangPrunedStage> SlangShaderCompiler::compile_pruned_raster_stage(
    const Function &vertex, const Function &fragment, bool vertex_stage,
    const ShaderCompilationContext &context) const noexcept {
    return compile_pruned_impl(vertex, fragment, true, vertex_stage, make_uint3(1u), context);
}

}// namespace ocarina
