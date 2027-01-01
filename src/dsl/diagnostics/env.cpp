//
// Created by Zero on 2023/11/23.
//

#include "../dsl.h"
#include <cstdlib>

namespace ocarina {

OC_MAKE_INSTANCE_FUNC_DEF(Env, s_env)

namespace {
void register_diagnostic_cleanup() {
    // Env can be created by a CPU-only AST before the hardware context exists.
    // Register only after the first allocation so the device outlives the buffers.
    static const int registered = std::atexit(&Env::destroy_instance);
    (void)registered;
}
}// namespace

void Printer::init(const HardwareBuffer &buffer) {
    Buffer<uint> words{buffer};
    if (words.size() == 0 || words.size() > UINT32_MAX)
        throw std::invalid_argument("Printer requires a valid word capacity including a counter");
    buffer_ = std::move(words);
    register_diagnostic_cleanup();
}

void Debugger::init(const HardwareBuffer &buffer) {
    data_ = Buffer<DebugData>{buffer, 0, 1};
    register_diagnostic_cleanup();
}

void clear_global_vars() noexcept {
    Env::instance().clear_global_vars();
}

namespace detail {
OC_NEVER_INLINE string index_traceback(int skip) noexcept {
    if (!Env::valid_check()) return {};
    // Exclude this helper so enabled diagnostics still point at the caller.
    return traceback_string(skip + 1);
}

[[nodiscard]] Var<uint> correct_index(Var<uint> index, Var<uint> size, const string &desc,
                                      const string &tb) noexcept {
    if (Env::valid_check()) {
        if_(index >= size, [&] {
            string tips = ocarina::format("buffer access over boundary : {}, ", desc.c_str());
            $warn_with_location(tips + "index = {}, size = {}, current thread will be terminated \n" + tb, index, size);
            index = 0;
            $return();
        });
    }
    return index;
}

[[nodiscard]] Var<uint> correct_index(Var<uint> index, uint size, const string &desc,
                                      const string &tb) noexcept {
    if (Env::valid_check()) {
        if_(index >= size, [&] {
            string tips = ocarina::format("buffer access over boundary : {}, ", desc.c_str());
            $warn_with_location(tips + "index = {}, size = {}, current thread will be terminated \n" + tb, index, size);
            index = 0;
            $return();
        });
    }
    return index;
}

[[nodiscard]] Var<uint> divide(Var<uint> lhs, Var<uint> rhs) noexcept {
    return lhs / rhs;
}

}// namespace detail
}// namespace ocarina
