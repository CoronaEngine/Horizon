#include "generator/slang/sdf_wavefront.h"
#include <array>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

namespace {
using ocarina::sdf_wavefront::lower;
using std::string;
using std::string_view;

void check(bool condition, string_view message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

// Match the structured source emitted by Horizon. This exercises the split
// before device compilation, without a Vulkan device or a shader cache.
constexpr string_view kernel = R"slang(#define OC_SOFTWARE_CLIPMAP 1
#define OC_SOFTWARE_TRACE 1
#define OC_SDF_WAVE_RESOLVE 1
#define OC_WORKGROUP_X 32
#define OC_WORKGROUP_Y 1
#define OC_WORKGROUP_Z 1
struct OCPushConstants {
    uint64_t args;
    uint dim_x, dim_y, dim_z, group_base_x, group_base_y;
    uint group_base_z;
};
[[vk::push_constant]] OCPushConstants oc_push;
[shader("compute")] [numthreads(OC_WORKGROUP_X, OC_WORKGROUP_Y, OC_WORKGROUP_Z)]
void main(uint3 oc_dispatch_thread_id : SV_DispatchThreadID, uint3 oc_group_id_in : SV_GroupID, uint3 oc_group_thread_id_in : SV_GroupThreadID){
    uint3 oc_group_base = uint3(oc_push.group_base_x, oc_push.group_base_y, oc_push.group_base_z);
    oc_group_id = oc_group_id_in + oc_group_base;
    oc_group_thread_id = oc_group_thread_id_in;
    uint3 d_dim = uint3(oc_push.dim_x, oc_push.dim_y, oc_push.dim_z);
    uint3 d_idx = oc_dispatch_thread_id + oc_group_base * uint3(OC_WORKGROUP_X, OC_WORKGROUP_Y, OC_WORKGROUP_Z);
    if (any(d_idx >= d_dim)) { return; }
    uint64_t acc20 = oc_param<uint64_t >(0u);
    int v0 = {};
    uint v1 = {};
    Ray v2 = {{}, {}};
    bool v3 = {};
    TriangleHit v4 = {{}, {}, {}};
    float v5 = {};
    v1 = uint(99u);
    v2.dir_max.w = float(1e+16f);
    v3 = true;
    v4.inst_id = d_idx.x;
    function_seed(v5);
    v0 = int(0);
    for (;(v0 < v1); v0 += int(1)){
        TriangleHit v6 = {{}, {}, {}};
        bool v7 = {};
        uint v8 = {};
        float v10 = {};
        v7 = false;
        if (v3) {
            v6 = v4;
            v3 = false;
        } else {
            TriangleHit v11 = {{}, {}, {}};
            v11.inst_id = uint(4294967295u);
            v11.prim_id = uint(4294967295u);
            v11.bary = float2(float(0.f),float(0.f));
            v11 = oc_trace_closest(acc20,v2);
            v6 = v11;
        };
        if (v6.inst_id == uint(4294967295u)) {
            break;
        };
        for (;(v8 < uint(3u)); v8 += uint(1u)){
            if (v8 == uint(1u)) {
                continue;
            };
            switch (v8) {
                case 0:
                    break;
            };
        };
        if (v6.prim_id == uint(7u)) {
            v2.org_min.w = float(1.f);
            continue;
        };
        v10 = v5;
        if (v0 == int(0)) {
            v7 = true;
        } else {
            bool v9 = {};
            v9 = oc_trace_occlusion(acc20,v2);
            v7 = v9;
        };
        if (v7) {
            break;
        };
        if (v10 < float(0.f)) {
            break;
        };
        v2.org_min.w = v10;
    };
    function_output(v5);
}
)slang";

void check_stages() {
    auto program = lower(string(kernel));
    check(program.has_value(), "eligible loop rejected");
    check(program->entries.size() == 6, "incorrect number of GI entry points");
    string_view source = program->source;
    check(source.find(kernel.substr(kernel.find("[shader("))) != string_view::npos, "direct entry changed");
    std::array<string_view, 6> stages;
    for (size_t i = stages.size(); i-- > 0;) {
        auto start = source.find("void " + program->entries[i] + "(");
        check(start != string_view::npos, "missing or reordered stage");
        stages[i] = source.substr(start);
        source = source.substr(0, start);
    }
    const auto &[init, front, shadow, back, closest, finish] = stages;
    auto has = [](string_view stage, string_view text) { return stage.find(text) != string_view::npos; };
    for (auto producer : {front, back}) {
        check(!has(producer, "return;") && has(producer, "if(any(d_idx>=d_dim)) break;") &&
              has(producer, "WavePrefixCountBits(wfIssued)") && has(producer, "WaveReadLaneFirst(wfBase)") &&
              has(producer, "InterlockedMax(wfQueue[") && has(producer, "wfBase+wfN+31u"),
              "padding or inactive lanes could skip the subgroup reservation");
    }
    for (auto query : {shadow, closest})
        check(has(query, "wfPixel=oc_dispatch_thread_id.x;") && !has(query, "any(d_idx >=") &&
              has(query, "wfPixel>=wfQueue["), "indirect query could drop rays past the first row");
    check(has(init, "v3 = true;") && has(init, "asuint(v5)") && has(front, "v5=asfloat("),
          "initial hit or callable output lost across initialization");
    check(has(front, "if (v3) {\nv6 = v4;\nv3 = false;") && has(front, "v11.inst_id=wfHit.x;"),
          "cached and queued hits no longer select the original branches");
    check(has(front, "if (v8 == uint(1u)) {\ncontinue;") && has(front, "case 0:\nbreak;"),
          "nested loop or switch exit rewritten as a path exit");
    check(has(front, "wfData[wfPixel]=(v0<v1)?4u:0u;") && has(back, "if(wfPart==4u)"),
          "path continue lost its pending closest query");
    check(has(front, "wfIssued?3u:(v7?5u:2u)") && has(back, "v7=wfPart==5u || (wfPart==3u &&"),
          "skipped shadow did not preserve both local boolean values");
    check(has(front, "asuint(v10)") && has(back, "v10=asfloat("), "local value lost across shadow");
    check(!has(front, "oc_trace_") && !has(back, "oc_trace_") &&
          has(shadow, "oc_trace_occlusion(acc20,wfRay)") && has(closest, "oc_trace_closest(acc20,wfRay)"),
          "query escaped its dedicated stage");
    check(has(finish, "if(wfData[wfPixel]!=0u)") && has(finish, "v0=asint(") &&
          has(finish, "for (;(v0 < v1); v0 += int(1)){") && has(finish, "oc_trace_closest(acc20,v2)") &&
          has(finish, "oc_trace_occlusion(acc20,v2)") && !has(finish, "function_seed(") &&
          has(finish, "function_output(v5);"), "overflow tail failed to resume the original loop");
}

void check_lifetimes() {
    string source(kernel);
    source.insert(source.find("float v5"),
        "float v12 = {};\nfloat v13 = {};\nfloat v14 = {};\nfloat v15 = {};\nfloat v16 = {};\n");
    source.insert(source.find("[shader("),
        "void function_mix(__ref float v0_outer,\n__ref float v1_output){\n"
        "v0_outer = v0_outer + float(1.f);\nv1_output = v0_outer;\n}\n");
    source.insert(source.find("v1 = uint(99u);"), "v12 = v5;\nv13 = v5;\nv14 = v5;\n");
    source.insert(source.find("v10 = v5;"),
        "if (v7) {\nv12 = v5;\nv5 = v12;\nv13 = v5;\n};\nv5 = v13;\nv14 = v14 + v5;\n"
        "function_mix(v15,v16);\nv5 = v16;\n");
    auto program = lower(source);
    check(program.has_value(), "conditional assignment rejected");
    const auto init = program->source.substr(program->source.find("void " + program->entries[0]));
    check(init.find("asuint(v12)") == string::npos, "branch-local temporary spilled");
    check(init.find("asuint(v13)") != string::npos && init.find("asuint(v14)") != string::npos,
          "branch merge or self-assignment lost a live value");
    check(init.find("asuint(v15)") != string::npos && init.find("asuint(v16)") == string::npos,
          "loop-carried reference confused with regenerated callable output");
}

void check_shadow_lifetime() {
    string source(kernel);
    source.insert(source.find("float v5"), "float v12 = {};\nfloat v13 = {};\n");
    source.insert(source.find("v1 = uint(99u);"), "v12 = float(1.f);\nv13 = float(2.f);\n");
    source.insert(source.find("v10 = v5;"), "v12 = v5;\nif (v7) {\nv13 = v5;\n};\n");
    source.insert(source.find("if (v10 <"), "v5 = v12 + v13;\n");
    auto program = lower(source);
    check(program.has_value(), "shadow-only lifetime rejected");
    auto &text = program->source;
    auto stage = [&](size_t i) {
        const auto start = text.find("void " + program->entries[i]);
        return text.substr(start, text.find("void " + program->entries[i + 1]) - start);
    };
    auto init = stage(0), front = stage(1), back = stage(3);
    check(init.find("asuint(v12)") == string::npos && init.find("asuint(v13)") != string::npos,
          "conditional write lost its previous value or shadow temporary spilled at initialization");
    check(front.find("v12=asfloat(") == string::npos && front.find("v13=asfloat(") != string::npos &&
          front.find("asuint(v12)") != string::npos && back.find("v12=asfloat(") != string::npos &&
          back.find("asuint(v12)") == string::npos, "incorrect shadow-only transfers");
    const auto save = front.find("storeAligned<16>(((uint4*)wfData)+1u*wfCount+wfPixel");
    check(save != string::npos && save > front.find("v11.inst_id=wfHit.x;") &&
          back.find("loadAligned<16>(((uint4*)wfData)+1u*wfCount+wfPixel") != string::npos,
          "shadow and closest hit lifetimes no longer share a column safely");
}

void check_reference_outputs() {
    string source(kernel);
    source.insert(source.find("[shader("),
        "void function_copy(__ref float v0_outer,\n__ref float v1_output){\n"
        "v1_output = v0_outer;\n}\n");
    source.insert(source.find("float v5"), "float v12 = {};\nfloat v13 = {};\nfloat v14 = {};\n");
    source.insert(source.find("v10 = v5;"),
        "if (v6.prim_id == uint(2u)) {\nfunction_copy(v5,v12);\n};\nv5 = v12;\n"
        "function_copy(v5,v13);\nv13 = v13 + float(1.f);\nv5 = v13;\n"
        "function_copy(v14,v14);\n");
    auto program = lower(source);
    check(program.has_value(), "hidden argument analysis rejected a supported call");
    auto init = program->source.substr(program->source.find("void " + program->entries[0]));
    check(init.find("asuint(v12)") != string::npos && init.find("asuint(v14)") != string::npos,
          "conditional output or aliased input lost its previous value");
    check(init.find("asuint(v13)") == string::npos, "unconditionally regenerated output spilled");
}

void check_tail() {
    auto program = lower("#define OC_SDF_SHORT_TAIL 1\n" + string(kernel));
    check(program.has_value(), "short-tail scheduling rejected");
    const auto &text = program->source;
    check(text.find("wfData[3u*wfCount+wfPixel]=wfPixel;") != string::npos &&
          text.find("wfOther>=wfLive && wfData[wfPixel]==0u") != string::npos &&
          text.find("if(wfSwap)wfData[3u*wfCount+wfOther]=wfPixel;") != string::npos,
          "short-tail exchange must be disjoint and preserve idle owners");
    const auto closest = text.find("void " + program->entries[4]);
    const auto defer = text.find("uint wfLive=wfQueue[0];", closest);
    check(defer != string::npos && defer < text.find("oc_trace_closest(", closest),
          "tail started after issuing an unnecessary closest ray");
    const auto finish = text.find("void " + program->entries[5]);
    const auto mapped = text.find("wfPixel=wfMapped;", finish);
    check(mapped != string::npos && mapped < text.find("oc_param<", finish) &&
          text.find("d_idx.xy=uint2(wfPixel%d_dim.x,wfPixel/d_dim.x+oc_group_base.y);", finish) != string::npos,
          "tail did not recover original stripe coordinates before resuming");
}

void check_cached_hit() {
    string source(kernel);
    source.insert(source.find("float v5"), "bool v30 = {};\n");
    source.insert(source.find("v3 = true;"),
                  "if (v1 == uint(0u)) {\nv30 = false;\n} else {\nv30 = true;\n};\n");
    check(lower(source).has_value(), "different variable or earlier branch confused with the cached-hit flag");
    source.insert(source.find("[shader("),
                  "void function_clear(__ref bool v0_outer){\nv0_outer = false;\n}\n");
    source.insert(source.find("v4.inst_id ="), "function_clear(v3);\n");
    check(!lower(source), "reference could suppress cached hit before the first query");
}

void reject(string_view original, string_view replacement) {
    string modified(kernel);
    auto pos = modified.find(original);
    check(pos != string::npos, "missing fixture edit");
    modified.replace(pos, original.size(), replacement);
    check(!lower(modified), replacement);
}
} // namespace

int main() {
    check_stages();
    check_lifetimes();
    check_shadow_lifetime();
    check_reference_outputs();
    check_tail();
    check_cached_hit();
    reject("v2.org_min.w = float(1.f);\n            continue;",
           "switch (v8) {\ncase 0:\ncontinue;\n};");
    reject("float v10 = {};", "half v10 = {};");
    reject("v3 = true;", "v3 = false;");
    reject("v3 = true;", "");
    reject("v3 = true;", "if (v1 == uint(0u)) {\nv3 = true;\n};");
    reject("v3 = true;", "if (v1 == uint(0u)) {\nv1 = uint(1u);\n} else {\nv3 = true;\n};");
    reject("v3 = true;", "v3 = true;\nv3 = true;");
    reject("v7 = false;", "v7 = false;\nfunction_unknown(v3);");
    reject("v7 = false;", "v7 = false;\nGroupMemoryBarrierWithGroupSync();");
    reject("v7 = false;", "v7 = false;\nreturn;");
    reject("v10 = v5;", "v10 += v5;");
    reject("v10 = v5;", "v10 = v5++;");
    reject("v10 = v5;", "v10 = float(WaveGetLaneIndex());");
    reject("v7 = false;", "v7 = false;\nv2.org_min.x = float(1.f);");
    reject("v10 = v5;", "v10 = v5;\nv7 = oc_trace_occlusion(acc20,v2);");
    reject("oc_trace_occlusion(acc20,v2)", "oc_trace_occlusion(acc21,v2)");
    reject("#define OC_WORKGROUP_X 32", "#define OC_WORKGROUP_X 64");
}
