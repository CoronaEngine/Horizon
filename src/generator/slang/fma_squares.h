#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <string>
#include <string_view>
#include <unordered_set>

namespace ocarina::slang_fma {

// Recognize only straight-line, unmodified scalar temporaries in the
// generated program. No shader names, material tags or resource formats.
inline bool specialize(std::string &body) {
    using View = std::string_view;
    if (body.find(" = oc_fma(") == std::string::npos) return false;
    auto local = [](View v) {
        return v.size() > 1 && v.front() == 'v' && v.find_first_not_of("0123456789", 1) == View::npos;
    };
    struct Assign { View name, value; };
    std::array<Assign, 6> prev{};
    std::unordered_set<View> scalars;
    std::string out;
    size_t start = 0;
    for (size_t i = 0; i < body.size();) {
        const size_t end = body.find('\n', i);
        if (end == View::npos) break;
        View line(body.data() + i, end - i);
        const size_t indent = line.find_first_not_of(" \t");
        if (indent != View::npos) line.remove_prefix(indent);
        if (indent == 0 && line.ends_with("{")) scalars.clear();
        if (line.starts_with("float ") && line.ends_with(" = {};")) {
            auto id = line.substr(6, line.size() - 12);
            if (local(id)) scalars.insert(id);
        }
        Assign current{};
        const size_t eq = line.find(" = ");
        if (eq != View::npos && line.ends_with(";") && local(line.substr(0, eq))) {
            current = {line.substr(0, eq), line.substr(eq + 3, line.size() - eq - 4)};
            auto [x, y, z, neg, mul, mag] = prev;
            if (current.value.starts_with("oc_fma(") && scalars.contains(current.name) &&
                scalars.contains(x.name) && scalars.contains(y.name) && scalars.contains(z.name) &&
                local(x.value) && x.value == y.value && x.name != y.name && x.name != x.value &&
                y.name != x.value && z.name != x.name && z.name != y.name && local(z.name) &&
                current.value == "oc_fma(" + std::string(x.name) + "," + std::string(y.name) +
                                 "," + std::string(z.name) + ")") {
                // -k * abs(v), -(product), three copies, then the FMA.
                // Require a literal negative scalar coefficient, not an expression.
                bool negative = false;
                if (mul.name == x.value && z.value == neg.name && mul.name != neg.name &&
                    scalars.contains(mag.name) && scalars.contains(mul.name) && scalars.contains(neg.name) &&
                    z.name != mul.name && neg.value == "-(" + std::string(mul.name) + ")" &&
                    mul.value.starts_with("(float(-") && local(mag.name) &&
                    mag.value.starts_with("abs(") && mag.value.ends_with(")") &&
                    scalars.contains(mag.value.substr(4, mag.value.size() - 5))) {
                    const auto close = mul.value.find(')');
                    float k{};
                    const auto suffix = mul.value.find('f', 8);
                    if (suffix != View::npos && suffix + 1 == close) {
                        auto parsed = std::from_chars(mul.value.data() + 8, mul.value.data() + suffix, k);
                        negative = parsed.ec == std::errc{} && parsed.ptr == mul.value.data() + suffix && k >= 0.f &&
                                   mul.value.substr(close) == ") * " + std::string(mag.name) + ")";
                    }
                }
                out.append(body, start, i + indent + eq + 3 - start);
                out += negative ? "oc_fma_negative_square(" : "oc_fma_square(";
                out += x.name;
                if (!negative) { out += ','; out += z.name; }
                out += ");";
                start = end;
            }
        }
        std::move_backward(prev.begin(), prev.end() - 1, prev.end());
        prev[0] = current;
        i = end + 1;
    }
    if (!start) return false;
    out.append(body, start, body.size() - start);
    body.swap(out);
    return true;
}
} // namespace ocarina::slang_fma
