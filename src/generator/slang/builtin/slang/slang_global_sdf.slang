// Three consecutive 64-byte records, finest first. The minimum is the
// logical volume's lower face. Physical texel zero moves around the ring.
struct OCClipLevel {
    float4 grid; // world minimum, cell size
    uint4 field; // resolution, R8_UNORM image, exterior enabled, reserved
    uint4 ring;  // physical location of logical cell (0,0,0), reserved
    uint64_t pages;
    uint64_t surfaces;
};

float2 oc_clip_interval(OCClipLevel level, float3 origin, float3 invDir, bool3 parallel, float2 limits) {
    // Keep two cells beyond the active box for interpolation and the two
    // half-cell steps used to detect a local minimum at a level transition.
    float3 lo = level.grid.xyz + 2.f * level.grid.w;
    float3 hi = level.grid.xyz + (float(level.field.x) - 2.f) * level.grid.w;
    float3 a = (lo - origin) * invDir, b = (hi - origin) * invDir;
    // Parallel axes either preserve the parent interval or collapse it.
    float3 nearT = select(parallel, select(origin >= lo, limits.xxx, limits.yyy), min(a, b));
    float3 farT = select(parallel, select(origin <= hi, limits.yyy, limits.xxx), max(a, b));
    float2 range = float2(max(limits.x, max(nearT.x, max(nearT.y, nearT.z))),
                          min(limits.y, min(farT.x, min(farT.y, farT.z))));
    return range.x < range.y ? range : limits.yy;
}

TriangleHit oc_clip_surface(OCClipLevel level, float3 position) {
    // The repeat sampler and this lookup must wrap at the same texel.
    uint n = level.field.x;
    uint3 cell = uint3(clamp(position, 0.f, float(n - 1u))) + level.ring.xyz;
    cell = min(cell, cell - n); // unsigned, 0 <= cell < 2*n
    uint3 brick = cell >> 2;
    uint side = n >> 2;
    uint index = brick.x + side * (brick.y + side * brick.z);
    uint page = ((uint*)level.pages)[index];
    if (page == 0xffffffffu) return oc_trace_miss();
    uint slot = (cell.x & 3u) + 4u * (cell.y & 3u) + 16u * (cell.z & 3u);
    uint* record = ((uint*)level.surfaces) + 3u * (64u * page + slot);
    TriangleHit hit;
    hit.inst_id = record[0];
    hit.prim_id = record[1];
    hit.bary = float2(record[2] & 65535u, record[2] >> 16) * (1.f / 65535.f);
    return hit;
}

TriangleHit oc_clip_march(OCClipLevel level, Ray ray, float invSpeed, float2 interval,
                          bool last, out float distance) {
    distance = 0.f;
    float tmin = max(ray.org_min.w, interval.x);
    float tmax = min(ray.dir_max.w, interval.y);
    float dt = level.grid.w * invSpeed;
    float3 dir = ray.dir_max.xyz * invSpeed;
    // Anchor the half-cell lattice independently of tmin. An alpha retry
    // advances tmin by one ULP and must not rediscover a shifted root.
    float anchor = clamp(0.f, interval.x, interval.y);
    float3 origin = (ray.org_min.xyz - level.grid.xyz + ray.dir_max.xyz * anchor) / level.grid.w;
    float s = .5f * floor((tmin - anchor) * 2.f / dt) - 1.f;
    float stop = (tmax - anchor) / dt + 1.f;
    float invN = 1.f / float(level.field.x);
    float older = 0.f, prev = 0.f;
    uint history = 0u;
    // Even a full diagonal uses fewer than four half-steps per grid cell.
    [loop] for (uint step = 0u; step < 4u * level.field.x && s <= stop; ++step) {
        float3 uvw = (origin + float3(level.ring.xyz) + dir * s) * invN;
        float sample = g_bindless_tex3d[NonUniformResourceIndex(level.field.y)].SampleLevel(uvw, 0).x;
        float d = (sample * 255.f - 128.f) * (1.f / 16.f);
        if (abs(d) >= 1.875f) {
            s += max(.5f, .5f * floor(2.f * (abs(d) - 1.375f)));
            history = 0u;
            continue;
        }
        float candidate = 0.f;
        bool found = false;
        if (history > 0u && (prev < 0.f) != (d < 0.f)) {
            candidate = s - .5f + .5f * (prev / (prev - d));
            found = true;
        } else if (history > 1u && (older < 0.f) == (prev < 0.f)) {
            // Thin surfaces may have no sample on the negative side.
            float a = abs(older), b = abs(prev), c = abs(d);
            if (b <= .5f && b < a && b <= c) {
                candidate = s - .5f + .25f * (a - c) / (a - 2.f * b + c);
                found = true;
            }
        }
        if (found) {
            float t = anchor + candidate * dt;
            // Reject roots on the launch surface. Internal cuts belong to
            // the next interval, including on subsequent alpha retries.
            if (abs(t) >= .25f * dt && t >= tmin && t <= tmax && (last || t < interval.y)) {
                TriangleHit hit = oc_clip_surface(level, origin + dir * candidate);
                if (hit.inst_id != 0xffffffffu) {
                    distance = t;
                    return hit;
                }
            }
        }
        older = prev;
        prev = d;
        ++history;
        s += .5f;
    }
    return oc_trace_miss();
}

// The static world's uniform bins also cover rays entering the view from
// outside the outermost clip level. Giant faces are stored once, separately.
struct OCClipGrid {
    float3 lo; float cell;
    float3 hi; float invCell;
    uint3 dims; uint giants;
    uint triangles, references, pad0, pad1;
};
struct OCClipTriangle {
    float3 a; uint instance;
    float3 b; uint primitive;
    float3 c; uint pad;
};

void oc_clip_intersect(OCClipTriangle tri, Ray ray, float2 covered, float start, inout float stop,
                       inout TriangleHit best, inout float distance) {
    float3 e1 = tri.b - tri.a, e2 = tri.c - tri.a;
    float3 p = cross(ray.dir_max.xyz, e2), r = ray.org_min.xyz - tri.a;
    float det = dot(e1, p);
    if (det == 0.f) return;
    float3 q = cross(r, e1);
    float u = dot(r, p) / det, v = dot(ray.dir_max.xyz, q) / det;
    float t = dot(e2, q) / det;
    if (u >= 0.f && v >= 0.f && u + v <= 1.f && t >= start && t <= stop &&
        (t < covered.x || t > covered.y)) {
        best.inst_id = tri.instance;
        best.prim_id = tri.primitive;
        best.bary = float2(1.f - u - v, u);
        distance = stop = t;
    }
}

TriangleHit oc_clip_exterior(uint64_t handle, Ray ray, float3 invDir, bool3 parallel,
                             float2 covered, TriangleHit best, inout float distance) {
    uint64_t* exterior = (uint64_t*)(handle + 192u);
    OCClipGrid grid = *((OCClipGrid*)exterior[0]);
    OCClipTriangle* triangles = (OCClipTriangle*)exterior[1];
    uint* offsets = (uint*)(exterior[0] + 64u);
    uint* ids = offsets + (grid.dims.x * grid.dims.y * grid.dims.z + 1u);
    float start = ray.org_min.w, stop = ray.dir_max.w;
    if (best.inst_id != 0xffffffffu) stop = min(stop, covered.x);
    if (start >= covered.x) start = max(start, covered.y);
    [loop] for (uint i = 0; i < grid.giants; ++i)
        oc_clip_intersect(triangles[ids[grid.references + i]], ray, covered, start, stop, best, distance);
    if (grid.references == 0u) return best;

    // Clip before DDA. Parallel axes stay in their initial cell. The tiny
    // padding handles planar bounds and edge rays on the outermost faces.
    float3 origin = ray.org_min.xyz, direction = ray.dir_max.xyz;
    float3 lower = grid.lo - .00025f * grid.cell, upper = grid.hi + .00025f * grid.cell;
    if (any(parallel & ((origin < lower) | (origin > upper)))) return best;
    float3 a = (lower - origin) * invDir, b = (upper - origin) * invDir;
    float3 lo = select(parallel, start.xxx, min(a, b));
    float3 hi = select(parallel, stop.xxx, max(a, b));
    float enter = max(start, max(lo.x, max(lo.y, lo.z)));
    float leave = min(stop, min(hi.x, min(hi.y, hi.z)));
    if (enter > leave || (enter >= covered.x && leave <= covered.y)) return best;

    float3 at = ((origin - grid.lo) + direction * enter) * grid.invCell;
    int3 cell = int3(clamp(at, 0.f, float3(grid.dims - 1u)));
    int3 stride = select(direction > 0.f, int3(1), int3(-1));
    float3 face = float3(cell + max(stride, int3(0)));
    float3 nextT = select(parallel, float3(3.402823466e38f),
                          ((grid.lo - origin) + face * grid.cell) * invDir);
    float3 deltaT = abs(invDir) * grid.cell;
    uint limit = grid.dims.x + grid.dims.y + grid.dims.z;
    [loop] for (uint k = 0; k < limit; ++k) {
        uint3 c = uint3(cell);
        uint binIndex = c.x + grid.dims.x * (c.y + grid.dims.y * c.z);
        uint end = offsets[binIndex + 1u];
        [loop] for (uint i = offsets[binIndex]; i < end; ++i)
            oc_clip_intersect(triangles[ids[i]], ray, covered, start, stop, best, distance);

        // A triangle in this bin can intersect beyond the next boundary.
        // Stop only after all potentially closer bins have been visited.
        uint axis = nextT.x <= nextT.y ? 0u : 1u;
        if (nextT.z < nextT[axis]) axis = 2u;
        if (min(leave, stop) < nextT[axis]) break;
        cell[axis] += stride[axis];
        if (uint(cell[axis]) >= grid.dims[axis]) break;
        nextT[axis] += deltaT[axis];
    }
    return best;
}

TriangleHit oc_static_trace(uint64_t handle, Ray ray, out float distance) {
    distance = 0.f;
    float3 origin = ray.org_min.xyz, direction = ray.dir_max.xyz;
    float speed2 = dot(direction, direction);
    if (handle == 0 || ray.org_min.w > ray.dir_max.w || !(speed2 > 0.f)) return oc_trace_miss();
    OCClipLevel* levels = (OCClipLevel*)handle;
    // Snap each level independently. A missed inner box collapses to its
    // parent's exit, leaving one uninterrupted interval for the parent.
    float2 bounds = float2(-3.402823466e38f, 3.402823466e38f);
    bool3 parallel = direction == 0.f;
    float3 invDir = 1.f / select(parallel, float3(1.f), direction);
    float2 c = oc_clip_interval(levels[2], origin, invDir, parallel, bounds);
    bool exterior = levels[2].field.z != 0u;
    TriangleHit hit = oc_trace_miss();
    if (c.x >= c.y && !exterior) return hit;
    float2 m = oc_clip_interval(levels[1], origin, invDir, parallel, c);
    float2 f = oc_clip_interval(levels[0], origin, invDir, parallel, m);
    float start = c.x;
    [loop] for (int i = 0; i < 5; ++i) {
        float end = i == 0 ? m.x : i == 1 ? f.x : i == 2 ? f.y : i == 3 ? m.y : c.y;
        float2 interval = float2(start, end);
        start = end;
        if (interval.x > ray.dir_max.w) break;
        if (interval.x >= interval.y || interval.y < ray.org_min.w) continue;
        hit = oc_clip_march(levels[abs(i - 2)], ray, rsqrt(speed2), interval,
                            interval.y == c.y, distance);
        if (hit.inst_id != 0xffffffffu) break;
    }
    if (exterior && (ray.org_min.w < c.x ||
        (hit.inst_id == 0xffffffffu && ray.dir_max.w > c.y)))
        hit = oc_clip_exterior(handle, ray, invDir, parallel, c, hit, distance);
    return hit;
}
