// Three consecutive 64-byte records, finest first, plus an optional world
// field. The minimum is the logical volume's lower face. Physical texel
// zero moves around the ring.
struct OCClipLevel {
    float4 grid; // world minimum, cell size
    uint4 field; // resolution, R8_UNORM image, exterior mode, reserved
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
    // The last 16 words of a page are the update kernel's seed cache.
    uint* record = ((uint*)level.surfaces) + 208u * page + 3u * slot;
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
    // One predecessor suffices to bracket a crossing or a minimum on
    // the first valid lattice point. Keep the lattice fixed for retries.
    float s = .5f * floor((tmin - anchor) * 2.f / dt) - .5f;
    float stop = (tmax - anchor) / dt + 1.f;
    float invN = 1.f / float(level.field.x);
    float older = 0.f, prev = 0.f;
    uint history = 0u;
    // Even a full diagonal uses fewer than four half-steps per grid cell.
    [loop] for (uint step = 0u; step < 4u * level.field.x && s <= stop; ++step) {
        // Issue both texture reads before either sample controls the next step.
        // A jump discards the speculative sample and resets the sign history.
        float first = s;
        float2 samples;
        [unroll] for (uint i = 0u; i < 2u; ++i) {
            float3 uvw = (origin + float3(level.ring.xyz) + dir * (first + .5f * float(i))) * invN;
            samples[i] = g_bindless_tex3d[NonUniformResourceIndex(level.field.y)].SampleLevel(uvw, 0).x;
        }
        [unroll] for (uint i = 0u; i < 2u; ++i) {
            if (i != 0u && (s != first + .5f || s > stop)) break;
            float d = (samples[i] * 255.f - 128.f) * (1.f / 16.f);
            if (abs(d) >= 1.875f) {
                // Leave 15 distance quanta and round down to the half-cell
                // lattice. The near-surface root tests stay unchanged.
                s += max(.5f, .5f * floor(2.f * (abs(d) - .9375f)));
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
    }
    return oc_trace_miss();
}

// Sparse exterior bins retain several independent sheets where the world
// texture cannot resolve them. Their samples are distance bounds at a point.
// The first two float4s give the local frame and surface identity. The other
// two carry material coordinate gradients and the minimum footprint altitude.
struct OCClipGrid {
    float3 lo; float cell;
    float3 hi; float invCell;
    uint3 dims; uint giants;
    uint surfaces, references, pad0, pad1;
};

TriangleHit oc_clip_patch_march(float4* fields, uint* refs, uint begin, uint end, Ray ray,
                                float invSpeed, float tolerance, float2 interval, out float distance) {
    distance = 0.f;
    float t = interval.x;
    bool rejected = false;
    [loop] for (uint step = 0u; step < 48u && t <= interval.y; ++step) {
        float3 p = ray.org_min.xyz + t * ray.dir_max.xyz;
        float best2 = 3.402823466e38f;
        uint winner = 0xffffffffu;
        float2 bary = 0.f;
        [loop] for (uint i = begin; i < end; ++i) {
            uint id = refs[i];
            float4* chart = fields + 4u * id;
            float4 gb = chart[2];
            if (gb.w == 0.f) continue; // detached sheet
            float3 delta = p - chart[0].xyz;
            float height = dot(delta, chart[1].xyz);
            if (height * height >= best2) continue;
            float b = dot(delta, gb.xyz), c = dot(delta, chart[3].xyz);
            float a = 1.f - b - c;
            // Plane distance and the lower bound to the footprint are
            // orthogonal. Their length is a conservative sphere radius.
            float lateral = max(0.f, -min(a, min(b, c))) * gb.w;
            float radius2 = height * height + lateral * lateral;
            if (radius2 < best2) {
                best2 = radius2;
                winner = id;
                bary = float2(a, b);
            }
        }
        if (winner == 0xffffffffu) break;
        float radius = sqrt(best2);
        bool inBand = radius <= tolerance;
        if (inBand && !rejected && t >= ray.org_min.w) {
            TriangleHit hit;
            float4* chart = fields + 4u * winner;
            hit.inst_id = asuint(chart[0].w);
            hit.prim_id = asuint(chart[1].w);
            hit.bary = saturate(bary);
            hit.bary.y = min(hit.bary.y, 1.f - hit.bary.x);
            distance = t;
            return hit;
        }
        // Start on the same voxel entry during an alpha retry. Pass a
        // rejected minimum before resuming the distance walk.
        rejected = inBand;
        t += (inBand ? 4.f * tolerance : radius) * invSpeed;
    }
    return oc_trace_miss();
}

TriangleHit oc_clip_sparse(uint64_t handle, Ray ray, float3 invDir, bool3 parallel,
                           float invSpeed, float2 interval, out float distance) {
    distance = 0.f;
    uint64_t* exterior = (uint64_t*)(handle + 192u);
    OCClipGrid grid = *((OCClipGrid*)exterior[0]);
    float4* fields = (float4*)exterior[1];
    uint* offsets = (uint*)(exterior[0] + 64u);
    uint* ids = offsets + grid.dims.x * grid.dims.y * grid.dims.z + 1u;
    float stop = min(ray.dir_max.w, interval.y);
    float tolerance = min(1.e-4f, 1.e-5f * grid.cell);
    TriangleHit best = oc_trace_miss();
    if (grid.giants != 0u) {
        // Outliers are independent of the regular bins' bounds.
        float start = max(interval.x, min(0.f, ray.org_min.w));
        best = oc_clip_patch_march(fields, ids, grid.references, grid.references + grid.giants,
                                   ray, invSpeed, tolerance, float2(start, stop), distance);
        if (best.inst_id != 0xffffffffu) stop = distance;
    }
    if (grid.references == 0u) return best;
    float3 origin = ray.org_min.xyz, direction = ray.dir_max.xyz;
    float3 lower = grid.lo - .00025f * grid.cell, upper = grid.hi + .00025f * grid.cell;
    if (any(parallel & ((origin < lower) | (origin > upper)))) return best;
    float3 a = (lower - origin) * invDir, b = (upper - origin) * invDir;
    float3 lo = select(parallel, interval.xxx, min(a, b));
    float3 hi = select(parallel, stop.xxx, max(a, b));
    float enter = max(interval.x, max(lo.x, max(lo.y, lo.z)));
    float leave = min(stop, min(hi.x, min(hi.y, hi.z)));
    if (max(enter, ray.org_min.w) > leave) return best;

    // Traverse only occupied bins in this exterior segment. Clamp negative
    // coordinates at the padded outer faces before converting to indices.
    float3 at = ((origin - grid.lo) + direction * enter) * grid.invCell;
    int3 cell = int3(clamp(at, 0.f, float3(grid.dims - 1u)));
    int3 stride = select(direction > 0.f, int3(1), int3(-1));
    float3 face = float3(cell + max(stride, int3(0)));
    float3 nextT = select(parallel, float3(3.402823466e38f),
                          ((grid.lo - origin) + face * grid.cell) * invDir);
    float3 deltaT = abs(invDir) * grid.cell;
    uint limit = grid.dims.x + grid.dims.y + grid.dims.z;
    [loop] for (uint k = 0; k < limit; ++k) {
        uint axis = nextT.x <= nextT.y ? 0u : 1u;
        if (nextT.z < nextT[axis]) axis = 2u;
        uint3 c = uint3(cell);
        uint binIndex = c.x + grid.dims.x * (c.y + grid.dims.y * c.z);
        uint begin = offsets[binIndex], end = offsets[binIndex + 1u];
        float exitT = min(leave, nextT[axis]);
        if (begin != end && exitT >= ray.org_min.w) {
            float t;
            TriangleHit hit = oc_clip_patch_march(fields, ids, begin, end, ray, invSpeed,
                                                    tolerance, float2(enter, exitT), t);
            if (hit.inst_id != 0xffffffffu) {
                distance = t;
                return hit;
            }
        }
        if (leave <= nextT[axis]) break;
        enter = nextT[axis];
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
    // A missed inner box collapses to its parent's exit. The static world
    // field need not contain the rolling window, so intersect it separately.
    float2 bounds = float2(-3.402823466e38f, 3.402823466e38f);
    bool3 parallel = direction == 0.f;
    float3 invDir = 1.f / select(parallel, float3(1.f), direction);
    float2 c = oc_clip_interval(levels[2], origin, invDir, parallel, bounds);
    uint exterior = levels[2].field.z;
    if (c.x >= c.y && exterior == 0u) return oc_trace_miss();
    float2 m = oc_clip_interval(levels[1], origin, invDir, parallel, c);
    float2 f = oc_clip_interval(levels[0], origin, invDir, parallel, m);
    int first = exterior != 0u && ray.org_min.w < c.x ? -1 : 0;
    int last = exterior != 0u && ray.dir_max.w > c.y ? 5 : 4;
    float start = c.x;
    [loop] for (int i = first; i <= last; ++i) {
        float2 interval;
        if (i < 0 || i == 5) {
            // Most rays start inside the window and hit there. Defer even
            // the world descriptor load until we need the untraced segment.
            interval = i < 0 ? float2(bounds.x, c.x) : float2(c.y, bounds.y);
            if (exterior == 1u)
                interval = oc_clip_interval(levels[3], origin, invDir, parallel, interval);
        } else {
            float end = i == 0 ? m.x : i == 1 ? f.x : i == 2 ? f.y : i == 3 ? m.y : c.y;
            interval = float2(start, end);
            start = end;
        }
        if (interval.x >= interval.y || interval.y < ray.org_min.w || interval.x > ray.dir_max.w) continue;
        int index = abs(i - 2);
        TriangleHit hit;
        if (index == 3 && exterior == 2u)
            hit = oc_clip_sparse(handle, ray, invDir, parallel, rsqrt(speed2), interval, distance);
        else
            hit = oc_clip_march(levels[index], ray, rsqrt(speed2), interval,
                                interval.y == c.y || index == 3, distance);
        if (hit.inst_id != 0xffffffffu) return hit;
    }
    return oc_trace_miss();
}
