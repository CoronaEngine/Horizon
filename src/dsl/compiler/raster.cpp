#include "raster.h"
#include "generator/slang/ast_to_slang_source.h"
#include "generator/slang/slang_compiler.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <stdexcept>

namespace ocarina {

::RasterPipeline<>::RuntimeShader vertex_input_layout(const Function &vertex) {
    using Format = ::RasterPipeline<>::VertexFormat;
    struct Attribute { const Type *type; Format format; uint32_t bytes; };
    const Attribute formats[]{
        {Type::of<float>(), Format::Float, 4}, {Type::of<float2>(), Format::Float2, 8},
        {Type::of<float3>(), Format::Float3, 12}, {Type::of<float4>(), Format::Float4, 16},
        {Type::of<uint>(), Format::UInt, 4}, {Type::of<uint2>(), Format::UInt2, 8},
        {Type::of<uint3>(), Format::UInt3, 12}, {Type::of<uint4>(), Format::UInt4, 16}};
    ::RasterPipeline<>::RuntimeShader layout;
    layout.usesDrawIndex = vertex.uses_draw_id();
    uint32_t location = 0;
    for (const Variable &input : vertex.input_vars()) {
        const auto *attr = std::ranges::find(formats, input.type(), &Attribute::type);
        if (attr == std::end(formats)) throw std::invalid_argument("Unsupported raster vertex input");
        layout.vertexAttributes.push_back({location++, layout.vertexStride, attr->format});
        layout.vertexStride += attr->bytes;
    }
    return layout;
}

struct RasterProgram::Stages {
    using Shader = ::RasterPipeline<>::RuntimeShader;
    shared_ptr<Function> vertex, fragment;
    UniformLayout uniforms;
    shared_ptr<SlangPrunedStage> vs, fs;
    Shader layout;
    std::mutex mutex;
    std::map<string, Shader> variants;

    Shader link(ShaderModuleCode &&v, ShaderModuleCode &&f) const {
        if (v.stage != ShaderStage::Vertex || f.stage != ShaderStage::Fragment)
            throw std::invalid_argument("Invalid raster program");
        auto shader = layout;
        shader.vertex = std::move(v.spirv);
        shader.fragment = std::move(f.spirv);
        shader.vertexEntry = std::move(v.entry);
        shader.fragmentEntry = std::move(f.entry);
        return shader;
    }

    Stages(shared_ptr<Function> v, shared_ptr<Function> f,
           const ComputePipeline<>::Capabilities &caps, const string &description)
        : vertex(std::move(v)), fragment(std::move(f)),
          uniforms(pipeline_uniform_layout(*vertex, *fragment)),
          layout(vertex_input_layout(*vertex)) {
        // semantic_output() interns each target by index. A dense set can
        // therefore be validated without allocating by the highest index.
        const auto outputs = fragment->semantic_outputs();
        for (const auto &output : outputs) {
            if (output.tag() != Variable::Tag::RASTER_TARGET || output.output_index() >= outputs.size())
                throw std::invalid_argument("Fragment targets must be contiguous starting at target(0)");
        }
        // A return-valued fragment has one implicit output at location zero.
        layout.colorTargetCount = outputs.empty() ? 1u : static_cast<uint32_t>(outputs.size());
        if (caps.maxColorAttachments && layout.colorTargetCount > caps.maxColorAttachments)
            throw std::invalid_argument("Fragment color target count exceeds device capabilities");
        auto compiler = detail::shader_compiler(caps);
        layout.pushBytes = uniforms.value_size;
        layout.uniformBytes = uniforms.resource_size;
        const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, description};
        if (AstToSlangSource::has_host_branches(*vertex) || AstToSlangSource::has_host_branches(*fragment)) {
            vs = compiler->compile_pruned_raster_stage(*vertex, *fragment, true, context);
            fs = compiler->compile_pruned_raster_stage(*vertex, *fragment, false, context);
            if (!vs || !fs) throw std::runtime_error("Failed to compile raster branches");
        } else {
            auto stages = compiler->compile_raster_program(*vertex, *fragment, context);
            variants.emplace("", link(std::move(stages.modules.at(0)), std::move(stages.modules.at(1))));
        }
    }

    const Shader &select() {
        if (!vs) return variants.begin()->second;
        string key;
        auto evaluate = [&](const auto &stage) {
            vector<bool> values;
            for (const auto &test : stage->conditions()) {
                const bool value = test();
                values.push_back(value);
                key += value ? '1' : '0';
            }
            return values;
        };
        auto v = evaluate(vs);
        auto f = evaluate(fs);
        std::lock_guard guard(mutex);
        if (auto it = variants.find(key); it != variants.end()) return it->second;
        auto vert = vs->link(v);
        auto frag = fs->link(f);
        auto shader = link(std::move(vert.modules.at(0)), std::move(frag.modules.at(0)));
        return variants.emplace(std::move(key), std::move(shader)).first->second;
    }
};

RasterProgram::RasterProgram(shared_ptr<Function> vertex, shared_ptr<Function> fragment,
                             const ComputePipeline<>::Capabilities &caps, const string &description)
{
    if (!vertex || !fragment) throw std::invalid_argument("Expected vertex and fragment kernels");
    stages_ = std::make_shared<Stages>(std::move(vertex), std::move(fragment), caps, description);
    values_.resize(stages_->uniforms.value_size);
}

const ::RasterPipeline<>::RuntimeShader &RasterProgram::variant() const & {
    if (!stages_) throw std::logic_error("Missing raster program");
    return stages_->select();
}

const UniformLayout &RasterProgram::uniforms() const {
    if (!stages_) throw std::logic_error("Missing raster program");
    return stages_->uniforms;
}

detail::DrawArguments RasterProgram::parameters() const {
    const auto &layout = uniforms();
    detail::Parameters params;
    params.push = values_;
    params.uniform.resize(layout.resource_size);
    // Captured resources occupy independent slots in vertex-then-fragment order.
    auto field = std::find_if(layout.fields.begin(), layout.fields.end(),
                              [](const UniformField &item) { return item.resource; });
    for (const auto &stage : {stages_->vertex, stages_->fragment}) {
        for (const auto &resource : stage->captured_resources()) {
            const auto &variable = resource.expression()->variable();
            const auto &block = resource.block();
            if (field == layout.fields.end() || field->name != raster_resource_name(variable) ||
                !block.address || field->offset + block.size > params.uniform.size())
                throw std::invalid_argument("Invalid captured raster resource");
            std::memcpy(params.uniform.data() + field->offset, block.address, block.size);
            params.capture(field->type, detail::Target::Uniform, field->offset, variable.usage(), block);
            ++field;
        }
    }
    return params;
}
}// namespace ocarina
