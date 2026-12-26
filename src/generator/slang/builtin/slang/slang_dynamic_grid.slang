// SceneTable and Instance in software_dynamic.cpp. A static-only view has
// no instance records. A dynamic-only view has a null background pointer.
struct OCGridScene {
    uint64_t background, coarse;
    uint count, pad0, pad1, pad2;
};
struct OCGridInstance {
    uint64_t grid;
    uint instance, pad;
    float4 row0, row1, row2;
};
struct OCGridHeader {
    float3 origin; float cell;
    uint3 dims; uint triangles;
};

void oc_grid_bin(uint binId, uint* offsets, uint* refs, float4* mesh,
                 float3 O, float3 D, float tmin, uint instance,
                 inout TriangleHit hit, inout float closest) {
    uint end = offsets[binId + 1u];
    [loop] for (uint i = offsets[binId]; i < end; ++i) {
        uint id = refs[i];
        float3 a = mesh[3u * id].xyz;
        float3 ab = mesh[3u * id + 1u].xyz - a;
        float3 ac = mesh[3u * id + 2u].xyz - a;
        float3 p = cross(D, ac);
        float det = dot(ab, p);
        if (det == 0.f) continue;
        float3 s = O - a, q = cross(s, ab);
        float u = dot(s, p) / det, v = dot(D, q) / det, t = dot(ac, q) / det;
        if (u >= 0.f && v >= 0.f && u + v <= 1.f && t >= tmin && t <= closest) {
            // Stable shared-edge selection despite unordered GPU scatter.
            if (t == closest && (instance > hit.inst_id ||
                (instance == hit.inst_id && id >= hit.prim_id))) continue;
            closest = t;
            hit.inst_id = instance;
            hit.prim_id = id;
            hit.bary = float2(1.f - u - v, u);
        }
    }
}

void oc_grid_intersect(OCGridInstance object, Ray ray, inout TriangleHit hit, inout float closest) {
    OCGridHeader grid = *((OCGridHeader*)object.grid);
    float4 pos = float4(ray.org_min.xyz, 1.f);
    float3 O = float3(dot(object.row0, pos), dot(object.row1, pos), dot(object.row2, pos));
    // Never normalize here: the original t must survive nonuniform scaling.
    float3 dir = ray.dir_max.xyz;
    float3 D = float3(dot(object.row0.xyz, dir), dot(object.row1.xyz, dir), dot(object.row2.xyz, dir));
    bool3 parallel = D == 0.f;
    float3 inv = 1.f / select(parallel, float3(1.f), D);
    float3 lower = grid.origin, upper = lower + float3(grid.dims) * grid.cell;
    if (any(parallel & ((O < lower) | (O > upper)))) return;
    float3 a = (lower - O) * inv, b = (upper - O) * inv;
    float3 lo = select(parallel, ray.org_min.www, min(a, b));
    float3 hi = select(parallel, closest.xxx, max(a, b));
    float entry = max(ray.org_min.w, max(lo.x, max(lo.y, lo.z)));
    float leave = min(closest, min(hi.x, min(hi.y, hi.z)));
    if (entry > leave) return;
    uint* words = (uint*)object.grid;
    uint* offsets = words + 16;
    uint* refs = words + words[15];
    float4* mesh = (float4*)(words + grid.triangles);
    oc_grid_bin(grid.dims.x * grid.dims.y * grid.dims.z, offsets, refs, mesh,
                O, D, ray.org_min.w, object.instance, hit, closest);

    int3 step = select(D < 0.f, int3(-1), int3(1));
    int3 cell = int3(clamp((O + D * entry - lower) / grid.cell, 0.f, float3(grid.dims - 1u)));
    float3 edge = lower + float3(cell + max(step, int3(0))) * grid.cell;
    float3 next = select(parallel, float3(3.402823466e38f), (edge - O) * inv);
    float3 delta = abs(inv) * grid.cell;
    uint limit = grid.dims.x + grid.dims.y + grid.dims.z;
    [loop] for (uint k = 0; k < limit; ++k) {
        uint binId = uint(cell.x) + grid.dims.x * (uint(cell.y) + grid.dims.y * uint(cell.z));
        oc_grid_bin(binId, offsets, refs, mesh, O, D, ray.org_min.w, object.instance, hit, closest);
        // An object referenced by the current cell may hit beyond it.
        uint axis = next.x <= next.y && next.x <= next.z ? 0u : next.y <= next.z ? 1u : 2u;
        if (min(leave, closest) < next[axis]) break;
        cell[axis] += step[axis];
        if (uint(cell[axis]) >= grid.dims[axis]) break;
        next[axis] += delta[axis];
    }
}

uint oc_grid_candidates(uint* block, Ray ray, float closest) {
    float3 lower = ((float3*)block)[0];
    float3 upper = ((float3*)(block + 4))[0];
    float3 invCell = ((float3*)(block + 8))[0];
    float3 O = ray.org_min.xyz, D = ray.dir_max.xyz;
    bool3 parallel = D == 0.f;
    if (any(parallel & ((O < lower) | (O > upper)))) return 0u;
    float3 inv = 1.f / select(parallel, float3(1.f), D);
    float3 a = (lower - O) * inv, b = (upper - O) * inv;
    float3 lo = select(parallel, ray.org_min.www, min(a,b));
    float3 hi = select(parallel, closest.xxx, max(a,b));
    float entry = max(ray.org_min.w, max(lo.x, max(lo.y, lo.z)));
    float leave = min(closest, min(hi.x, min(hi.y, hi.z)));
    if (entry > leave) return 0u;
    float3 start = (O - lower + entry * D) * invCell;
    float3 end = (O - lower + leave * D) * invCell;
    // A distant ray may lose several slabs when reconstructing a small
    // group's endpoints. Widen the candidate interval by its rounding error.
    float3 error = .001f + 5.e-7f * (abs(O - lower) + max(abs(entry), abs(leave)) * abs(D)) * invCell;
    uint3 first = uint3(clamp(min(start, end) - error, 0.f, 31.f));
    uint3 last = uint3(clamp(max(start, end) + error, 0.f, 31.f));
    return block[16 + last.x] & block[48 + last.y] & block[80 + last.z] &
           block[112 + first.x] & block[144 + first.y] & block[176 + first.z];
}

TriangleHit oc_trace_closest_with_distance(uint64_t handle, Ray ray, out float distance) {
    distance = 0.f;
    if (handle == 0 || ray.org_min.w > ray.dir_max.w || !any(ray.dir_max.xyz != 0.f))
        return oc_trace_miss();
    OCGridScene scene = *((OCGridScene*)handle);
    TriangleHit hit = oc_trace_miss();
    if (scene.background != 0) hit = oc_static_trace(scene.background, ray, distance);
    if (scene.count != 0u) {
        OCGridInstance* instances = (OCGridInstance*)(handle + 32u);
        float closest = hit.inst_id == 0xffffffffu ? ray.dir_max.w : distance;
        [loop] for (uint group = 0u; group < scene.count; group += 32u) {
            uint mask;
            if (scene.coarse != 0)
                mask = oc_grid_candidates((uint*)scene.coarse + (group / 32u) * 208u, ray, closest);
            else
                mask = (1u << scene.count) - 1u;
            [loop] while (mask != 0u) {
                uint i = group + firstbitlow(mask);
                mask &= mask - 1u;
                oc_grid_intersect(instances[i], ray, hit, closest);
            }
        }
        if (hit.inst_id != 0xffffffffu) distance = closest;
    }
    return hit;
}

TriangleHit oc_trace_closest(uint64_t handle, Ray ray) {
    float distance;
    return oc_trace_closest_with_distance(handle, ray, distance);
}

bool oc_trace_occlusion(uint64_t handle, Ray ray) {
    return oc_trace_closest(handle, ray).inst_id != 0xffffffffu;
}
