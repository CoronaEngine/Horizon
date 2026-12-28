#pragma once
// Private lowering for the shared path-candidate loop. The input is Horizon's
// own structured Slang, before device compilation, never an external shader.
// Limit the transform to the known independent-pixel kernel and refuse changes
// to the supported grammar. The ordinary entry point remains available.
#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ocarina::sdf_wavefront {
using Text = std::string;
using Names = std::set<Text>;
using Types = std::map<Text, Text>;
struct Program {
    Text source;
    std::vector<Text> entries;
};

namespace lowering {
struct Unsupported {};
inline void require(bool valid) { if (!valid) throw Unsupported{}; }
inline bool identifier(char c) { return c == '_' || std::isalnum(static_cast<unsigned char>(c)); }
inline bool digit(char c) { return c >= '0' && c <= '9'; }
inline Names intersect(const Names &a, const Names &b) {
    Names dst;
    for (auto &v : a) if (b.contains(v)) dst.insert(v);
    return dst;
}
inline Names combine(Names a, const Names &b) {
    a.insert(b.begin(), b.end());
    return a;
}
struct Calls {
    Names byValue;
    std::map<Text, std::vector<bool>> outputs;
    explicit Calls(std::string_view declarations) {
        for (size_t p = 0; (p = declarations.find("function_", p)) != Text::npos; ++p) {
            const auto begin = declarations.find('(', p);
            if (begin == Text::npos) break;
            const auto end = declarations.find(')', begin);
            if (end == Text::npos) break;
            auto params = declarations.substr(begin + 1, end - begin - 1);
            if (end + 1 >= declarations.size() || declarations[end + 1] != '{' ||
                params.find('(') != Text::npos) continue;
            const Text name(declarations.substr(p, begin - p));
            if (params.find("ref") == Text::npos && params.find("out") == Text::npos) {
                byValue.insert(name);
                continue;
            }
            // Function::append_output_argument and mapping_output_argument
            // generate these hidden references for a callee's local results.
            // Parameters are separated by a newline, including matrix types.
            auto &slots = outputs[name];
            for (;;) {
                const auto comma = params.find(",\n");
                const auto param = params.substr(0, comma);
                slots.push_back(param.starts_with("__ref ") &&
                                (param.ends_with("_pass") || param.ends_with("_output")));
                if (comma == Text::npos) break;
                params.remove_prefix(comma + 2);
            }
        }
    }
};
struct Use {
    Names read, written, passed, generated;
    void scan(const Text &s, const Calls *calls = nullptr, Names *defined = nullptr) {
        // Generated locals have the form v<decimal>. Unknown callables can
        // modify any argument. A component store preserves other components.
        const size_t fn = s.find("function_");
        const auto begin = fn == Text::npos ? Text::npos : s.find('(', fn);
        const auto callee = begin == Text::npos ? Text{} : s.substr(fn, begin - fn);
        const bool call = fn != Text::npos && (!calls || s.find("function_", fn + 1) != Text::npos ||
                                              !calls->byValue.contains(callee));
        if (calls && call && fn == 0 && s.ends_with(");") && begin != Text::npos &&
            s.find('(', begin + 1) == Text::npos) {
            auto it = calls->outputs.find(callee);
            if (it != calls->outputs.end() &&
                it->second.size() == 1u + static_cast<size_t>(std::count(s.begin(), s.end(), ','))) {
                size_t pos = begin + 1;
                for (bool output : it->second) {
                    auto end = s.find_first_of(",)", pos);
                    if (output) {
                        const auto arg = s.substr(pos, end - pos);
                        if (!read.contains(arg) && !written.contains(arg)) generated.insert(arg);
                    }
                    pos = end + 1;
                }
            }
        }
        Text assigned;
        for (size_t i = 0; (i = s.find('v', i)) != Text::npos; ++i) {
            if ((i && identifier(s[i - 1])) || !digit(s[i + 1])) continue;
            size_t end = i + 2;
            while (digit(s[end])) ++end;
            if (identifier(s[end])) continue;
            auto name = s.substr(i, end - i);
            if (defined && i == 0 && s.compare(end, 3, " = ") == 0)
                assigned = name;
            else if (!defined || !defined->contains(name))
                read.insert(name);
            if (call && i > fn) passed.insert(name);
            if (i == 0 && (s[end] == '[' || s[end] == '.' || s.compare(end, 3, " = ") == 0))
                written.insert(name);
        }
        // Read the RHS first, including self-assignment.
        if (!assigned.empty()) defined->insert(assigned);
    }
};
struct Field { Text name, kind, expr; };
struct Columns {
    std::vector<std::vector<Field>> rows;
    static constexpr size_t reserved = 4; // status, owner, shadow, hit and queued ray
    explicit Columns(const Types &types, const std::vector<Names> &saves) {
        std::map<unsigned, std::vector<Field>> bins;
        for (auto &[name, type] : types) {
            unsigned mask = 0;
            for (auto &save : saves) mask = 2 * mask + save.contains(name);
            if (!mask) continue;
            auto add = [&](Text kind, Text suffix) { bins[mask].push_back({name, kind, name + suffix}); };
            if (type == "Ray" || type == "TriangleHit") {
                if (type == "TriangleHit") {
                    add("uint", ".inst_id"); add("uint", ".prim_id");
                    add("float", ".bary.x"); add("float", ".bary.y");
                } else {
                    for (auto member : {".org_min.", ".dir_max."})
                        for (char c : std::string_view("xyzw")) add("float", Text(member) + c);
                }
            } else if (type == "structure_3962ad2eb5c211f7") {
                // Structural type hash of the ten-float sample. Other layouts
                // must be explicitly supported before crossing a cut.
                for (auto member : {".m0.m0", ".m0.m1", ".m1"})
                    for (int i = 0; i < 3; ++i) add("float", Text(member) + "[" + std::to_string(i) + "]");
                add("float", ".m2");
            } else if (type == "float[1u]" || type == "float[3u]") {
                for (int i = 0; i < type[6] - '0'; ++i) add("float", "[" + std::to_string(i) + "]");
            } else {
                const bool vec = digit(type.back());
                Text base = vec ? type.substr(0, type.size() - 1) : type;
                require(base == "float" || base == "bool" || base == "int" || base == "uint");
                if (!vec) add(base, {});
                else {
                    require(type.back() >= '2' && type.back() <= '4');
                    for (int i = 0; i < type.back() - '0'; ++i) add(base, Text(".") + "xyzw"[i]);
                }
            }
        }
        // Only fields with identical save sets may share a vector. A partial
        // write here would corrupt values on early exits.
        for (auto &[mask, fields] : bins)
            for (size_t i = 0; i < fields.size(); i += 4)
                rows.emplace_back(fields.begin() + i, fields.begin() + std::min(fields.size(), i + 4));
        require(stride() <= 2048);
    }
    size_t stride() const { return 16 * (reserved + rows.size()); }
    Text transfer(const Names &names, bool save) const {
        Text out;
        for (size_t i = 0; i < rows.size(); ++i) {
            auto &row = rows[i];
            if (std::none_of(row.begin(), row.end(), [&](auto &f) { return names.contains(f.name); })) continue;
            Text ptr = "((uint4*)wfData)+" + std::to_string(i + reserved) + "u*wfCount+wfPixel";
            if (save) {
                out += "storeAligned<16>(" + ptr + ",uint4(";
                for (size_t k = 0; k < 4; ++k) {
                    if (k) out += ',';
                    if (k >= row.size()) { out += "0u"; continue; }
                    const auto &f = row[k];
                    require(names.contains(f.name));
                    if (f.kind == "uint") out += f.expr;
                    else out += (f.kind == "bool" ? "uint(" : "asuint(") + f.expr + ")";
                }
                out += "));\n";
            } else {
                out += "{ uint4 wfCol=loadAligned<16>(" + ptr + ");\n";
                for (size_t k = 0; k < row.size(); ++k) {
                    auto &f = row[k];
                    if (!names.contains(f.name)) continue;
                    Text v = Text("wfCol.") + "xyzw"[k];
                    out += f.expr + "=";
                    if (f.kind == "bool") out += "(" + v + "!=0u)";
                    else if (f.kind == "uint") out += v;
                    else out += "as" + f.kind + "(" + v + ")";
                    out += ";\n";
                }
                out += "}\n";
            }
        }
        return out;
    }
};

// Two live counts followed by two VkDispatchIndirectCommand triples. Each
// producer clears only the opposite slot, after its previous consumer.
inline Text reset_queue(unsigned slot) {
    const unsigned arg = 2 + 3 * slot;
    return "if(wfPixel==0u){wfQueue[" + std::to_string(slot) + "]=0u;wfQueue[" +
           std::to_string(arg) + "]=0u;wfQueue[" + std::to_string(arg + 1) +
           "]=1u;wfQueue[" + std::to_string(arg + 2) + "]=1u;}\n";
}
inline Text enqueue(unsigned slot, const Text &ray) {
    // Called at a uniform exit, even for inactive paths and padding lanes.
    // One 32-lane subgroup reserves a contiguous span in lane order. Publish
    // its upper bound directly so no CPU readback or count kernel is needed.
    return "GroupMemoryBarrierWithGroupSync();\n"
           "uint wfN=WaveActiveCountBits(wfIssued);\n"
           "uint wfOffset=WavePrefixCountBits(wfIssued);\n"
           "uint wfBase=0u;\n"
           "if(WaveIsFirstLane() && wfN!=0u){\n"
           "InterlockedAdd(wfQueue[" + std::to_string(slot) + "],wfN,wfBase);\n"
           "InterlockedMax(wfQueue[" + std::to_string(2 + slot * 3) + "],(wfBase+wfN+31u)>>5u);}\n"
           "wfBase=WaveReadLaneFirst(wfBase);\n"
           "if(wfIssued){ uint wfIndex=wfBase+wfOffset;\n"
           "wfData[wfCount+wfIndex]=wfPixel;\n"
           "((float4*)wfData)[2u*wfCount+wfIndex]=" + ray + ".org_min;\n"
           "((float4*)wfData)[3u*wfCount+wfIndex]=" + ray + ".dir_max; }\n";
}
inline Text dequeue(unsigned slot) {
    return "if(wfPixel>=wfQueue[" + std::to_string(slot) +
           "]) return; Ray wfRay; wfRay.org_min=((float4*)wfData)[2u*wfCount+wfPixel];"
           "wfRay.dir_max=((float4*)wfData)[3u*wfCount+wfPixel];"
           "wfPixel=wfData[wfCount+wfPixel];\n";
}
inline Text strip(const Text &line) {
    Text r;
    for (size_t i = 0; i < line.size();) {
        auto j = line.find("/*", i);
        r.append(line, i, j - i);
        if (j == Text::npos) break;
        i = line.find("*/", j + 2);
        require(i != Text::npos);
        i += 2;
    }
    auto first = r.find_first_not_of(" \t");
    if (first == Text::npos) return {};
    return r.substr(first, r.find_last_not_of(" \t\r") - first + 1);
}
inline Program generate(const Text &source) {
    for (auto key : {"#define OC_SOFTWARE_CLIPMAP 1\n", "#define OC_WORKGROUP_X 32\n",
                     "#define OC_WORKGROUP_Y 1\n", "#define OC_WORKGROUP_Z 1\n",
                     "#define OC_SDF_WAVE_RESOLVE 1\n", "#define OC_SOFTWARE_TRACE 1\n"})
        require(source.find(key) != Text::npos);
    for (auto op : {"GroupMemoryBarrier", "Interlocked", "GroupSync", "groupshared", "WaveActive",
                    "WaveRead", "WavePrefix", "WaveGet", "WaveIs", "WaveMatch", "QuadRead",
                    "oc_warp_", "oc_atomic_", "oc_barrier", "discard;"})
        require(source.find(op) == Text::npos);
    auto label = source.find("[shader(\"compute\")]");
    require(label != Text::npos && source.find("[shader(", label + 1) == Text::npos);
    auto push = source.find("    uint group_base_z;\n};\n[[vk::push_constant]] OCPushConstants");
    require(push != Text::npos && push < label);
    const auto firstTrace = source.find("oc_trace_");
    require(firstTrace > label && firstTrace != Text::npos);
    const auto secondTrace = source.find("oc_trace_", firstTrace + 1);
    require(secondTrace != Text::npos && source.find("oc_trace_", secondTrace + 1) == Text::npos);
    std::vector<Text> lines;
    for (size_t i = label; i < source.size();) {
        auto e = source.find('\n', i);
        auto s = strip(source.substr(i, e - i));
        if (!s.empty() && s != ";") lines.push_back(std::move(s));
        if (e == Text::npos) break;
        i = e + 1;
    }
    auto find = [&](size_t from, std::string_view key) {
        while (from < lines.size() && !lines[from].starts_with(key)) ++from;
        require(from < lines.size());
        return from;
    };
    auto join = [&](size_t begin, size_t end) {
        Text text;
        for (size_t i = begin; i < end; ++i) text += lines[i] + "\n";
        return text;
    };
    require(lines.size() > 12 && lines[1].starts_with("void main(uint3 oc_dispatch_thread_id") &&
            lines.back() == "}" && lines[7] == "if (any(d_idx >= d_dim)) { return; }");
    const size_t loop = find(7, "for (;(");
    auto match = [&](size_t i, const char *pattern) {
        std::smatch m;
        require(i < lines.size() && std::regex_match(lines[i], m, std::regex(pattern)));
        return m;
    };
    auto forMatch = match(loop, R"(for \(;\((v\d+) < (v\d+)\); \1 \+= int\(1\)\)\{)");
    Text counter = forMatch[1], limit = forMatch[2];
    require(lines[loop - 1] == counter + " = int(0);");
    Types types;
    Names outer, local;
    const std::regex decl(R"((\w+(?:\[\d+u?\])?|matrix<[^>]+>) +(v\d+)(\[\d+u?\])? = (?:\{.*\}|matrix<.*\));)");
    auto declarations = [&](size_t i, Names &names) {
        std::smatch m;
        while (i < lines.size() && std::regex_match(lines[i], m, decl)) {
            Text name = m[2];
            require(types.emplace(name, m[1].str() + m[3].str()).second);
            names.insert(name);
            ++i;
        }
        return i;
    };
    size_t header = 8;
    while (header < loop && (lines[header].find(" = oc_param") != Text::npos ||
                             lines[header].find(" = d_idx") != Text::npos ||
                             lines[header].find(" = d_dim") != Text::npos)) ++header;
    size_t init = declarations(header, outer), inner = declarations(loop + 1, local);
    require(header < init && init < loop && loop + 1 < inner && inner < lines.size());
    require(lines[init][0] == 'v' && lines[inner][0] == 'v');
    size_t closest = 0, shadow = 0, end = 0;
    // Track the target of break and continue, not source comments or line
    // numbers. Nested BSDF switches and sampling loops remain intact.
    enum Scope { Block, Loop, Switch };
    std::vector<Scope> scopes;
    std::vector<size_t> exits;
    for (size_t i = inner; i < lines.size(); ++i) {
        auto &s = lines[i];
        if (s == "};" || s == "}") {
            if (scopes.empty()) { end = i; break; }
            scopes.pop_back();
        } else if (s.ends_with("{") && !s.starts_with("} else")) {
            scopes.push_back(s.starts_with("for (") || s.starts_with("while (") ? Loop :
                             s.starts_with("switch (") ? Switch : Block);
        } else if (s == "break;" || s == "continue;") {
            if (std::none_of(scopes.begin(), scopes.end(), [&](Scope k) {
                    return k == Loop || (k == Switch && s == "break;");
                })) {
                // A rewritten continue exits the synthetic producer loop.
                // A surrounding switch would intercept that break.
                require(std::find(scopes.begin(), scopes.end(), Switch) == scopes.end());
                exits.push_back(i);
            }
        }
        if (s.find("oc_trace_closest(") != Text::npos) {
            require(scopes.size() == 1 && scopes.front() == Block);
            closest = i;
        }
        if (s.find("oc_trace_occlusion(") != Text::npos) {
            require(scopes.size() == 1 && scopes.front() == Block);
            shadow = i;
        }
    }
    const size_t cut = shadow + 3;
    require(inner < closest && closest < shadow && cut < end && end + 1 < lines.size());
    require(exits.size() == 4 && lines[exits[0]] == "break;" && lines[exits[1]] == "continue;" &&
            exits[1] < shadow && cut < exits[2] && lines[exits[2]] == "break;" && lines[exits[3]] == "break;");
    auto nearCall = match(closest, R"((v\d+) = oc_trace_closest\((acc\d+),(v\d+)\);)");
    auto anyCall = match(shadow, R"((v\d+) = oc_trace_occlusion\((acc\d+),(v\d+)\);)");
    auto copy = match(shadow + 1, R"((v\d+) = (v\d+);)");
    Text hit = nearCall[1], accel = nearCall[2], ray = nearCall[3], occluded = copy[1];
    require(accel == anyCall[2].str() && copy[2].str() == anyCall[1].str() && lines[shadow+2] == "};");
    // The first hit is already available. Subsequent iterations always
    // consume the ray stored by the preceding iteration.
    require(closest >= inner + 8 && lines[closest-5] == "} else {");
    auto reuse = match(closest-8, R"(if \((v\d+)\) \{)")[1].str();
    require(lines[closest-6] == reuse + " = false;" && lines[closest+1].starts_with("v") &&
            lines[closest+2] == "};" && types[reuse] == "bool");
    Use before, front, back, post, preTrace;
    const Calls calls(std::string_view(source).substr(0, label));
    // Definitions can dominate reads inside one branch without escaping it.
    // Never propagate them out of a conditional, a case or a possibly empty loop.
    std::vector<Names> defined(1);
    Names frontDefined, backDefined;
    int reuseWrites = 0;
    for (size_t i = init; i < lines.size(); ++i) {
        auto &s = lines[i];
        require(s.find("return") == Text::npos && s.find("oc_dispatch_thread_id") == Text::npos);
        // Only plain assignments and the generator's loop increment are
        // modeled. Refuse new syntax before discarding a possibly live value.
        if (s[0] == 'v' && digit(s[1])) require(s.find(" = ") != Text::npos);
        require(s.find("++") == Text::npos && s.find("--") == Text::npos);
        if (s.starts_with("} else")) require(s == "} else {");
        if (s.starts_with(reuse + " = ")) {
            require((i < loop && s == reuse + " = true;") || i == closest - 6);
            ++reuseWrites;
        }
        if (i < loop) before.scan(s, &calls);
        else if (i == loop) front.scan(s);
        else if (i >= inner && i != end) {
            if (s == "};" || s == "}" || s == "} else {") {
                if (i + 1 == lines.size()) break;
                require(defined.size() > 1);
                defined.pop_back();
            }
            if (s.starts_with("case ") || s.starts_with("default:")) {
                require(defined.size() > 1);
                defined.back() = defined[defined.size() - 2];
            }
            if (i == exits[0]) frontDefined = defined.front();
            if (i == exits[2]) backDefined = defined.front();
            auto &region = i < cut ? front : i < end ? back : post;
            region.scan(s, &calls, &defined.back());
            if (s.ends_with("{")) defined.push_back(defined.back());
            if (i + 1 == cut || i + 1 == end) {
                require(defined.size() == 1);
                defined.front().clear();
            }
        }
        if (inner <= i && i < closest) preTrace.scan(s);
    }
    require(reuseWrites == 2 && !preTrace.read.contains(ray));
    before.written = combine(before.written, before.passed);

    Names live = intersect(outer, combine(combine(front.read, back.read), post.read));
    live = intersect(live, combine(before.written, combine(front.written, back.written)));
    // A single section can carry an inout across iterations even without
    // any explicit assignment. Only hidden outputs can be regenerated.
    for (const auto *part : {&front, &back})
        for (auto &name : part->passed)
            if (outer.contains(name) && part->read.contains(name) && !part->generated.contains(name))
                live.insert(name);
    live = combine(live, intersect(outer, intersect(front.passed, combine(back.read, post.read))));
    live = combine(live, intersect(outer, intersect(back.passed, combine(front.read, post.read))));
    front.written = combine(front.written, front.passed);
    back.written = combine(back.written, back.passed);
    auto cross = intersect(local, intersect(front.written, back.read));
    require(live.contains(counter) && live.contains(limit) && live.contains(ray) && live.contains(reuse));
    require(cross.erase(occluded) == 1 && types[occluded] == "bool" && types[ray] == "Ray");
    Names frontOut = intersect(live, front.written), backOut = intersect(live, back.written);
    backOut.insert(counter);
    const Names finishIn = intersect(post.read, live);
    auto inputs = [&](const Use &part, const Names &outputs, const Names &unconditional) {
        Names need = intersect(live, part.read);
        for (auto &v : outputs) if (!unconditional.contains(v)) need.insert(v);
        return need;
    };
    const Names frontIn = inputs(front, frontOut, frontDefined);
    const Names backIn = combine(inputs(back, backOut, backDefined), {counter, limit, ray});
    const Names frontBreak = intersect(frontOut, finishIn), backBreak = intersect(backOut, finishIn);
    const Names restart = combine(frontOut, {counter});
    Columns layout(types, {live, frontOut, cross, backOut, frontBreak, backBreak, restart});
    auto load = [&](const Names &n) { return layout.transfer(n, false); };
    auto store = [&](const Names &n) { return layout.transfer(n, true); };
    Text more = "(" + counter + "<" + limit + ")";
    Text advance = counter + "+=int(1);\n";
    // 0 finished, 1 front, 2/5 back with a local false/true, 3 back with
    // a shadow result, 4 a continue pending a closest query. In particular,
    // the caller can suppress next-event estimation without issuing a ray.
    auto section = [&](size_t begin, size_t stop, const Names &breaking) {
        Text r;
        for (size_t i = begin; i < stop; ++i) {
            if (std::find(exits.begin(), exits.end(), i) != exits.end()) {
                if (lines[i] == "break;") r += "{\n" + store(breaking) + "wfData[wfPixel]=0u; break; }\n";
                else r += "{\n" + advance + store(restart) + "wfData[wfPixel]=" + more + "?4u:0u; break; }\n";
            } else if (i == closest) {
                r += "{ uint4 wfHit=((uint4*)wfData)[wfCount+wfPixel];\n" +
                     hit + ".inst_id=wfHit.x;" + hit + ".prim_id=wfHit.y;" + hit + ".bary=asfloat(wfHit.zw); }\n";
            } else if (i == shadow) {
                r += "wfIssued=true; wfPending=" + anyCall[3].str() + "; " + anyCall[1].str() + "=false;\n";
            } else r += lines[i] + "\n";
        }
        return r;
    };
    const Text decls = join(header, init), locals = join(loop + 1, inner);
    Program out;
    out.entries = {"oc_sdf_v2_init_" + std::to_string(layout.stride()), "oc_sdf_v2_front", "oc_sdf_v2_shadow",
                   "oc_sdf_v2_back", "oc_sdf_v2_closest", "oc_sdf_v2_finish"};
    out.source = source;
    out.source.insert(push + Text("    uint group_base_z;\n").size(), "    uint64_t wfAddress;\n    uint wfCount;\n");
    auto emit = [&](size_t stage, const Text &body) {
        const bool query = stage == 2 || stage == 4;
        const bool producer = stage == 1 || stage == 3;
        // Query dispatches are one-dimensional. Producer exits leave only
        // this synthetic loop, so inactive threads still reach the ballot.
        Text prefix = join(0, 7) + (producer || query ? Text{} : lines[7] + "\n") + join(8, header);
        prefix.replace(prefix.find("void main("), 10, "void " + out.entries[stage] + "(");
        out.source += "\n" + prefix +
            "uint* wfQueue=(uint*)oc_push.wfAddress;\n"
            "uint* wfData=wfQueue+8u;\n"
            "uint wfCount=oc_push.wfCount;\n";
        out.source += query ? "uint wfPixel=oc_dispatch_thread_id.x;\n" :
            "uint wfPixel=oc_dispatch_thread_id.x+oc_dispatch_thread_id.y*d_dim.x;\n";
        if (producer)
            out.source += "bool wfIssued=false; Ray wfPending=(Ray)0;\ndo {\nif(any(d_idx>=d_dim)) break;\n";
        out.source += body;
        if (producer)
            out.source += "} while(false);\n" + enqueue(stage == 1 ? 1 : 0, "wfPending");
        out.source += "}\n";
    };
    emit(0, join(header, loop) + store(live) + "wfData[wfPixel]=uint(" + more + ");\n" + reset_queue(1));
    // A producer may only clear the counter of the opposite queue after
    // consumption. No workgroup can assume that another group ran first.
    emit(1, reset_queue(0) + "if(wfData[wfPixel]!=1u) break;\n" +
        decls + locals + load(frontIn) +
        section(inner, cut, frontBreak) + store(frontOut) + store(cross) +
        "wfData[wfPixel]=wfIssued?3u:(" + occluded + "?5u:2u);\n");
    emit(2, dequeue(1) + "wfData[2u*wfCount+wfPixel]=uint(oc_trace_occlusion(" + accel + ",wfRay));\n");
    emit(3, reset_queue(1) + "uint wfPart=wfData[wfPixel];\n"
            "if(wfPart==4u){ Ray " + ray + ";\n" + load({ray}) + "wfData[wfPixel]=1u;\n" +
        "wfPending=" + ray + "; wfIssued=true; break;}\nif(wfPart<2u)break;\n" +
        decls + locals + load(backIn) + load(cross) +
        occluded + "=wfPart==5u || (wfPart==3u && wfData[2u*wfCount+wfPixel]!=0u);\n" +
        section(cut, end, backBreak) + advance + store(backOut) +
        "wfData[wfPixel]=uint(" + more + ");\nwfIssued=" + more + "; wfPending=" + ray + ";\n");
    emit(4, dequeue(0) + "TriangleHit wfAnswer=oc_trace_closest(" + accel + ",wfRay);\n"
        "((uint4*)wfData)[wfCount+wfPixel]=uint4(wfAnswer.inst_id,wfAnswer.prim_id,asuint(wfAnswer.bary));\n");
    // The number of split iterations is only a scheduling budget. Continue
    // arbitrary remaining depth from the loop header (not the prologue).
    // Do not issue the last queued closest ray before entering this tail.
    emit(5, decls + "if(wfData[wfPixel]!=0u){\n" + load(live) + join(loop, end + 1) +
        "}else{\n" + load(finishIn) + "}\n" + join(end + 1, lines.size() - 1));
    return out;
}
} // namespace lowering

inline std::optional<Program> lower(const Text &source) {
    try { return lowering::generate(source); }
    catch (const lowering::Unsupported &) { return std::nullopt; }
    catch (const std::regex_error &) { return std::nullopt; }
}
} // namespace ocarina::sdf_wavefront
