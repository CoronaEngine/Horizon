#pragma once

#include "parameters.h"
#include "dsl/types/rtx.h"
#include "dsl/core/ref.inl"

namespace ocarina {
struct SoftwareSceneData;
namespace detail { struct GridBinding; }

// A scene argument captures one immutable version. Rebind after a TLAS update.
// A default argument represents an empty scene in either tracing mode.
class Accel {
    friend struct detail::GridBinding;
    MemoryBlock block_;
public:
    Accel() : block_(detail::resource_block(uint64_t{}, [](auto &, auto, uint32_t, Usage) {})) {}
    explicit Accel(const ::RayTracePipeline<>::AccelerationStructure &tlas)
        : block_(detail::resource_block(uint64_t{}, [scene = tlas.storeReadDescriptor()](
              detail::Parameters &params, detail::Target target, uint32_t offset, Usage) {
              if (params.software_trace) throw std::invalid_argument("Software tracing requires an SDF scene");
              params.bindings.push_back({scene, target, offset});
          })) {}
    Accel(const SoftwareSceneData &layout, const HardwareBuffer &scene, std::span<const HardwareBuffer> meshes);

    [[nodiscard]] const MemoryBlock &memory_block() const noexcept { return block_; }
    [[nodiscard]] const Expression *expression() const noexcept {
        return Function::current()->get_captured_resource(Type::of<Accel>(), Variable::Tag::ACCEL,
                                                          memory_block()).expression();
    }
    template<class TRay>
    [[nodiscard]] Var<bool> trace_occlusion(const TRay &ray) const noexcept {
        return make_expr<Accel>(expression()).trace_occlusion(ray);
    }
    template<class TRay>
    [[nodiscard]] Var<TriangleHit> trace_closest(const TRay &ray) const noexcept {
        return make_expr<Accel>(expression()).trace_closest(ray);
    }
    template<class TRay>
    [[nodiscard]] Var<TriangleHit> trace_closest(const TRay &ray, Var<float> &distance) const noexcept {
        return make_expr<Accel>(expression()).trace_closest(ray, distance);
    }
};


}// namespace ocarina
