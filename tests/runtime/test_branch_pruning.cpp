#include "dsl/compiler/compute.h"

#include <cstdlib>
#include <iostream>
#include <map>
#include <utility>
#include <vector>

using namespace ocarina;

namespace {

bool failures = false;

void check_value(uint actual, uint expected, const char *mode, uint id) {
    if (actual == expected) return;
    if (!failures) {
        std::cerr << "branch pruning [" << mode << "] id=" << id
                  << " actual=" << actual << " expected=" << expected << std::endl;
    }
    failures = true;
}

}// namespace

int main() {
    HardwareExecutor gpu;
    constexpr uint count = 64u;
    constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
    auto output = HardwareBuffer::deviceLocal(count, sizeof(uint), storage);
    auto output2 = HardwareBuffer::deviceLocal(count, sizeof(uint), storage);
    HardwareBuffer first_readback(count, sizeof(uint), storage);
    HardwareBuffer second_readback(count, sizeof(uint), storage);
    vector<uint> lookup_values(count);
    for (uint id = 0u; id < count; ++id) lookup_values[id] = id * 3u + 1u;

    HardwareBuffer lookup_buffer(lookup_values, storage);
    const Buffer<uint> lookup{lookup_buffer};

    // Host (CPU) conditions. None of these is a DSL value: each `$if` below
    // becomes a branch-pruning candidate whose true/false bodies are compiled as
    // separate Slang modules.
    bool host_boost = true;
    bool host_extra = false;
    bool host_nested = false;
    bool host_resource = true;
    bool host_shared = true;
    bool host_same = true;
    bool host_checked_write = true;
    bool host_callable = true;
    bool anchored_callable = true;
    bool anchored_lambda = true;
    bool host_kernel_anchor = true;
    bool host_early = false;
    int host_mode = 0;
    // A captured DSL uniform read inside a host branch.
    Uint scale;

    // Capturing Callables defined inside the kernel, each with its own
    // host-condition branch. add_bias reads a captured kernel-local DSL value
    // (FunctionCorrector expands it into an appended argument before branch
    // analysis runs). anchored_add captures its condition by value, so its
    // detector references the callable closure; the callable's Function keeps
    // that closure alive through host_owner.
    Kernel kernel = [&, host_kernel_anchor](BufferVar<uint> out) {
        Uint id = dispatch_id();
        Uint value = id;
        SharedArray<uint, 64u> shared_values;
        Uint lane = thread_idx().x;
        shared_values.write(lane, id + 100u);
        synchronize_block();
        Uint callable_offset = 17u;
        Lambda add_bias = [&](Var<uint> base) {
            Var<uint> result = base;
            $if(host_callable) {
                result += callable_offset;
            }
            $else {
                result += callable_offset + 2u;
            }
            return result;
        };
        Callable anchored_add{[anchored_callable](Var<uint> base) {
            Var<uint> result = base;
            $if(anchored_callable) {
                result += 23u;
            }
            return result;
        }, detail::allow_capture_tag};
        Lambda anchored_lambda_add = [anchored_lambda](Var<uint> base) {
            Var<uint> result = base;
            $if(anchored_lambda) {
                result += 29u;
            }
            return result;
        };
        $if(host_boost) {
            value = value * 2u + 1u;
            // A host condition nested inside a host branch.
            $if(host_nested) {
                value += 300u;
            }
            $if(id % 2u == 0u) {
                value += 100u;
            }
            $else {
                value += 200u;
            }
        }
        $else {
            value = value + 10u;
        }
        // Host condition without an else branch, plus a uniform read.
        $if(host_extra) {
            value += scale;
        }
        // Host expression built from a host int.
        $if(host_mode == 1) {
            value += 1000u;
        }
        $else {
            value += 5u;
        }
        // The condition is a by-value capture of the Kernel closure; host_owner
        // keeps that closure alive for the detector.
        $if(host_kernel_anchor) {
            value += 31u;
        }
        // Captured buffer read plus a builtin used directly inside the branch.
        $if(host_resource) {
            value += lookup.read(id, false) + dispatch_id();
        }
        $else {
            value += 1u;
        }
        // Shared-memory read inside a host branch; the groupshared declaration
        // lives in the shared type_header module.
        $if(host_shared) {
            value += shared_values.read(lane);
        }
        $else {
            value += 2u;
        }
        // Identical true/false bodies must still load as two distinct modules.
        $if(host_same) {
            value += 0u;
        }
        $else {
            value += 0u;
        }
        value = add_bias(value);
        value = anchored_add(value);
        value = anchored_lambda_add(value);
        // A bare return inside a host branch must return from the kernel, so
        // the final write is skipped for every thread.
        $if(host_early) {
            $return();
        }
        // Checked buffer write inside a host branch: its debug bounds check
        // contains an early return that the branch bool return must propagate.
        // The final write below stores the same value.
        $if(host_checked_write) {
            out.write(id, value);
        }
        out.write(id, value);
    };

    kernel.function()->set_block_dim(64u);
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "branch-pruning-test");
    if (shader.static_variant()) {
        std::cerr << "host conditions must remain unresolved until dispatch" << std::endl;
        failures = true;
    }
    shader.set(scale, 4u);
    vector<uint> actual(count);
    std::map<string, ComputePipeline<>> pipelines;
    auto expected = [&](uint id) -> uint {
        uint value = id;
        if (host_boost) {
            value = value * 2u + 1u;
            if (host_nested) value += 300u;
            value += (id % 2u == 0u) ? 100u : 200u;
        } else {
            value += 10u;
        }
        if (host_extra) value += 4u;
        value += host_mode == 1 ? 1000u : 5u;
        value += 31u; // host_kernel_anchor is captured by value and stays true
        value += host_resource ? id * 3u + 1u + id : 1u;
        value += host_shared ? id + 100u : 2u;
        value += host_callable ? 17u : 19u;
        value += 23u; // anchored_add's by-value captured condition stays true
        value += 29u; // anchored_lambda_add's by-value captured condition stays true
        return value;
    };

    // Prepare all regular combinations through the parallel batch API. The
    // GPU loop below still verifies every dispatched result.
    host_early = false;
    host_checked_write = true;
    host_shared = true;
    host_same = true;
    const size_t prepared = shader.prepare_variants(
        64u,
        [&](size_t combination) {
            host_boost = (combination & 1u) != 0u;
            host_nested = (combination & 2u) != 0u;
            host_extra = (combination & 4u) != 0u;
            host_mode = (combination & 8u) != 0u ? 1 : 0;
            host_callable = (combination & 16u) != 0u;
            host_resource = (combination & 32u) != 0u;
        },
        4u);
    if (prepared != 64u) {
        std::cerr << "branch pruning batch prepared " << prepared << " of 64 variants" << std::endl;
        failures = true;
    }

    // After all combinations, check that a bare return skips the final write.
    for (uint combination = 0u; combination <= 64u; ++combination) {
        host_early = combination == 64u;
        if (host_early) gpu << output.fill(0);
        host_boost = (combination & 1u) != 0u;
        host_nested = (combination & 2u) != 0u;
        host_extra = (combination & 4u) != 0u;
        host_mode = (combination & 8u) != 0u ? 1 : 0;
        host_callable = (combination & 16u) != 0u;
        host_resource = (combination & 32u) != 0u;
        const auto &variant = shader.variant();
        const auto &pipeline = pipelines.try_emplace(variant.key, variant.compute).first->second;
        const auto args = shader.encode(count, output);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu << output.copyTo(first_readback);
        gpu.commit().wait();
        if (!first_readback.copyToData(actual)) throw std::runtime_error("Output readback failed");
        for (uint id = 0u; id < count; ++id) {
            if (host_early) check_value(actual[id], 0u, "early-return", id);
            else check_value(actual[id], expected(id), "loop", id);
        }
    }

    host_early = false;
    // Record two dispatches with different host conditions before committing;
    // each invocation must keep the variant selected when it was recorded.
    vector<uint> actual2(count);
    host_boost = true;
    host_extra = false;
    host_nested = false;
    host_mode = 0;
    host_callable = true;
    host_resource = true;
    host_shared = true;
    const auto &first = shader.variant();
    host_boost = false;
    host_extra = true;
    host_nested = true;
    host_mode = 1;
    host_callable = false;
    host_resource = false;
    host_shared = false;
    const auto &second = shader.variant();
    // Record only after both selections. Changing a host condition must not
    // retroactively change the first variant or cause encode() to reselect it.
    for (const auto [variant, destination] : {std::pair{&first, &output}, std::pair{&second, &output2}}) {
        const auto &pipeline = pipelines.try_emplace(variant->key, variant->compute).first->second;
        const auto args = shader.encode(count, *destination);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    }
    gpu << output.copyTo(first_readback) << output2.copyTo(second_readback);
    gpu.commit().wait();
    if (first.key == second.key || !first_readback.copyToData(actual) || !second_readback.copyToData(actual2)) {
        std::cerr << "branch pruning failed to preserve two independently selected variants" << std::endl;
        return EXIT_FAILURE;
    }
    host_boost = true;
    host_extra = false;
    host_nested = false;
    host_mode = 0;
    host_callable = true;
    host_resource = true;
    host_shared = true;
    for (uint id = 0u; id < count; ++id) {
        check_value(actual[id], expected(id), "recorded-first", id);
    }
    host_boost = false;
    host_extra = true;
    host_nested = true;
    host_mode = 1;
    host_callable = false;
    host_resource = false;
    host_shared = false;
    for (uint id = 0u; id < count; ++id) {
        check_value(actual2[id], expected(id), "recorded-second", id);
    }

    std::cout << (failures ? "branch pruning failed" : "branch pruning checks passed") << std::endl;
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
