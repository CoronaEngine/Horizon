#include "dsl/compiler/compute.h"
#include "dsl/compiler/parallel_compile.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace ocarina;

int main() {
    TargetCapabilities caps{};
    caps.maxGroupSize = ktm::uvec3(256u, 256u, 64u);
    caps.maxGroupInvocations = 256u;
    Kernel first = [](BufferVar<uint32_t> out) { out.write(dispatch_idx().x, 11u); };
    Kernel second = [](BufferVar<uint32_t> out) { out.write(dispatch_idx().x, 22u); };
    const bool parallel = std::thread::hardware_concurrency() > 1;
    std::mutex mutex;
    std::condition_variable ready;
    unsigned arrived = 0;
    std::array<std::shared_ptr<SlangShaderCompiler>, 2> compilers;
    std::array<std::vector<uint32_t>, 2> results;
    auto build = [&](unsigned index, const auto &kernel) {
        auto compiler = ocarina::detail::shader_compiler(caps);
        if (parallel) {
            std::unique_lock lock(mutex);
            ++arrived;
            ready.notify_all();
            if (!ready.wait_for(lock, std::chrono::seconds(10), [&] { return arrived == 2; }))
                throw std::runtime_error("Independent jobs did not overlap");
        }
        compilers[index] = compiler;
        auto code = compile_kernel(kernel, caps, "parallel-test");
        const auto &words = code.variant().compute.spirv;
        results[index].assign(words.begin(), words.end());
    };
    std::array<std::function<void()>, 2> jobs{[&] { build(0, first); }, [&] { build(1, second); }};
    compile_independent_kernels(jobs, 2);
    if (parallel && compilers[0] == compilers[1]) throw std::runtime_error("Shared Slang compiler");
    if (results[0].empty() || results[1].empty() || results[0] == results[1])
        throw std::runtime_error("Missing or aliased shader programs");

    int order = 0;
    jobs[0] = [&] { order = 1; };
    jobs[1] = [&] { if (order == 1) order = 2; };
    compile_independent_kernels(jobs, 1);
    if (order != 2) throw std::runtime_error("Serial compilation changed order");
    jobs[0] = [] { throw std::invalid_argument("compile failure"); };
    jobs[1] = [] {};
    try {
        compile_independent_kernels(jobs, 2);
    } catch (const std::invalid_argument &) {
        return 0;
    }
    throw std::runtime_error("Lost compilation failure");
}
