#include "shader_library.h"
#include "core/util/hash.h"
#include "core/util/logging.h"

namespace ocarina {
namespace {

bool is_identifier(string_view name) noexcept {
    if (name.empty() || (name.front() >= '0' && name.front() <= '9')) return false;
    for (char c : name) {
        if (c != '_' && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') &&
            !(c >= '0' && c <= '9')) return false;
    }
    return true;
}

vector<uint8_t> copy_ir(string_view name, const unsigned char *bytes, size_t length) {
    OC_ERROR_IF_NOT(is_identifier(name), "Invalid shader library name: ", name);
    OC_ERROR_IF(!bytes || !length, "Missing shader library IR for ", name);
    return {bytes, bytes + length};
}

}// namespace

ShaderLibrary::ShaderLibrary(string_view name, string_view build_tag,
                             const unsigned char *bytes, size_t length)
    : name(name), build_tag(build_tag), ir(copy_ir(name, bytes, length)),
      hash(xxh3_hash64(ir.data(), ir.size(), hash64(name, build_tag))) {}

bool ShaderLibrary::matches_symbol(string_view qualified_name) const noexcept {
    return qualified_name.starts_with(name) && qualified_name.size() > name.size() &&
           qualified_name[name.size()] == '_' && is_identifier(qualified_name.substr(name.size() + 1));
}

}// namespace ocarina
