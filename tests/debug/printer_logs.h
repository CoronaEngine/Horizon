#pragma once

#include "dsl/dsl.h"
#include <array>

namespace ocarina::test {

// Includes the trailing counter. These kernels print at most a few dozen records.
using PrinterWords = std::array<uint, 1024>;

struct CapturedLog {
    int level;
    string message;
};

[[nodiscard]] inline vector<CapturedLog> decode_logs(span<const uint> words) {
    vector<CapturedLog> logs;
    Env::printer().output_log(words, [&](int level, const char *message) {
        logs.emplace_back(level, string{message});
    });
    return logs;
}

}// namespace ocarina::test
