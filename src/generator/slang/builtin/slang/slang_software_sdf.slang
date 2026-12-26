// Per-mesh distance field and sparse surface records from software_sdf.inl.
// Access the signed R8 data as words so no 8-bit storage feature is needed.
uint oc_sdf_index(uint3 p, uint3 dims) {
    return p.x + dims.x * (p.y + dims.y * p.z);
}

float oc_sdf_read(uint* field, uint i) {
    uint bits = field[i >> 2] >> (8 * (i & 3u));
    return float(int(bits << 24) >> 24) * (1.f / 16.f);
}

float oc_sdf_filter(uint* field, uint3 dims, float3 pos) {
    // Grid coordinates start on the lower face, samples are at cell centers.
    float3 p = clamp(pos - .5f, 0.f, float3(dims - 1u));
    uint3 corner = min(uint3(p), dims - 2u);
    float3 f = p - float3(corner);
    uint i = oc_sdf_index(corner, dims);
    uint j = i + dims.x * dims.y;
    float4 a = float4(oc_sdf_read(field, i), oc_sdf_read(field, i + dims.x),
                      oc_sdf_read(field, j), oc_sdf_read(field, j + dims.x));
    float4 b = float4(oc_sdf_read(field, i + 1u), oc_sdf_read(field, i + dims.x + 1u),
                      oc_sdf_read(field, j + 1u), oc_sdf_read(field, j + dims.x + 1u));
    float4 x = lerp(a, b, f.x);
    float2 y = lerp(x.xz, x.yw, f.y);
    return lerp(y.x, y.y, f.z);
}

bool oc_sdf_surface(uint64_t handle, uint3 dims, uint3 p, out uint prim, out float2 bary) {
    prim = 0xffffffffu;
    bary = float2(0.f);
    uint* header = (uint*)handle;
    uint* bricks = (uint*)(handle + header[8]);
    uint brick = 3u * oc_sdf_index(p >> 2, dims >> 2);
    uint slot = (p.x & 3u) + 4u * (p.y & 3u) + 16u * (p.z & 3u);
    uint bit = 1u << (slot & 31u);
    uint mask = bricks[brick + (slot >> 5)];
    if ((mask & bit) == 0u) return false;
    uint rank = countbits(mask & (bit - 1u));
    if (slot >= 32u) rank += countbits(bricks[brick]);
    uint2 surface = ((uint2*)(handle + header[9]))[bricks[brick + 2u] + rank];
    prim = surface.x;
    bary = float2(surface.y & 65535u, surface.y >> 16) * (1.f / 65535.f);
    return true;
}

bool oc_sdf_trace(uint64_t handle, float3 O, float3 D, float tmin, float tmax,
                  out float distance, out uint prim, out float2 bary) {
    distance = 0.f;
    prim = 0xffffffffu;
    bary = float2(0.f);
    uint4* header = (uint4*)handle;
    float4 grid = asfloat(header[0]);
    uint3 dims = header[1].xyz;
    uint* field = (uint*)(handle + header[1].w);
    float3 upper = grid.xyz + float3(dims) * grid.w;
    float entry = -3.402823466e38f, exitT = tmax;
    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        if (D[axis] == 0.f) {
            if (O[axis] < grid[axis] || O[axis] > upper[axis]) return false;
        } else {
            float a = (grid[axis] - O[axis]) / D[axis];
            float b = (upper[axis] - O[axis]) / D[axis];
            entry = max(entry, min(a, b));
            exitT = min(exitT, max(a, b));
        }
    }
    float speed2 = dot(D, D);
    if (max(entry, tmin) > exitT || !(speed2 > 0.f)) return false;

    // March in cell units, converting back to the original affine ray's t
    // only at a candidate hit. Anchor the half-cell lattice to the *box*,
    // not tmin, so an alpha retry does not move a previously rejected root.
    float invSpeed = rsqrt(speed2);
    float dt = grid.w * invSpeed;
    float3 dir = D * invSpeed;
    float3 start = (O - grid.xyz + D * entry) / grid.w;
    float s = max(0.f, floor((tmin - entry) * 2.f / dt) * .5f - 1.f);
    float stop = (exitT - entry) / dt + 1.f;
    float older = 0.f, prev = 0.f;
    uint history = 0u;
    // A 260^3 grid has a diagonal under 451 cells. Also bound the loop for
    // pathological transforms for which the cell size is below float precision.
    [loop] for (uint iter = 0; iter < 912u && s <= stop; ++iter) {
        float3 pos = start + dir * s;
        uint3 p = uint3(clamp(pos, 0.f, float3(dims - 1u)));
        float coarse = abs(oc_sdf_read(field, oc_sdf_index(p, dims)));
        if (coarse >= 1.5f) {
            // Half the cell diagonal bounds the center sampling error. Leave
            // another half-cell to recover the sample before a zero crossing.
            s += max(.5f, .5f * floor(2.f * (coarse - 1.367f)));
            history = 0u;
            continue;
        }

        float d = oc_sdf_filter(field, dims, pos);
        float candidate = -1.f;
        if (history > 0u && (prev < 0.f) != (d < 0.f)) {
            candidate = s - .5f + .5f * (prev / (prev - d));
        } else if (history > 1u && (older < 0.f) == (prev < 0.f)) {
            // A shell thinner than one voxel may have no negative samples.
            // Accept a nearby local minimum of |SDF| in that case.
            float a = abs(older), b = abs(prev), c = abs(d);
            if (b <= .5f && b < a && b <= c)
                candidate = s - .5f + .25f * (a - c) / (a - 2.f * b + c);
        }
        if (candidate >= 0.f) {
            float t = entry + candidate * dt;
            // A ray launched from the real triangle can begin inside its
            // voxelized shell. Suppress roots within half a marching step
            // of the origin. Keep this bias independent of alpha retries.
            if (t >= tmin && t <= tmax && abs(t) >= .25f * dt) {
                float3 hit = start + dir * candidate;
                uint3 cell = uint3(clamp(hit, 0.f, float3(dims - 1u)));
                if (oc_sdf_surface(handle, dims, cell, prim, bary)) {
                    distance = t;
                    return true;
                }
            }
        }
        older = prev;
        prev = d;
        ++history;
        s += .5f;
    }
    return false;
}

// The same preorder index as the clipmap builder, with an instance ID in
// each leaf. Meshes only store a distance field and sparse surface records.
struct OCSdfScene { uint64_t nodes, instances, meshes; };
struct OCSdfInstance {
    uint64_t mesh, padding;
    float4 row0, row1, row2;
};
struct OCSdfNode {
    float3 lo; uint escape;
    float3 hi; uint instance;
};

TriangleHit oc_sdf_scene(uint64_t handle, Ray ray, bool anyHit, out float distance) {
    TriangleHit result = oc_trace_miss();
    distance = 0.f;
    if (handle == 0 || ray.org_min.w > ray.dir_max.w) return result;
    OCSdfScene scene = *((OCSdfScene*)handle);
    OCSdfNode* nodes = (OCSdfNode*)scene.nodes;
    OCSdfInstance* instances = (OCSdfInstance*)scene.instances;
    uint64_t* meshes = (uint64_t*)scene.meshes;
    float3 origin = ray.org_min.xyz, direction = ray.dir_max.xyz;
    bool3 parallel = direction == 0.f;
    float3 invDir = 1.f / select(parallel, float3(1.f), direction);
    float closest = ray.dir_max.w;
    uint index = 0u, count = nodes[0].escape;
    [loop] while (index < count) {
        OCSdfNode node = nodes[index];
        float3 a = (node.lo - origin) * invDir, b = (node.hi - origin) * invDir;
        float3 lo = select(parallel, ray.org_min.www, min(a, b));
        float3 hi = select(parallel, closest.xxx, max(a, b));
        float nearT = max(ray.org_min.w, max(lo.x, max(lo.y, lo.z)));
        float farT = min(closest, min(hi.x, min(hi.y, hi.z)));
        if (nearT > farT || any(parallel & ((origin < node.lo) | (origin > node.hi)))) {
            index = node.escape;
            continue;
        }
        ++index;
        if (node.instance == 0xffffffffu) continue;
        OCSdfInstance inst = instances[node.instance];
        float4 p = float4(origin, 1.f);
        float3 O = float3(dot(inst.row0, p), dot(inst.row1, p), dot(inst.row2, p));
        // Preserve t across the affine transform, including nonuniform scale.
        float3 D = float3(dot(inst.row0.xyz, direction), dot(inst.row1.xyz, direction),
                          dot(inst.row2.xyz, direction));
        float t;
        uint primitive;
        float2 bary;
        if (!oc_sdf_trace(meshes[uint(inst.mesh)], O, D, ray.org_min.w, closest, t, primitive, bary))
            continue;
        distance = closest = t;
        result.inst_id = node.instance;
        result.prim_id = primitive;
        result.bary = bary;
        if (anyHit) break;
    }
    return result;
}

TriangleHit oc_trace_closest_with_distance(uint64_t handle, Ray ray, out float distance) {
    return oc_sdf_scene(handle, ray, false, distance);
}

TriangleHit oc_trace_closest(uint64_t handle, Ray ray) {
    float distance;
    return oc_sdf_scene(handle, ray, false, distance);
}

bool oc_trace_occlusion(uint64_t handle, Ray ray) {
    float distance;
    return oc_sdf_scene(handle, ray, true, distance).inst_id != 0xffffffffu;
}
