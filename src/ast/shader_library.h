#pragma once

#include "core/stl.h"

namespace ocarina {

// The AST owns the compiled module independently of the generated C++ proxy.
struct OC_AST_API ShaderLibrary {
    const string name;
    const string build_tag;
    const vector<uint8_t> ir;
    const uint64_t hash;

    ShaderLibrary(string_view name, string_view build_tag, const unsigned char *bytes, size_t length);
    [[nodiscard]] bool matches_symbol(string_view qualified_name) const noexcept;
};

}// namespace ocarina
