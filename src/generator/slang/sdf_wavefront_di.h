#pragma once
#include "sdf_wavefront.h"

namespace ocarina::sdf_wavefront {
namespace lowering {
// Each lane can emit both rays. Prefix over the two predicates separately,
// reserve once and address the two answers by pixel and pixel + wfCount.
// The two result arrays and the owner array share one uint4 column, followed
// by two columns each for origins and directions.
inline Text enqueue_di_pair() {
    return R"(
GroupMemoryBarrierWithGroupSync();
uint wfA=WaveActiveCountBits(wfOther), wfB=WaveActiveCountBits(wfIssued);
uint wfOffsetA=WavePrefixCountBits(wfOther), wfOffsetB=WavePrefixCountBits(wfIssued);
uint wfBase=0u;
if(WaveIsFirstLane() && wfA+wfB!=0u){
    InterlockedAdd(wfQueue[1],wfA+wfB,wfBase);
    InterlockedMax(wfQueue[5],(wfBase+wfA+wfB+31u)>>5u);
}
wfBase=WaveReadLaneFirst(wfBase);
if(wfOther){
    uint i=wfBase+wfOffsetA;
    wfData[2u*wfCount+i]=wfPixel;
    ((float4*)wfData)[wfCount+i]=wfEarlier.org_min;
    ((float4*)wfData)[3u*wfCount+i]=wfEarlier.dir_max;
}
if(wfIssued){
    uint i=wfBase+wfA+wfOffsetB;
    wfData[2u*wfCount+i]=wfCount+wfPixel;
    ((float4*)wfData)[wfCount+i]=wfPending.org_min;
    ((float4*)wfData)[3u*wfCount+i]=wfPending.dir_max;
}
)";
}
inline Text dequeue_di_pair() {
    return R"(
if(wfPixel>=wfQueue[1]) return;
Ray wfRay;
wfRay.org_min=((float4*)wfData)[wfCount+wfPixel];
wfRay.dir_max=((float4*)wfData)[3u*wfCount+wfPixel];
wfPixel=wfData[2u*wfCount+wfPixel];
)";
}

// The direct-light kernel has three single-visit shadow sites. A continuation
// re-enters the original nested ifs using saved predicates. This also handles
// lanes that skipped a query, without executing the preceding code twice.
inline Program generate_di(const Text &source) {
    for (auto key : {"#define OC_SOFTWARE_CLIPMAP 1\n", "#define OC_WORKGROUP_X 32\n",
                     "#define OC_WORKGROUP_Y 1\n", "#define OC_WORKGROUP_Z 1\n",
                     "#define OC_SDF_WAVE_RESOLVE 1\n", "#define OC_SOFTWARE_TRACE 1\n"})
        require(source.find(key) != Text::npos);
    for (auto op : {"GroupMemoryBarrier", "Interlocked", "GroupSync", "groupshared", "WaveActive",
                    "WaveRead", "WavePrefix", "oc_warp_", "oc_atomic_", "oc_barrier", "discard;"})
        require(source.find(op) == Text::npos);
    auto label = source.find("[shader(\"compute\")]");
    require(label != Text::npos && source.find("[shader(", label + 1) == Text::npos);
    // In this kernel the only externally visible write is the final
    // reservoir. Also check calls inside generated helper functions.
    for (size_t i = 0; (i = source.find("oc_storage_store_", i)) < label; ++i)
        require(i >= 5 && source.compare(i - 5, 5, "void ") == 0);
    for (auto key : {"_write(", "_write<", "WaveGet", "WaveIs", "WaveMatch", "QuadRead"})
        require(source.find(key) == Text::npos);
    auto push = source.find("    uint group_base_z;\n};\n[[vk::push_constant]] OCPushConstants");
    require(push != Text::npos && push < label);
    std::vector<Text> lines;
    for (size_t i = label; i < source.size();) {
        auto e = source.find('\n', i);
        auto s = strip(source.substr(i, e - i));
        if (!s.empty() && s != ";") lines.push_back(std::move(s));
        if (e == Text::npos) break;
        i = e + 1;
    }
    auto join = [&](size_t begin, size_t end) {
        Text text;
        for (size_t i = begin; i < end; ++i) text += lines[i] + "\n";
        return text;
    };
    require(lines.size() > 12 && lines[1].starts_with("void main(uint3 oc_dispatch_thread_id") &&
            lines.back() == "}" && lines[7] == "if (any(d_idx >= d_dim)) { return; }" &&
            lines[lines.size() - 2].starts_with("oc_storage_store_"));
    size_t header = 8;
    while (header < lines.size() && (lines[header].find("oc_param<") != Text::npos ||
                                     lines[header].find(" = d_idx") != Text::npos ||
                                     lines[header].find(" = d_dim") != Text::npos)) ++header;

    Types parameters;
    for (size_t i = 8; i < header; ++i) {
        const size_t end = lines[i].find(" = ");
        require(end != Text::npos && end != 0);
        const size_t start = lines[i].rfind(' ', end - 1);
        require(start != Text::npos && start + 1 < end);
        auto name = lines[i].substr(start + 1, end - start - 1);
        require(parameters.emplace(name, lines[i].substr(0, start)).second);
    }

    struct Cut {
        size_t line;
        Text answer, accel, ray;
        std::vector<size_t> scopes;
    };
    std::vector<Cut> cuts;
    std::vector<size_t> stack{1};
    const std::regex call(R"((v\d+) = oc_trace_occlusion\((acc\d+),(v\d+)\);)");
    const std::regex negate(R"((v\d+) = !\((v\d+)\);)");
    const std::regex copy(R"(v\d+ = (v\d+);)");
    const std::regex loop(R"(for \(;\((v\d+) < (?:v\d+|u?int\(\d+u?\))\); \1 \+= u?int\(1u?\)\)\{)");
    std::array<Use, 4> segments;
    Names induction;
    for (size_t i = header; i + 1 < lines.size(); ++i) {
        const auto &s = lines[i];
        require(s.find("return") == Text::npos && s.find("oc_dispatch_thread_id") == Text::npos &&
                s.find("oc_texture_write") == Text::npos && s.find("oc_image_write") == Text::npos &&
                (s.find("oc_storage_store_") == Text::npos || i + 2 == lines.size()));
        // Analysis recognizes normal assignments and __ref callables.
        // Reject mutations of replayed parameters or unfamiliar update forms.
        if (s.starts_with("oc_")) require(s == "oc_unreachable();" || s.starts_with("oc_storage_store_"));
        const auto assign = s.find(" = ");
        if (s[0] == 'v' && digit(s[1])) require(assign != Text::npos);
        if (assign != Text::npos) {
            auto target = s.substr(0, s.find_first_of(" .["));
            if (auto arg = parameters.find(target); arg != parameters.end()) {
                // EDSL emits a redundant uint-to-uint copy and copy-back for
                // captured bindless indices. No other parameter write is safe.
                require(assign == target.size() && arg->second == "uint" && s.back() == ';');
                auto tmp = s.substr(assign + 3, s.size() - assign - 4);
                require(lines[i - 1] == tmp + " = " + target + ";" &&
                        std::find(lines.begin() + header, lines.begin() + i,
                                  "uint " + tmp + " = {};") != lines.begin() + i);
            }
        }
        if (s.starts_with("for (")) {
            std::smatch m;
            require(std::regex_match(s, m, loop) && !parameters.contains(m[1].str()));
            induction.insert(m[1]);
            segments[cuts.size()].written.insert(m[1]);
        } else {
            for (auto op : {"++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="})
                require(s.find(op) == Text::npos);
        }
        if (s == "};" || s == "}" || s == "} else {") {
            require(stack.size() > 1);
            stack.pop_back();
        }
        if (s.back() == '{') stack.push_back(i);
        if (s.find("oc_trace_") == Text::npos) {
            segments[cuts.size()].scan(s);
            continue;
        }
        std::smatch m, n, c;
        require(cuts.size() < 3 && i + 3 < lines.size() && std::regex_match(s, m, call) &&
                std::regex_match(lines[i + 1], n, negate) && n[2] == m[1] &&
                std::regex_match(lines[i + 2], c, copy) && c[1] == n[1] && lines[i + 3] == "};");
        require(stack.size() == (cuts.empty() ? 4 : 5));
        cuts.push_back({i, m[1], m[2], m[3], stack});
    }
    require(stack.size() == 1 && cuts.size() == 3 && cuts[0].accel == cuts[1].accel &&
            cuts[1].accel == cuts[2].accel && cuts[0].scopes[1] == cuts[1].scopes[1] &&
            cuts[1].scopes[1] == cuts[2].scopes[1] && cuts[1].scopes[2] == cuts[2].scopes[2]);
    const auto params = join(8, header);
    require(params.find("uint64_t " + cuts[0].accel + " = oc_param<uint64_t >(") != Text::npos);

    const std::regex decl(R"((\w+(?:\[\d+u?\])?|(?:matrix|vector)<[^>]+>) +(v\d+)(\[\d+u?\])? = (?:\{.*\}|matrix<.*\));)");
    const std::regex predicate(R"(if \((v\d+)\) \{)");
    // The only visible effect of the first of the two sibling branches
    // must be "weight = visible ? weight : 0". An issued ray may therefore
    // tentatively leave its weight untouched. Apply the zero after the
    // sibling closes, only if the sibling neither observes nor writes it.
    // A skipped inner branch still executes its original select.
    auto independent = [&]() -> Text {
        const auto &a = cuts[1], &b = cuts[2];
        if (source.find("#define OC_SDF_DI_SERIAL 1\n") != Text::npos ||
            !std::regex_match(lines[a.scopes[3]], predicate) || !std::regex_match(lines[a.scopes[4]], predicate) ||
            a.line + 7 >= b.scopes[3] || b.line + 7 >= lines.size() ||
            lines[a.line + 7] != "};" || lines[b.line + 7] != "};") return {};
        std::smatch visible, zero, select;
        if (!std::regex_match(lines[a.line + 2], visible, std::regex(R"((v\d+) = v\d+;)")) ||
            !std::regex_match(lines[a.line + 4], zero, std::regex(R"((v\d+) = float\(0\.f\);)")) ||
            !std::regex_match(lines[a.line + 5], select, std::regex(R"((v\d+) = select\((v\d+),(v\d+),(v\d+)\);)")) ||
            select[2] != visible[1] || select[4] != zero[1]) return {};
        if (!std::regex_match(lines[b.line + 4], std::regex(R"(v\d+ = float\(0\.f\);)")) ||
            !std::regex_match(lines[b.line + 5], std::regex(R"(v\d+ = select\(v\d+,v\d+,v\d+\);)")) ||
            !std::regex_match(lines[b.line + 6], copy)) return {};
        Text weight = select[3];
        if (lines[a.line + 6] != weight + " = " + select[1].str() + ";") return {};
        // Temporaries must be private to the first sibling. A subsequent
        // read of any of them could observe the provisional answer.
        auto local = [&](size_t start, size_t end, const Text &type, const Text &name) {
            for (size_t i = start + 1; i < end; ++i)
                if (lines[i] == type + " " + name + " = {};") return true;
            return false;
        };
        std::smatch neg;
        if (!std::regex_match(lines[a.line + 1], neg, negate) ||
            !local(a.scopes[4], a.line, "bool", a.answer) ||
            !local(a.scopes[4], a.line, "bool", neg[1]) ||
            !local(a.scopes[3], a.scopes[4], "bool", visible[1]) ||
            !local(a.scopes[3], a.scopes[4], "float", select[1]) ||
            !local(a.scopes[3], a.scopes[4], "float", zero[1])) return {};
        Use sibling;
        for (size_t i = a.line + 8; i <= b.line + 7; ++i) {
            if (lines[i].find("function_") != Text::npos) return {};
            sibling.scan(lines[i]);
        }
        if (sibling.read.contains(weight) || sibling.written.contains(weight) ||
            sibling.passed.contains(weight)) return {};
        return weight;
    };
    const auto weight = independent();
    const bool dual = !weight.empty();
    if (dual) {
        lines[cuts[1].line] = "wfOther=true; wfEarlier=" + cuts[1].ray + "; " + cuts[1].answer + "=false;";
        lines[cuts[2].line + 7] += "\nif(wfData[wfPixel]!=0u) " + weight + "=float(0.f);";
        for (size_t i = cuts[1].line + 1; i < cuts[2].line; ++i) segments[1].scan(lines[i]);
        segments[2] = std::move(segments[3]);
        segments[2].read.insert(weight);
        segments[3] = {};
        cuts.erase(cuts.begin() + 1);
    }
    std::array<Text, 4> parts;
    Names assigned, resident;
    Types types;
    std::map<Text, size_t> declarations;
    std::vector<Names> stores, loads;
    std::vector<Text> reopen;
    parts[0] = join(header, cuts[0].line);
    for (size_t k = 0; k < cuts.size(); ++k) {
        const auto &cut = cuts[k];
        const auto &scopes = cut.scopes;
        assigned = combine(combine(assigned, segments[k].written), segments[k].passed);
        Names live;
        for (size_t j = k + 1; j < segments.size(); ++j)
            live = combine(std::move(live), segments[j].read);
        live = intersect(assigned, live);
        live.erase(cut.answer);
        Names guards;
        for (size_t j = 1; j < scopes.size(); ++j) {
            std::smatch m;
            require(std::regex_match(lines[scopes[j]], m, predicate));
            Text guard = m[1];
            Use branch;
            for (size_t i = scopes[j] + 1; i < cut.line; ++i)
                if (lines[i].find(guard) != Text::npos) branch.scan(lines[i]);
            require(!branch.written.contains(guard) && !branch.passed.contains(guard));
            guards.insert(guard);
            live.insert(guard);
        }
        if (k == 1) resident.clear();
        const auto reload = k == 0 ? live : combine(guards, segments[k + 1].read);
        const auto dirty = combine(segments[k].written, segments[k].passed);
        for (size_t j = 0; j < scopes.size(); ++j) {
            stores.emplace_back();
            loads.emplace_back();
            size_t start = j ? scopes[j] + 1 : header, i = start;
            std::smatch m;
            while (i < cut.line && std::regex_match(lines[i], m, decl)) {
                Text name = m[2], type = m[1].str() + m[3].str();
                if (guards.erase(name)) require(type == "bool");
                if (live.contains(name)) {
                    require(!induction.contains(name));
                    require(declarations.emplace(name, i).first->second == i);
                    const bool save = resident.insert(name).second || dirty.contains(name);
                    auto field = [&](const Text &key, const Text &kind) {
                        types.emplace(key, kind);
                        if (save) stores.back().insert(key);
                        if (reload.contains(name)) loads.back().insert(key);
                    };
                    if (type == "structure_a87718622ecf6cdf") {
                        // Structural type of the 20-byte direct-light reservoir.
                        for (int f = 0; f < 5; ++f)
                            field(name + ".m" + std::to_string(f), f < 2 ? "uint" : "float");
                    } else field(name, type);
                }
                ++i;
            }
            require(i > start && lines[i][0] == 'v' && digit(lines[i][1]));
            reopen.push_back(join(j ? scopes[j] : header, i));
        }
        require(guards.empty());
    }
    // A field keeps its column while its declaring scope spans multiple
    // queries. Skip unchanged stores and load only in stages that use it.
    // A possible inout or conditional assignment counts as both a read and
    // a write. Save sets are per lexical scope, never shared across guards.
    // The first query is unrelated to the paired queries. Let the latter
    // reuse the complete scratch area once the first continuation has read it.
    const auto split = stores.begin() + cuts[0].scopes.size();
    Columns first(types, {stores.begin(), split});
    Columns paired(types, {split, stores.end()});
    // Prefix the paired layouts with exactly the same rows for survivors.
    // The private rows that follow them can overlap in scratch memory.
    Columns left(types, {}), right(types, {});
    std::vector<std::vector<Field>> leftOnly, rightOnly;
    Names inLeft, inRight;
    for (size_t i = cuts[0].scopes.size(); i < stores.size(); ++i) {
        auto &fields = i < cuts[0].scopes.size() + cuts[1].scopes.size() ? inLeft : inRight;
        fields.insert(stores[i].begin(), stores[i].end());
        fields.insert(loads[i].begin(), loads[i].end());
    }
    for (const auto &row : paired.rows) {
        auto uses = [&](const Names &n) {
            return std::any_of(row.begin(), row.end(), [&](auto &f) { return n.contains(f.name); });
        };
        if (uses(inLeft) && uses(inRight)) {
            left.rows.push_back(row);
            right.rows.push_back(row);
        } else (uses(inLeft) ? leftOnly : rightOnly).push_back(row);
    }
    left.rows.insert(left.rows.end(), leftOnly.begin(), leftOnly.end());
    right.rows.insert(right.rows.end(), rightOnly.begin(), rightOnly.end());
    size_t base = 0;
    for (size_t k = 0; k < cuts.size(); ++k) {
        const auto &cut = cuts[k];
        const auto &scopes = cut.scopes;
        const auto &layout = k == 0 ? first : (k == 1 ? left : right);
        parts[k] += "wfIssued=true; wfPending=" + cut.ray + ";\n";
        for (size_t j = scopes.size(); j-- > 0;) {
            // The producer may fill the entire 2N queue before other groups
            // have loaded the first continuation. Keep *both* layouts past it.
            parts[k] += layout.transfer(stores[base + j], true, dual);
            if (j) parts[k] += "}\n";
        }
        for (size_t j = 0; j < scopes.size(); ++j)
            parts[k + 1] += reopen[base + j] + layout.transfer(loads[base + j], false, dual);
        base += scopes.size();
        parts[k + 1] += cut.answer + (dual && k == 1 ? "=(wfData[wfCount+wfPixel]!=0u);\n" :
                                                     "=(wfData[wfPixel]!=0u);\n") +
                        join(cut.line + 1, k + 1 < cuts.size() ? cuts[k + 1].line : lines.size() - 1);
    }
    Program out;
    const auto stride = std::max({first.stride(), left.stride(), right.stride()}) + (dual ? 16u : 0u);
    require(stride <= 2048 && (!dual || (types.contains(weight) && types.at(weight) == "float")));
    out.entries = {"oc_sdf_di_v2_init_" + std::to_string(stride), "oc_sdf_di_v2_front",
                   "oc_sdf_di_v2_shadow0", "oc_sdf_di_v2_body", "oc_sdf_di_v2_shadow1",
                   "oc_sdf_di_v2_pair", "oc_sdf_di_v2_finish"};
    if (dual) {
        out.entries = {"oc_sdf_di_v3_init_" + std::to_string(stride), "oc_sdf_di_v3_front",
                       "oc_sdf_di_v3_shadow0", "oc_sdf_di_v3_body", "oc_sdf_di_v3_shadow1",
                       "oc_sdf_di_v3_finish"};
    }
    out.source = source;
    out.source.insert(push + Text("    uint group_base_z;\n").size(), "    uint64_t wfAddress;\n    uint wfCount;\n");
    // Dispatch order: init, front, shadow0, body, shadow1, pair, shadow0,
    // finish. Clearing only the opposite counter avoids a cross-group race.
    for (size_t stage = 0; stage < out.entries.size(); ++stage) {
        const bool query = stage == 2 || stage == 4;
        Text prefix = join(0, 7);
        prefix.replace(prefix.find("void main("), 10, "void " + out.entries[stage] + "(");
        out.source += "\n" + prefix +
            "uint* wfQueue=(uint*)oc_push.wfAddress;\n"
            "uint* wfData=wfQueue+8u;\n"
            "uint wfCount=oc_push.wfCount;\n";
        out.source += query ? "uint wfPixel=oc_dispatch_thread_id.x;\n" :
            "uint wfPixel=oc_dispatch_thread_id.x+oc_dispatch_thread_id.y*d_dim.x;\n";
        if (stage == 0) out.source += reset_queue(0);
        else if (query)
            out.source += params + (dual && stage == 4 ? dequeue_di_pair() : dequeue(stage == 2 ? 0 : 1)) +
                          "wfData[wfPixel]=uint(oc_trace_occlusion(" + cuts[0].accel + ",wfRay));\n";
        else if (stage + 1 == out.entries.size()) out.source += lines[7] + "\n" + params + parts[cuts.size()];
        else if (dual && stage == 3) {
            out.source += "bool wfOther=false,wfIssued=false; Ray wfEarlier=(Ray)0,wfPending=(Ray)0;\n"
                          "if(all(d_idx<d_dim)){\n" + params + parts[1] +
                          "wfData[wfPixel]=0u;\n}\n" + enqueue_di_pair();
        }
        else {
            const unsigned slot = stage == 3 ? 1 : 0;
            if (stage != 5) out.source += reset_queue(1 - slot);
            out.source += "bool wfIssued=false; Ray wfPending=(Ray)0;\nif(all(d_idx<d_dim)){\n" +
                          params + parts[stage / 2] + "}\n" + enqueue(slot, "wfPending");
        }
        out.source += "}\n";
    }
    return out;
}
} // namespace lowering

inline std::optional<Program> lower_di(const Text &source) {
    try { return lowering::generate_di(source); }
    catch (const lowering::Unsupported &) { return std::nullopt; }
    catch (const std::regex_error &) { return std::nullopt; }
}
} // namespace ocarina::sdf_wavefront
