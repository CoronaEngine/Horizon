#include "dsl/compiler/compute.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace ocarina;

// Force the two builders to overlap, but order every stack access. This
// exposes cross-thread aliasing without racing any vector mutations in the test.
static bool independent_builders() {
    bool isolated = false;
    auto outer = Function::define_kernel([&] {
        auto *owner = Function::current();
        std::promise<Function *> entered;
        std::promise<void> resume;
        auto other = std::async(std::launch::async, [&] {
            const bool clean = Function::current() == nullptr;
            auto inner = Function::define_kernel([&] {
                entered.set_value(Function::current());
                resume.get_future().wait();
            });
            return clean && Function::current() == nullptr;
        });
        auto *peer = entered.get_future().get();
        isolated = owner && peer && owner != peer && Function::current() == owner;
        resume.set_value();
        isolated = other.get() && isolated && Function::current() == owner;
    });
    return isolated && !Function::current();
}

int main() {
    if (!independent_builders()) {
        std::fputs("Concurrent AST builders shared the current function\n", stderr);
        return 1;
    }
    // A standalone host has no scheduler. The built-in fallback must stay serial.
    const auto owner = std::this_thread::get_id();
    std::array<std::function<void()>, 2> serial;
    for (auto &job : serial) job = [&] {
        if (std::this_thread::get_id() != owner) throw std::runtime_error("Unexpected worker");
    };
    compile_independent_kernels(serial, 2);
    // Supply one test worker without introducing a scheduler dependency in Horizon.
    static const KernelExecutor host{
        [](unsigned workers, const std::function<void()> &consume) {
            if (workers != 2) throw std::runtime_error("Unexpected concurrency");
            auto helper = std::async(std::launch::async, consume);
            consume();
            helper.get();
        }, nullptr};
    set_kernel_executor(&host);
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
        set_kernel_executor(nullptr);
        return 0;
    }
    throw std::runtime_error("Lost compilation failure");
}
