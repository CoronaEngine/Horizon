#include "generator/slang/sdf_wavefront_di.h"
#include <array>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

namespace {
using ocarina::sdf_wavefront::lower_di;
using std::string;
using std::string_view;

void check(bool ok, string_view message) {
    if (!ok) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

// Three independently predicated queries. v14 and v16 must survive the
// two paired queries untouched. v15 has a conditional update between them.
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
    uint3 input1 = uint3(oc_param<uint >(16u), oc_param<uint >(20u), oc_param<uint >(24u));
    uint64_t acc90 = oc_param<uint64_t >(32u);
    bool v1 = {};
    bool v2 = {};
    uint v3 = {};
    v1 = d_idx.x > 0u;
    v2 = d_idx.y > 0u;
    v3 = d_idx.x;
    if (v1) {
        bool v4 = {};
        uint v5 = {};
        v4 = v3 > 2u;
        v5 = d_idx.y;
        if (v4) {
            bool v6 = {};
            bool v7 = {};
            v6 = v5 > 0u;
            v7 = true;
            if (v6) {
                Ray v8 = {{}, {}};
                bool v9 = {};
                bool v10 = {};
                v8.org_min.x = float(v3);
                v9 = oc_trace_occlusion(acc90,v8);
                v10 = !(v9);
                v7 = v10;
            };
            v5 = uint(v7);
        };
        if (v2) {
            vector<float16_t, 2> v11 = {};
            bool v12 = {};
            bool v13 = {};
            float v14 = {};
            float v15 = {};
            structure_a87718622ecf6cdf v16 = {{}, {}, {}, {}, {}};
            v12 = v5 > 0u;
            v13 = v3 > 4u;
            v14 = float(v5);
            v15 = float(v3);
            function_seed(v16);
            if (v12) {
                bool v20 = {};
                bool v21 = {};
                v20 = v15 > 1.f;
                v21 = false;
                if (v20) {
                    Ray v22 = {{}, {}};
                    bool v23 = {};
                    bool v24 = {};
                    v22.dir_max.x = v15;
                    v23 = oc_trace_occlusion(acc90,v22);
                    v24 = !(v23);
                    v21 = v24;
                };
                if (v21) {
                    v15 = v15 + 1.f;
                };
            };
            if (v13) {
                bool v30 = {};
                bool v31 = {};
                v30 = v15 > 2.f;
                v31 = true;
                if (v30) {
                    Ray v32 = {{}, {}};
                    bool v33 = {};
                    bool v34 = {};
                    v32.org_min.y = v15;
                    v33 = oc_trace_occlusion(acc90,v32);
                    v34 = !(v33);
                    v31 = v34;
                };
                v5 = v5 + uint(v31);
            };
            function_merge(v5,v14,v15,v16);
        };
        v3 = v5;
    };
    oc_storage_store_1(d_idx.x, v3);
}
)slang";

void check_stages() {
    auto program = lower_di(string(kernel));
    check(program && program->entries.size() == 7, "eligible DI kernel rejected");
    string_view source = program->source;
    auto has = [](string_view s, string_view key) { return s.find(key) != string_view::npos; };
    check(has(source, kernel.substr(kernel.find("[shader("))), "original entry changed");
    std::array<string_view, 7> stages;
    for (size_t i = stages.size(); i-- > 0;) {
        auto start = source.find("void " + program->entries[i] + "(");
        check(start != string_view::npos, "missing or reordered entry");
        stages[i] = source.substr(start);
        source = source.substr(0, start);
    }
    const auto &[init, front, shadow0, body, shadow1, pair, finish] = stages;
    check(has(init, "wfQueue[0]=0u") && has(front, "wfQueue[1]=0u") &&
          has(body, "wfQueue[0]=0u") && !has(pair, "]=0u;"), "incorrect counter reset");
    for (auto s : {front, body, pair}) {
        check(!has(s, "oc_trace_") && !has(s, "return;") && !has(s, "oc_storage_store_") &&
              has(s, "if(all(d_idx<d_dim))") && has(s, "}\nGroupMemoryBarrierWithGroupSync();") &&
              has(s, "WavePrefixCountBits(wfIssued)"), "producer diverges before queue reservation");
    }
    for (auto s : {shadow0, shadow1}) {
        check(!has(s, "d_idx >= d_dim") && has(s, "uint wfPixel=oc_dispatch_thread_id.x;") &&
              has(s, "wfPixel=wfData[wfCount+wfPixel]") && has(s, "oc_trace_occlusion(acc90,wfRay)"),
              "indirect query lost its owner or used the pixel bounds");
    }
    check(has(shadow0, "wfPixel>=wfQueue[0]") && has(shadow1, "wfPixel>=wfQueue[1]") &&
          has(front, "wfPending=v8;") && has(body, "wfPending=v22;") && has(pair, "wfPending=v32;"),
          "wrong queue or ray");
    check(has(front, "uint(v7)") && has(body, "v7=(wfCol.") && has(body, "if (v6) {") &&
          has(body, "v9=(wfData[wfPixel]!=0u);") && has(pair, "v23=(wfData[wfPixel]!=0u);") &&
          has(finish, "v33=(wfData[wfPixel]!=0u);"), "skipped or resumed query result lost");
    check(has(body, "asuint(v14)") && has(body, "asuint(v16.m4)") && !has(pair, "asuint(v14)") &&
          !has(pair, "v16.m4=") && has(finish, "v16.m4=asfloat(") && has(finish, "v14=asfloat("),
          "unchanged fields missing or redundantly copied in the pair");
    check(has(pair, "v15=asfloat(") && has(pair, "asuint(v15)") && has(finish, "v15=asfloat(") &&
          has(finish, "function_merge(") && has(finish, "oc_storage_store_1("),
          "conditional assignment or output lost");
}

void replace_once(string &source, string_view from, string_view to) {
    auto pos = source.find(from);
    check(pos != string::npos, "missing paired fixture edit");
    source.replace(pos, from.size(), to);
}

// The two sibling candidates have distinct weights. Either, both or
// neither may request a shadow ray, including within the same subgroup.
string independent_kernel() {
    string source(kernel);
    replace_once(source, "bool v21 = {};", "bool v21 = {};\nfloat v25 = {};\nfloat v26 = {};");
    replace_once(source, "bool v31 = {};", "bool v31 = {};\nfloat v35 = {};\nfloat v36 = {};");
    replace_once(source, "if (v21) {\n                    v15 = v15 + 1.f;\n                };",
                 "v25 = float(0.f);\nv26 = select(v21,v14,v25);\nv14 = v26;");
    replace_once(source, "v5 = v5 + uint(v31);",
                 "v35 = float(0.f);\nv36 = select(v31,v15,v35);\nv15 = v36;");
    return source;
}

void check_paired_queries() {
    auto source = independent_kernel();
    auto program = lower_di(source);
    check(program && program->entries.size() == 6 && program->entries[0].starts_with("oc_sdf_di_v3_init_"),
          "independent shadow queries were not paired");
    auto &text = program->source;
    check(text.find(source.substr(source.find("[shader("))) != string::npos, "direct paired fallback changed");
    std::array<string_view, 6> stages;
    string_view rest = text;
    for (size_t i = stages.size(); i-- > 0;) {
        auto start = rest.find("void " + program->entries[i] + "(");
        check(start != string_view::npos, "missing paired stage");
        stages[i] = rest.substr(start);
        rest = rest.substr(0, start);
    }
    const auto &[init, front, first, body, both, finish] = stages;
    auto has = [](string_view s, string_view needle) { return s.find(needle) != string_view::npos; };
    check(has(init, "wfQueue[0]=0u") && has(front, "wfQueue[1]=0u") &&
          has(first, "wfPixel>=wfQueue[0]") && has(both, "wfPixel>=wfQueue[1]"),
          "paired dispatch counters crossed");
    check(has(body, "wfOther=true; wfEarlier=v22; v23=false;") &&
          has(body, "wfIssued=true; wfPending=v32;") && has(body, "v26 = select(v21,v14,v25);") &&
          has(body, "wfData[wfPixel]=0u;\n}\n\nGroupMemoryBarrierWithGroupSync();") &&
          body.find("v9=(wfData[wfPixel]!=0u);") < body.find("wfData[wfPixel]=0u;"),
          "skipped query lost its original select or reused the first result");
    check(has(body, "InterlockedAdd(wfQueue[1],wfA+wfB,wfBase)") &&
          has(body, "InterlockedMax(wfQueue[5],(wfBase+wfA+wfB+31u)>>5u)") &&
          has(body, "if(wfOther){\n    uint i=wfBase+wfOffsetA;") &&
          has(body, "if(wfIssued){\n    uint i=wfBase+wfA+wfOffsetB;") &&
          has(body, "wfData[2u*wfCount+i]=wfPixel;") && has(body, "wfData[2u*wfCount+i]=wfCount+wfPixel;"),
          "two active candidates must reserve different queue and result slots");
    check(has(both, "wfPixel=wfData[2u*wfCount+wfPixel];") &&
          has(both, "wfData[wfPixel]=uint(oc_trace_occlusion(acc90,wfRay))") &&
          has(finish, "v33=(wfData[wfCount+wfPixel]!=0u);") &&
          has(finish, "v15 = v36;\n};\nif(wfData[wfPixel]!=0u) v14=float(0.f);\nfunction_merge("),
          "wrong shadow owner or deferred weight applied outside the common scope");
    // With two rays per pixel the payload ends at vector column 5N. Even
    // the first continuation must be out of range of later workgroups.
    const auto stride = std::stoul(program->entries[0].substr(string_view("oc_sdf_di_v3_init_").size()));
    constexpr string_view column = "((uint4*)wfData)+";
    for (auto stage : {front, body, finish}) {
        auto pos = stage.find(column);
        check(pos != string_view::npos, "paired continuation missing");
        while (pos != string_view::npos) {
            pos += column.size();
            const auto slot = std::stoul(string(stage.substr(pos, 6)));
            check(slot >= 5 && (slot + 1) * 16 <= stride, "state overlaps the paired queue or exceeds stride");
            pos = stage.find(column, pos);
        }
    }
    auto serial = [&](string_view from, string_view to) {
        auto changed = source;
        replace_once(changed, from, to);
        auto fallback = lower_di(changed);
        check(fallback && fallback->entries.size() == 7 &&
              fallback->entries[0].starts_with("oc_sdf_di_v2_init_"), "unsafe pairing did not select v2");
    };
    serial("#define OC_SOFTWARE_TRACE 1", "#define OC_SOFTWARE_TRACE 1\n#define OC_SDF_DI_SERIAL 1");
    serial("v30 = v15 > 2.f;", "v30 = v14 > 2.f;");
    serial("v32.org_min.y = v15;", "v32.org_min.y = v14;");
    serial("v30 = v15 > 2.f;", "v30 = v15 > 2.f;\nv14 = v15;");
    serial("v30 = v15 > 2.f;", "v30 = v15 > 2.f;\nfunction_modify(v14);");
    serial("v25 = float(0.f);", "v25 = float(0xf);");
    serial("v35 = float(0.f);\nv36 = select(v31,v15,v35);\nv15 = v36;",
           "if (v31) {\nv36 = v15;\nv15 = v36;\n};");
    for (string_view guard : {"v12", "v20"}) {
        auto repeated = source;
        replace_once(repeated, "if (" + string(guard) + ") {", "while (" + string(guard) + ") {");
        check(!lower_di(repeated), "repeated first sibling was folded into one query");
    }
}

void reject(string_view original, string_view replacement) {
    string modified(kernel);
    auto pos = modified.find(original);
    check(pos != string::npos, "missing fixture edit");
    modified.replace(pos, original.size(), replacement);
    check(!lower_di(modified), replacement);
}
} // namespace

int main() {
    check_stages();
    check_paired_queries();
    string copy(kernel);
    copy.insert(copy.find("bool v1 = {};"), "uint v77 = oc_param<uint >(44u);\nuint v78 = {};\n");
    copy.insert(copy.find("v1 = d_idx.x"), "v78 = v77;\nv77 = v78;\n");
    check(lower_di(copy).has_value(), "lossless captured-index round trip rejected");
    copy.replace(copy.find("v77 = v78;"), 10, "v77 = v3;");
    check(!lower_di(copy), "mutated parameter replayed");
    reject("v15 = v15 + 1.f;", "v15 += 1.f;");
    reject("v15 = v15 + 1.f;", "++v15;");
    reject("v15 = v15 + 1.f;", "oc_bump(v15);");
    reject("v15 = v15 + 1.f;", "oc_bindless_array_buffer_write<uint>(b, i, v15);");
    reject("v15 = v15 + 1.f;", "v15 = float(WaveGetLaneIndex());");
    reject("v7 = true;", "v7 = true;\nv4 ^= true;");
    reject("v7 = true;", "v7 = true;\ninput1.x = 42u;");
    reject("v7 = true;", "v7 = true;\nacc90 = uint64_t(1u);");
    reject("[shader(\"compute\")]", "void function_new(){ oc_storage_store_1(0u,1u); }\n[shader(\"compute\")]");
    reject("v7 = true;", "v7 = true;\nfor (;(v3 < uint(4u)); v3 += uint(1u)){\n};");
    reject("if (v6) {", "while (v6) {");
    reject("v7 = true;", "v7 = true;\nv4 = false;");
    reject("v7 = true;", "v7 = true;\nfunction_mutate(v4);");
    reject("v7 = true;", "v7 = true;\nreturn;");
    reject("v7 = true;", "v7 = true;\noc_storage_store_1(d_idx.x, v3);");
    reject("float v14 = {};", "half v14 = {};");
    reject("oc_trace_occlusion(acc90,v32)", "oc_trace_occlusion(acc91,v32)");
    reject("v24 = !(v23);", "v24 = v23;");
    reject("v23 = oc_trace_occlusion(acc90,v22);", "v23 = false;");
    reject("#define OC_WORKGROUP_X 32", "#define OC_WORKGROUP_X 64");
}
