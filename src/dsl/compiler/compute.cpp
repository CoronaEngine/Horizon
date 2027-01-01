#include "compute.h"
#include "ast/function_requirements.h"
#include "generator/slang/trace_requirements.h"
#include "generator/slang/ast_to_slang_source.h"
#include "generator/slang/shader_parameters.h"
#include "generator/slang/software_trace_config.h"

#include <atomic>
#include <map>
#include <stdexcept>
#include <thread>

namespace ocarina {
TraceCapabilities trace_capabilities(const TargetCapabilities &caps) {
    const auto *force = std::getenv("OC_SOFTWARE_TRACE");
    if ((!force || std::string_view(force) != "1") && caps.accelerationStructure &&
        (caps.rayQuery || caps.rayTracingPipeline))
        return {.ray_query = caps.rayQuery, .ray_tracing_pipeline = caps.rayTracingPipeline};
    return {.software = caps.bufferDeviceAddress && caps.shaderInt64};
}
static ShaderExecutionMode select_mode(const FunctionRequirements &requirements, ShaderCompileOptions options,
                                       const TargetCapabilities &caps, const string &name) {
    if (requirements.uses_subgroup && (!caps.subgroupBasic ||
        (requirements.uses_subgroup_arithmetic && !caps.subgroupArithmetic) ||
        (requirements.uses_subgroup_ballot && !caps.subgroupBallot)))
        throw std::runtime_error("Required compute subgroup operations are unavailable");
    if (options.float32_fma_mode == Float32FmaMode::Native && !caps.shaderFmaFloat32)
        throw std::runtime_error("Native FP32 FMA unavailable");
    const auto selected = select_trace_mode(options.trace_mode, trace_capabilities(caps), requirements.uses_trace,
                                            native_trace_compatible(requirements));
    using Error = TraceModeSelectionError;
    const std::string shader = "shader '" + std::string(name.c_str()) + "'";
    switch (selected.error) {
        case Error::None:
            // Report invalid environment settings before entering the noexcept Slang compiler.
            if (selected.execution_mode == ShaderExecutionMode::ComputeSoftwareTrace)
                (void)detail::software_sdf_resolution();
            return selected.execution_mode;
        case Error::InvalidMode: throw std::invalid_argument("Invalid trace mode for " + shader);
        case Error::RayQueryUnavailable: throw std::runtime_error("RayQuery unavailable for " + shader);
        case Error::PipelineUnavailable: throw std::runtime_error("RayTracingPipeline unavailable for " + shader);
        case Error::NativeIncompatible: {
            std::string reasons;
            for (const auto &source : requirements.diagnostic_sources) {
                if (!reasons.empty()) reasons += ", ";
                reasons += source.c_str();
            }
            throw std::runtime_error("RayTracingPipeline incompatible with " + shader + ": " + reasons);
        }
        default: throw std::runtime_error("No supported trace path for " + shader);
    }
}


ShaderExecutionMode select_mode(const Function &function, ShaderCompileOptions options,
                                const TargetCapabilities &caps, const string &name) {
    return select_mode(analyze_function_requirements(function), options, caps, name);
}

namespace detail {

void Parameters::capture(const Type *type, Target target, uint32_t offset, Usage usage, const MemoryBlock &block) {
    const auto bytes = ShaderParameterLayout::size(type->tag());
    if (!bytes) return;
    if (!block.owner || !block.resource || block.size != bytes)
        throw std::invalid_argument("Unbound or invalid shader resource");
    // The function's storage policy has already resolved the element type.
    if (type->is_buffer() && block.resource->element_stride != type->element()->size())
        throw std::invalid_argument("Buffer element stride does not match the shader storage type");
    (void)record(target, offset, bytes);
    block.resource->bind(*this, target, offset, usage);
}

namespace {
struct CompilerSlot {
    SlangCompilerConfig config;
    std::shared_ptr<SlangShaderCompiler> compiler;

    std::shared_ptr<SlangShaderCompiler> get(SlangCompilerConfig next) {
        if (!compiler || config != next) {
            compiler = std::make_shared<SlangShaderCompiler>(next);
            config = std::move(next);
        }
        return compiler;
    }
};
// Borrow a private compiler only while this pool worker drains a batch.
// Nothing that owns Slang state survives on the host's long-lived threads.
thread_local CompilerSlot *worker_slot = nullptr;
std::atomic<const KernelExecutor *> executor{nullptr};

void run_compile_worker(const std::function<void()> &work) {
    if (worker_slot) return work();
    CompilerSlot slot;
    struct ResetSlot { ~ResetSlot() { worker_slot = nullptr; } } reset;
    worker_slot = &slot;
    ShaderCompilationBatch batch;
    work();
}
} // namespace

std::shared_ptr<SlangShaderCompiler> shader_compiler(const TargetCapabilities &caps) {
    auto &files = ShaderFiles::instance();
    SlangCompilerConfig config;
    config.builtin_directory = files.runtime_directory() / "slang";
    config.cache_directory = files.cache_directory();
    config.has_ray_query = caps.rayQuery;
    config.has_ray_tracing_pipeline = caps.rayTracingPipeline;
    // Each group of 32 lanes consumes a separate word of the subgroup ballot.
    config.supports_warp32 = caps.subgroupSize >= 32u && caps.subgroupSize <= 128u &&
                             caps.subgroupSize % 32u == 0u && caps.subgroupBallot;
    config.supports_native_float32_fma = caps.shaderFmaFloat32;
    config.preserve_float32 = caps.signedZeroInfNanPreserveFloat32;
    config.preserve_float16 = caps.signedZeroInfNanPreserveFloat16;
    config.rte_widths = uint32_t(caps.roundingModeRTEFloat16) | (uint32_t(caps.roundingModeRTEFloat32) << 1u)
                      | (uint32_t(caps.roundingModeRTEFloat64) << 2u);
    config.independent_float32_rounding = caps.independentFloat32Rounding;
    config.code_obfuscation = Env::code_obfuscation();
    if (worker_slot) return worker_slot->get(std::move(config));
    static std::mutex mutex;
    static CompilerSlot slot;
    std::lock_guard lock(mutex);
    return slot.get(std::move(config));
}

struct KernelCode {
    shared_ptr<Function> function;
    ShaderParameterLayout layout;
    UniformLayout uniforms;
    shared_ptr<SlangPrunedStage> pruned;
    uint3 group, grid;
    ktm::uvec3 limits;
    ShaderExecutionMode mode;
    bool sampled_texture_inputs = false;
    uint32_t argument_uniform_bytes{};
    std::mutex mutex;
    std::map<string, KernelVariant> variants;

    explicit KernelCode(shared_ptr<Function> fn)
        : function(std::move(fn)), layout(*function), uniforms(uniform_layout(*function)) {}

    KernelVariant make_variant(ShaderProgram program, string key) const {
        KernelVariant variant;
        variant.key = std::move(key);
        if (program.execution_mode == ShaderExecutionMode::RayTracingPipeline) {
            auto &shader = variant.rays;
            shader.pushBytes = layout.push_bytes();
            shader.uniformBytes = uniforms.value_size;
            for (auto &module : program.modules) {
                auto take = [&](auto &code, auto &entry) {
                    code = std::move(module.spirv);
                    entry = std::move(module.entry);
                };
                switch (module.stage) {
                    case ShaderStage::RayGen: take(shader.raygen, shader.raygenEntry); break;
                    case ShaderStage::Miss: take(shader.miss, shader.missEntry); break;
                    case ShaderStage::ClosestHit: take(shader.closestHit, shader.closestHitEntry); break;
                    default: throw std::runtime_error("Unexpected ray tracing stage");
                }
            }
            return variant;
        }
        if (program.modules.size() != 1 || program.modules.front().stage != ShaderStage::Compute)
            throw std::runtime_error("Expected a compute entry point");
        auto &module = program.modules.front();
        variant.compute = Compute::RuntimeShader{
            std::move(module.spirv), std::move(module.entry), layout.push_bytes(),
            argument_uniform_bytes ? argument_uniform_bytes : uniforms.value_size};
        return variant;
    }
};

ShaderExecutionMode execution_mode(const KernelCode &kernel) { return kernel.mode; }
const UniformLayout &kernel_uniforms(const KernelCode &kernel) { return kernel.uniforms; }

shared_ptr<KernelCode> compile_code(shared_ptr<Function> fn, const TargetCapabilities &caps,
                                    ShaderCompileOptions options, const string &name) {
    if (!fn || fn->has_raster_interface()) throw std::invalid_argument("Expected a compute kernel");
    auto kernel = std::make_shared<KernelCode>(fn);
    const auto requirements = analyze_function_requirements(*fn, options.reuse_static_program);
    kernel->mode = select_mode(requirements, options, caps, name);
    kernel->limits = caps.maxGroupCount;
    auto compiler = shader_compiler(caps);
    const bool native = kernel->mode == ShaderExecutionMode::RayTracingPipeline;
    auto group = native ? make_uint3(1u) : fn->block_dim();
    if (!group.x || !group.y || !group.z) group = make_uint3(64u, 1u, 1u);
    if (group.x > caps.maxGroupSize[0] || group.y > caps.maxGroupSize[1] || group.z > caps.maxGroupSize[2] ||
        uint64_t(group.x) * group.y * group.z > caps.maxGroupInvocations)
        throw std::out_of_range("EDSL workgroup exceeds device limits");
    kernel->group = group;
    kernel->grid = kernel->mode == ShaderExecutionMode::Compute ? fn->grid_dim() : make_uint3(0u);
    if (options.sampled_texture_inputs) {
        // A callable can read both a read-only and a writable argument. Keep
        // the general load for the whole kernel if any texture is read/write.
        auto in_place = [](const Variable &v) {
            return v.type()->is_texture() && has_usage(v.usage(), Usage::READ_WRITE);
        };
        for (const auto &v : fn->arguments())
            if (in_place(v)) options.sampled_texture_inputs = false;
        for (const auto &r : fn->captured_resources())
            if (in_place(r.expression()->variable())) options.sampled_texture_inputs = false;
        kernel->sampled_texture_inputs = options.sampled_texture_inputs;
    }
    // The argument block can reuse set 3 only when no explicit uniforms occupy it.
    const bool pruned = requirements.has_host_branches;
    if (options.prefer_uniform_arguments && kernel->mode == ShaderExecutionMode::Compute &&
        !pruned && !kernel->layout.is_inline() && !kernel->uniforms.value_size) {
        const auto bytes = mem_offset(kernel->layout.extent, 16u);
        if (bytes <= caps.maxUniformBytes) kernel->argument_uniform_bytes = static_cast<uint32_t>(bytes);
    }
    ShaderCompilationContext context{options, kernel->mode, name, kernel->argument_uniform_bytes};
    if (pruned) {
        if (native) throw std::invalid_argument("Branch pruning is unsupported with native ray tracing");
        kernel->pruned = compiler->compile_pruned_stage(*fn, group, context);
    } else
        kernel->variants.emplace("", kernel->make_variant(compiler->compile_program(*fn, group, context, &requirements), ""));
    return kernel;
}

const KernelVariant *static_variant(const KernelCode &kernel) noexcept {
    return kernel.pruned ? nullptr : &kernel.variants.begin()->second;
}

const KernelVariant &select_variant(KernelCode &kernel) {
    if (!kernel.pruned) return kernel.variants.begin()->second;
    vector<bool> conditions;
    string key;
    for (const auto &test : kernel.pruned->conditions()) {
        const bool value = test();
        conditions.push_back(value);
        key += value ? '1' : '0';
    }
    std::lock_guard lock(kernel.mutex);
    if (const auto it = kernel.variants.find(key); it != kernel.variants.end()) return it->second;
    return kernel.variants.emplace(key, kernel.make_variant(kernel.pruned->link(conditions), key)).first->second;
}

DispatchArguments encode_dispatches(const KernelCode &code, ShaderArgumentPack &pack, uint3 dim,
                                    const std::vector<std::byte> &uniforms) {
    using Layout = ShaderParameterLayout;
    const auto &fn = *code.function;
    const auto &layout = code.layout;
    for (const auto &resource : fn.captured_resources()) pack.push_memory_block(resource.block());
    Parameters params(code.mode == ShaderExecutionMode::ComputeSoftwareTrace);
    params.push.resize(layout.push_bytes());
    params.uniform = uniforms;
    const bool inline_args = layout.is_inline();
    const auto base = inline_args ? Layout::inline_offset : 0u;
    const auto target = inline_args ? detail::Target::Push :
                        code.argument_uniform_bytes ? detail::Target::Uniform : detail::Target::Arguments;
    auto data = pack.argument_data();
    if (data.size() != layout.extent) throw std::invalid_argument("EDSL arguments do not match the compiled layout");
    if (inline_args) {
        if (layout.extent) std::memcpy(params.push.data() + base, data.data(), layout.extent);
    } else if (code.argument_uniform_bytes) {
        params.uniform.resize(code.argument_uniform_bytes);
        std::memcpy(params.uniform.data(), data.data(), layout.extent);
    } else {
        // Narrow scalar loads read their enclosing 32-bit word, including the last one.
        params.arguments.resize(mem_offset(layout.extent, sizeof(uint32_t)));
        std::memcpy(params.arguments.data(), data.data(), layout.extent);
        params.address_offset = Layout::params_offset;
    }
    size_t offset = 0, index = 0;
    auto capture = [&](const Variable &variable) {
        const auto *type = variable.type();
        offset = mem_offset(offset, Layout::alignment(type));
        if (Layout::size(type->tag())) {
            if (index >= pack.resources().size() || pack.resources()[index].first != offset)
                throw std::invalid_argument("Resource argument does not match the kernel signature");
            auto usage = variable.usage();
            if (code.sampled_texture_inputs && type->is_texture() && usage == Usage::READ)
                usage = Usage::SAMPLED;
            params.capture(type, target, checked_dimension(base + offset), usage,
                           pack.resources()[index++].second);
        }
        offset += Layout::size(type);
    };
    for (const auto &arg : fn.arguments()) capture(arg);
    for (const auto &resource : fn.captured_resources()) capture(resource.expression()->variable());
    if (index != pack.resources().size()) throw std::invalid_argument("Unexpected resource argument");

    auto push = std::move(params.push);
    DispatchArguments result{std::move(params), {}};
    std::memcpy(push.data() + Layout::dim_offset, &dim, 12);
    if (code.mode == ShaderExecutionMode::RayTracingPipeline) {
        if (dim.x && dim.y && dim.z)
            result.parts.push_back({ktm::uvec3{dim.x, dim.y, dim.z}, std::move(push)});
        return result;
    }

    auto groups = code.grid;
    if (!groups.x || !groups.y || !groups.z)
        for (unsigned i = 0; i < 3; ++i)
            groups[i] = dim[i] / code.group[i] + uint(dim[i] % code.group[i] != 0);
    if (!groups.x || !groups.y || !groups.z) return result;

    const auto &limits = code.limits;
    if (!limits[0] || !limits[1] || !limits[2]) throw std::invalid_argument("Invalid target group count");
    // The common case has a single push block. Large grids share all other parameters.
    for (uint64_t z = 0; z < groups.z; z += limits[2])
        for (uint64_t y = 0; y < groups.y; y += limits[1])
            for (uint64_t x = 0; x < groups.x; x += limits[0]) {
                const uint base[]{uint(x), uint(y), uint(z)};
                ktm::uvec3 count;
                for (uint i = 0; i < 3; ++i) count[i] = std::min(groups[i] - base[i], limits[i]);
                std::memcpy(push.data() + Layout::group_base_offset, base, sizeof(base));
                const bool last = x + count[0] == groups.x && y + count[1] == groups.y && z + count[2] == groups.z;
                result.parts.push_back({count, last ? std::move(push) : push});
            }
    return result;
}
}// namespace detail

void set_kernel_executor(const KernelExecutor *executor) noexcept {
    detail::executor.store(executor, std::memory_order_release);
}

void detail::schedule_kernel_compile(std::function<void()> task) {
    const auto *host = executor.load(std::memory_order_acquire);
    if (!host || !host->submit || worker_slot) return task();
    if (!host->submit([task = std::move(task)] { run_compile_worker(task); }))
        throw std::runtime_error("Host rejected kernel compilation");
}

void compile_independent_kernels(std::span<const std::function<void()>> jobs, unsigned workers) {
    if (jobs.empty()) return;
    const auto *host = detail::executor.load(std::memory_order_acquire);
    workers = std::min(workers, std::max(1u, std::thread::hardware_concurrency()));
    if (!host || !host->parallel || workers <= 1 || jobs.size() == 1 || detail::worker_slot) {
        for (const auto &job : jobs) job();
        return;
    }

    // One Slang session per participating worker, reused across its kernels.
    const auto owner = std::this_thread::get_id();
    std::atomic_size_t next{0};
    const std::function<void()> drain = [&] {
        for (;;) {
            const auto i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= jobs.size()) return;
            jobs[i]();
        }
    };
    host->parallel(static_cast<unsigned>(std::min<size_t>(workers, jobs.size())), [&] {
        if (next.load(std::memory_order_relaxed) >= jobs.size()) return;
        if (std::this_thread::get_id() == owner) drain();
        else detail::run_compile_worker(drain);
    });
}
}// namespace ocarina
