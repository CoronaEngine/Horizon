#include "tests/backend_test.h"

#include <cstdlib>
#include <iostream>

using namespace ocarina;

namespace {

struct MatrixCase {
    const char *name;
    uint m, n, k;
    vector<float> a, b, c, expected;
    bool transpose_a{false};
    bool transpose_b{false};
    float alpha{1.f};
    float beta{0.f};
};

}// namespace

int main() {
    HardwareExecutor stream;
    Kernel multiply = [](BufferVar<float> a, BufferVar<float> b, BufferVar<float> c,
                         Uint m, Uint n, Uint k, Bool transpose_a, Bool transpose_b,
                         Float alpha, Float beta) {
        Uint index = dispatch_id();
        $if(index < m * n) {
            Uint row = index / n;
            Uint col = index % n;
            Float sum = 0.f;
            $for (Uint i = 0u; i < k; i += 1u) {
                Uint ai = select(transpose_a, i * m + row, row * k + i);
                Uint bi = select(transpose_b, col * k + i, i * n + col);
                sum += a.read(ai) * b.read(bi);
            }
            c.write(index, alpha * sum + beta * c.read(index));
        }
    };
    auto shader = compile_kernel(multiply, ComputePipeline<>::capabilities(), "matrix_multiply");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);

    // Fixed row-major results keep the reference independent of the kernel's indexing.
    const MatrixCase cases[] = {
        {.name = "basic", .m = 2, .n = 4, .k = 3,
         .a = {1, 2, 3, 4, 5, 6},
         .b = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12},
         .c = {0, 0, 0, 0, 0, 0, 0, 0},
         .expected = {38, 44, 50, 56, 83, 98, 113, 128}},
        {.name = "transpose both", .m = 2, .n = 2, .k = 3,
         .a = {1, 4, 2, 5, 3, 6}, .b = {1, 3, 5, 2, 4, 6}, .c = {0.5f, 1, 1.5f, 2},
         .expected = {12, 16, 27.5f, 36},
         .transpose_a = true, .transpose_b = true, .alpha = 0.5f, .beta = 2.f},
        {.name = "transpose A", .m = 2, .n = 2, .k = 4,
         .a = {1, 5, 2, 6, 3, 7, 4, 8}, .b = {1, 2, 3, 4, 5, 6, 7, 8}, .c = {0, 0, 0, 0},
         .expected = {50, 60, 114, 140}, .transpose_a = true},
        {.name = "transpose B", .m = 2, .n = 2, .k = 3,
         .a = {1, 2, 3, 4, 5, 6}, .b = {1, 4, 7, 2, 5, 8}, .c = {0, 0, 0, 0},
         .expected = {30, 36, 66, 81}, .transpose_b = true},
        {.name = "beta accumulation", .m = 2, .n = 2, .k = 2,
         .a = {2, 1, 0, 3}, .b = {1, 4, 2, 5}, .c = {10, 20, 30, 40},
         .expected = {8.5f, 24.5f, 16.5f, 32.5f}, .alpha = 1.5f, .beta = 0.25f},
    };

    int failures = 0;
    for (const auto &test : cases) {
        if (test.a.size() != test.m * test.k || test.b.size() != test.k * test.n ||
            test.c.size() != test.m * test.n || test.expected.size() != test.c.size()) {
            std::cerr << test.name << " has inconsistent matrix dimensions\n";
            return EXIT_FAILURE;
        }
        HardwareBuffer a(test.a, HardwareBuffer::Usage::StorageBuffer);
        HardwareBuffer b(test.b, HardwareBuffer::Usage::StorageBuffer);
        HardwareBuffer c(test.c, HardwareBuffer::Usage::StorageBuffer);
        vector<float> actual(test.c.size());
        for (const auto args = shader.encode(test.m * test.n, a, b, c, test.m, test.n, test.k,
                                             test.transpose_a, test.transpose_b, test.alpha, test.beta); const auto &part : args.parts) {
            stream << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                               args.arguments, args.address_offset, args.pointers);
        }
        stream.commit().wait();
        if (!c.copyToData(actual)) throw std::runtime_error("Failed to read c");

        // All inputs, products and sums in these cases are exactly representable as float.
        for (size_t i = 0; i < actual.size(); ++i) {
            if (actual[i] != test.expected[i]) {
                std::cerr << test.name << " at (" << i / test.n << ", " << i % test.n
                          << ") expected " << test.expected[i] << ", got " << actual[i] << '\n';
                ++failures;
            }
        }
    }
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
