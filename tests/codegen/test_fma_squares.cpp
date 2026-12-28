#include "generator/slang/fma_squares.h"
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

namespace {
using ocarina::slang_fma::specialize;
using std::string;
using std::string_view;

void check(bool ok, string_view message) {
    if (!ok) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

// Match the reverse-order argument temporaries emitted by AstToSlangSource.
constexpr string_view sample = R"slang(void function_a(){
    float v0 = {};
    float v1 = {};
    float v2 = {};
    float v3 = {};
    float v4 = {};
    float v5 = {};
    float v6 = {};
    float v7 = {};
    v0 = float(2.f);
    v1 = abs(v0);
    v2 = (float(-3.f) * v1);
    v3 = -(v2);
    v4 = v3;
    v5 = v2;
    v6 = v2;
    v7 = oc_fma(v6,v5,v4);
}
)slang";
constexpr string_view original = "oc_fma(v6,v5,v4)";
constexpr string_view square = "oc_fma_square(v6,v4)";
constexpr string_view negative = "oc_fma_negative_square(v6)";

string edit(string_view source, string_view from, string_view to) {
    auto pos = source.find(from);
    check(pos != string::npos, "bad fixture edit");
    return string(source).replace(pos, from.size(), to);
}

void expect(string source, const string &expected) {
    const bool changed = source != expected;
    check(specialize(source) == changed, "wrong specialization result");
    check(source == expected, "unexpected edit outside the matched FMA");
    check(!specialize(source) && source == expected, "second optimization changed the result");
}

void ordinary(string_view from, string_view to) {
    const auto source = edit(sample, from, to);
    expect(source, source);
}

void square_only(string_view from, string_view to) {
    const auto source = edit(sample, from, to);
    expect(source, edit(source, original, square));
}
} // namespace

int main() {
    expect(string(sample), edit(sample, original, negative));
    const auto scientific = edit(sample, "-3.f", "-2.5e-3f");
    expect(scientific, edit(scientific, original, negative));
    // Equal operands are still a square without proof about the addend.
    square_only("v4 = v3;", "v4 = v0;");
    square_only("v3 = -(v2);", "v3 = -(v1);");
    square_only("abs(v0)", "v0");
    square_only("float(-3.f)", "float(3.f)");
    square_only("float(-3.f)", "float(-v0)");
    square_only("float(-3.f)", "float(-3.f + v0)");
    square_only("float(-3.f) * v1", "float(-3.f) * v0");
    square_only("float v0", "int v0");
    square_only("float v1", "int v1");
    square_only("float v2", "float16_t v2");
    square_only("float v3", "int v3");
    // Arguments must be adjacent independent copies of a single value.
    ordinary("v5 = v2;", "v5 = v1;");
    ordinary("v6 = v2;", "v6 = abs(v2);");
    ordinary("v6 = v2;", "v6 = v2;\n    v5 = v3;");
    ordinary("v6 = v2;", "v6 = v2;\n    function_change(v5);");
    ordinary("v6 = v2;", "v6 = v2;\n    };");
    ordinary("v5 = v2;\n    v6 = v2;", "v5 = v5;\n    v6 = v5;");
    ordinary(original, "oc_fma(v6,v4,v5)");
    ordinary("float v4", "float16_t v4");
    ordinary("float v5", "int v5");
    ordinary("float v6", "float2 v6");
    ordinary("float v7", "float2 v7");
    // IDs are local to a generated function. A previous function's scalar
    // declarations cannot turn a vector operation into a scalar call.
    const auto first = edit(sample, original, negative);
    const auto second = edit(edit(sample, "function_a", "function_b"), "float v6", "float3 v6");
    const auto third = edit(edit(sample, "function_a", "function_c"), "v4 = v3;", "v4 = v0;");
    expect(string(sample) + second + third, first + second + edit(third, original, square));
}
