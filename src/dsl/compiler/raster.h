#pragma once

#include "dsl/compiler/compute.h"
#include "generator/uniforms.h"

namespace ocarina {

// Native vertex inputs in tightly packed kernel parameter order.
[[nodiscard]] ::RasterPipeline<>::RuntimeShader vertex_input_layout(const Function &vertex);

class RasterProgram {
    struct Stages;
    std::shared_ptr<Stages> stages_;
    std::vector<std::byte> values_;

public:
    RasterProgram() = default;
    RasterProgram(shared_ptr<Function> vertex, shared_ptr<Function> fragment,
                  const ComputePipeline<>::Capabilities &caps, const string &description);

    // Each distinct pair of host branch outcomes owns a stable shader record.
    // The caller chooses graphics state and owns any pipelines made from it.
    [[nodiscard]] ::RasterPipeline<>::RuntimeShader variant() const && { return this->variant(); }
    [[nodiscard]] const ::RasterPipeline<>::RuntimeShader &variant() const &;

    // Same condition-sampling and parallel-linking contract as
    // KernelProgram::prepare_variants. Host conditions must stay unchanged
    // until this returns; the state is left at the last configuration.
    [[nodiscard]] size_t prepare_variants(size_t count, const std::function<void(size_t)> &prepare,
                                          uint32_t workers = 0) const &;

    template<typename T>
    void set(const Var<T> &uniform, const T &value) {
        uniforms().set_value(values_, uniform.expression(), &value, sizeof(T), "Raster");
    }
    [[nodiscard]] detail::DrawArguments parameters() const;

private:
    [[nodiscard]] const UniformLayout &uniforms() const;
};

template<typename V, typename F>
[[nodiscard]] RasterProgram compile_raster(const Kernel<V> &vertex, const Kernel<F> &fragment,
                                            const ComputePipeline<>::Capabilities &caps,
                                            const string &description = {}) {
    return {vertex.function(), fragment.function(), caps, description};
}

}// namespace ocarina
