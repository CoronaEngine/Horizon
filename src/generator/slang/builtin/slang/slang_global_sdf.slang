// The decisions are independent. Disabling a query optimization
// never changes the page format or the meaning of a retained allocation.
#ifndef OC_SDF_PAIR_MASK
#define OC_SDF_PAIR_MASK 1
#endif
#ifndef OC_SDF_INTERIOR_SHADOW
#define OC_SDF_INTERIOR_SHADOW 1
#endif
#ifndef OC_SDF_ORDER_OVERLAP
#define OC_SDF_ORDER_OVERLAP 1
#endif
#ifndef OC_SDF_EXTRA_INTERIOR
#define OC_SDF_EXTRA_INTERIOR 1
#endif
#ifndef OC_SDF_CROSS_SHELL
#define OC_SDF_CROSS_SHELL 1
#endif

// Three consecutive 64-byte records, finest first, plus an optional world
// field. The minimum is the logical volume's lower face. Physical texel
// zero moves around the ring.
struct OCClipLevel {
    float4 grid; // world minimum, cell size
    uint4 field; // resolution, R8_UNORM image, exterior mode, fixed
    uint4 ring;  // physical origin, mask for extra normal bits
    uint64_t pages;
    uint64_t surfaces;
};

float2 oc_clip_interval(OCClipLevel level, float3 origin, float3 invDir, bool3 parallel, float2 limits) {
    // Keep two guard cells for interpolation and the overlapping samples
    // at a level transition.
    float3 lo = level.grid.xyz + 2.f * level.grid.w;
    float3 hi = level.grid.xyz + (float(OC_SDF_CELLS) - 2.f) * level.grid.w;
    float3 a = (lo - origin) * invDir, b = (hi - origin) * invDir;
    // Parallel axes either preserve the parent interval or collapse it.
    float3 nearT = select(parallel, select(origin >= lo, limits.xxx, limits.yyy), min(a, b));
    float3 farT = select(parallel, select(origin <= hi, limits.yyy, limits.xxx), max(a, b));
    float2 range = float2(max(limits.x, max(nearT.x, max(nearT.y, nearT.z))),
                          min(limits.y, min(farT.x, min(farT.y, farT.z))));
    return range.x < range.y ? range : limits.yy;
}

struct OCClipData {
    uint64_t charts, exterior, excluded, reserved;
    float4 lower, upper;
};

float3 oc_clip_gradient(uint value, uint id, uint detail) {
    uint2 hi = uint2(value >> 16u, value >> 24u) & 255u;
    uint2 lo = uint2(id >> 21u, id >> 24u) & detail;
    float2 e = float2((hi << 3u) | lo) - 1016.f;
    return float3(e, 1016.f - abs(e.x) - abs(e.y));
}

// Resolve the chart only at an accepted sampled crossing. Outside the
// footprint compare errors in world units, including on skinny faces.
TriangleHit oc_clip_surface(OCClipLevel level, float4* charts, inout uint id, float3 position,
                           uint seam, out bool again, out uint edgesOut) {
    again = false;
    edgesOut = 0u;
    float3 point = level.grid.xyz + position * level.grid.w;
    float4* chart = charts + 4u * id;
    float4 top = loadAligned<16>(chart);
    float4 base = loadAligned<16>(chart + 1u);
    float4 right = loadAligned<16>(chart + 3u);
    float3 delta = point - top.xyz;
    float3 gb = loadAligned<16>(chart + 2u).xyz, gc = right.xyz;
    float b = dot(delta, gb), c = dot(delta, gc);
    float3 bary = float3(1.f-b-c, b, c);
    float h = dot(delta, base.xyz);
    if (abs(h) > .065f * level.grid.w) return oc_trace_miss();
    float2 uv = bary.xy;
    if (min(bary.x,min(b,c)) < 0.f) {
        float3 ga = -gb-gc;
        float3 scale = max(float3(dot(ga,ga),dot(gb,gb),dot(gc,gc)), 1.e-32f);
        float3 err = min(0.f,bary);
        float3 violation = err * err / scale;
        float penalty = max(violation.x,max(violation.y,violation.z));
        uint edge = violation.x == penalty ? 0u : violation.y == penalty ? 1u : 2u;
        uint link = (asuint(right.w) >> (10u * edge)) & 1023u;
        float d2 = penalty + h*h;
        float limit = level.grid.w * level.grid.w;
        if (d2 > .36f * limit) return oc_trace_miss();
        // Resolve the proper chart before snapping the UV. The first
        // redirect uses a tighter margin to preserve cutouts across UV
        // seams. Further hops retain hysteresis for nearly coplanar faces.
        float seamTolerance2 = seam == 0u ? .000004f : .000144f;
        if (d2 > seamTolerance2 * limit && seam < 3u && link > 1u) {
            id += link - 513u;
            again = true;
            return oc_trace_miss();
        }
        // Limit extrapolation on open edges. Extending them creates
        // spurious occluders where the opposite surface is visible.
        float radius = link == 1u ? .125f : link == 0u ? .015625f : .03125f;
        if (d2 > radius * radius * limit) return oc_trace_miss();
        float3 normal = edge == 0u ? ga : edge == 1u ? gb : gc;
        float offset = bary[edge] / scale[edge];
        uv = saturate(bary.xy - offset * float2(dot(normal,ga),dot(normal,gb)));
        uv = edge == 0u ? float2(0.f,uv.y) : edge == 1u ? float2(uv.x,0.f) : float2(uv.x,1.f-uv.x);
    }
    edgesOut = asuint(right.w);
    TriangleHit hit;
    hit.inst_id = asuint(top.w);
    hit.prim_id = asuint(base.w);
    hit.bary = uv;
    return hit;
}

// Evaluate the two sides of each signed sample together. The two
// candidate roots are independent, even when the sheets share a cell.
float oc_clip_crossing(uint encoded, uint id, uint detail, float3 local, float3 dir,
                       float begin, float end) {
    float3 g = oc_clip_gradient(encoded, id, detail);
    float d = float(int(encoded << 16u) >> 16) * (1016.f / 8192.f);
    float mid = d + dot(g, local);
    float slope = dot(g, dir);
    // Interpolate the zero of this sampled linear field within its
    // support. A parallel sample has no isolated crossing.
    float t = -mid / slope;
    return (t >= begin && t <= end && id != 0xffffffffu) ? t : 3.402823466e38f;
}

// Return only isolated roots in this sample's support and this ray
// segment, in increasing t. The primary packet wins ties.
void oc_clip_pair(uint4 samples, uint detail, uint crossMask, float3 local, float3 dir, float low, float high,
                  float anchor, float dt, float nearT, float tmax, bool last, float intervalEnd,
                  out float2 roots, out uint2 ids) {
    float a = oc_clip_crossing(samples.y, samples.x, detail, local, dir, low, high);
    float b = oc_clip_crossing(samples.w, samples.z, detail, local, dir, low, high);
    float2 time = anchor + dt * float2(a, b);
    // The old self-hit margin can discard an entire exit interface.
    // Only a confirmed, opposing pair may enter that margin. Check all
    // spare bits so the absent second token (all ones) never qualifies.
    bool shell = (samples.z & 0xf8000000u) == 0x08000000u;
    float shortGuard = detail != 0u ? .0078125f : .03125f;
#if OC_SDF_CROSS_SHELL
    uint mask = shell ? 3u : crossMask;
    float2 guard = select((mask & uint2(1u, 2u)) != 0u, float2(shortGuard), float2(.125f));
#else
    float guard = shell ? shortGuard : .125f;
#endif
    bool2 eligible = abs(time) >= guard * dt;
    eligible &= time >= nearT;
    eligible &= (time <= tmax) & (last | (time < intervalEnd));
    a = eligible.x ? a : 3.402823466e38f;
    b = eligible.y ? b : 3.402823466e38f;
    bool swap = b < a;
    roots = swap ? float2(b,a) : float2(a,b);
#if OC_SDF_INTERIOR_SHADOW && OC_SDF_EXTRA_INTERIOR
    // Attach each proof to its own valid candidate before any exchanges.
    // The seed and child guard bits are dead after root evaluation. Use
    // the high bit locally so even a four-way sort needs no extra state.
    uint flags = samples.z == 0xffffffffu ? uint(samples.w == 1u) << 28u : samples.z;
    samples.x = (samples.x & 0x7fffffffu) | ((flags & 0x10000000u) << 3u);
    samples.z = (samples.z & 0x7fffffffu) | ((flags & 0x20000000u) << 2u);
#endif
    ids = swap ? samples.zx : samples.xz;
}

void oc_clip_order(inout float a, inout float b, inout uint i, inout uint j) {
    bool swap = b < a;
    float t = a; a = min(a,b); b = max(t,b);
    uint k = i; i = swap ? j : i; j = swap ? k : j;
}

TriangleHit oc_clip_march(OCClipLevel level, float4* charts, Ray ray, float invSpeed, float2 interval,
                          bool last, bool shadow, bool opaqueShadow, out float distance) {
    distance = 0.f;
    float tmin = max(ray.org_min.w, interval.x);
    float tmax = min(ray.dir_max.w, interval.y);
    float dt = level.grid.w * invSpeed;
    float3 dir = ray.dir_max.xyz * invSpeed;
#ifdef OC_SDF_FAST
    const float spacing = 1.375f, nearBand = 1.375f, clearance = .4475f;
#else
    const float spacing = 1.25f, nearBand = 1.5f, clearance = .375f;
#endif
    // Anchor the sampling lattice independently of tmin. An alpha retry
    // advances tmin by one ULP and must not rediscover a shifted root.
    float anchor = clamp(0.f, interval.x, interval.y);
    float3 origin = (ray.org_min.xyz - level.grid.xyz + ray.dir_max.xyz * anchor) / level.grid.w;
    // The R8 texture stores unsigned empty-space bounds. A sheet change
    // cannot manufacture a sign change in free space. Each near sample
    // carries a signed scalar and a quantized, voxel-local derivative.
    float offset = (tmin - anchor) / dt;
    // Let adjacent samples overlap on thin sheets and at brick edges.
    // Include the previous sample when replaying a rejected crossing.
    const float ahead = 1.125f, behind = .75f;
    float back = ray.org_min.w > interval.x && abs(tmin) >= .0078125f * dt ? ahead + spacing : 0.f;
    float first = offset < 0.f ? max(offset - back, (interval.x - anchor) / dt) : max(offset - back, 0.f);
    float s = spacing * (floor(first / spacing) + .5f);
    // Replaying the preceding interval may expose the same zero through
    // a second voxel, or through a smooth neighbor at a shared seam.
    uint rejected = 0xffffffffu;
    // Shadow rays and closest hits use exactly the same inclusive
    // endpoints. The preceding representable t is a retry marker only.
    float retryT = ray.org_min.w == 0.f ? 0.f :
        asfloat(asuint(ray.org_min.w) + (ray.org_min.w > 0.f ? 0xffffffffu : 1u));
    float nearT = tmin == ray.org_min.w ? retryT : tmin;
    float stop = (tmax - anchor) / dt + .5f * spacing + behind;
    const uint n = OC_SDF_CELLS, side = n / 4u;
    const float invN = 1.f / float(n);
    float3 uv0 = (origin + float3(level.ring.xyz)) * invN;
    float3 uvD = dir * invN;
    uint indexMask = level.ring.w != 0u ? 0x001fffffu : 0x07ffffffu;
    uint shift = uint(dir.x < 0.f)*4u + uint(dir.y < 0.f)*8u + uint(dir.z < 0.f)*16u;
    uint4* headers = (uint4*)((uint*)level.pages + side * side * side);
    float3 inv = 4.f / max(abs(dir),1.e-20f);
    // Each lane parks on its first pending packet. Reconverge at the
    // surface loop after a short search, without a per-step subgroup
    // vote. This batches chart reads without sharing per-ray hit state.
#ifdef OC_SDF_WAVE_RESOLVE
    const uint window = 4u;
#else
    const uint window = 1u;
#endif
    uint step = 0u;
    TriangleHit nearest = oc_trace_miss();
    uint nearestChart = 0xffffffffu;
    [loop] while (step < 4u * n && s <= stop) {
        float2 roots = 3.402823466e38f, extraRoots = 3.402823466e38f;
        uint2 ids = 0u, extraIds = 0u;
        bool competing = false;
        bool interior = false;
        uint limit = min(step + window, 4u * n);
        [loop] while (step < limit && s <= stop) {
            ++step;
            float3 p = origin + dir * s;
            uint3 cell = uint3(clamp(p, 0.f, float(n-1u))) + level.ring.xyz;
            if ((n & (n - 1u)) == 0u) cell &= n - 1u;
            else cell = min(cell, cell - n);
            uint3 brick = cell >> 2u;
            uint slot = brick.x + side * (brick.y + side * brick.z);
            uint4 voxels = loadAligned<16>(headers + slot);
            float sample = g_bindless_tex3d[NonUniformResourceIndex(level.field.y)].SampleLevel(uv0 + uvD * s, 0).x;
            float bound = (sample * 255.f - 128.f) * (1.f / 16.f);
            float3 f = frac(p * .25f);
            uint3 run = voxels.x == 0xffffffffu ? ((voxels.yzw >> shift) & 15u) - 1u : uint3(0u);
            float3 exit = (float3(run) + select(dir >= 0.f, 1.f-f, f)) * inv;
            float stride = spacing * max(1.f, ceil(min(exit.x, min(exit.y, exit.z)) / spacing - .0001f));
            float advance = spacing * floor((bound + clearance) / spacing);
            bool paged = voxels.x >= 0x80000000u;
            uint offset = (cell.x & 3u) + 4u * (cell.y & 3u) + 16u * (cell.z & 3u);
            bool skip = bound >= nearBand;
#if OC_SDF_PAIR_MASK
            // For a near sample advance <= spacing. Empty pair bits can
            // join the distance skip without moving the sampling lattice.
            skip = skip || ((voxels.w >> (offset >> 1u)) & 1u) != 0u;
#endif
            if (voxels.x == 0xffffffffu || (paged && skip)) {
                s += max(voxels.x == 0xffffffffu ? stride : spacing, advance);
                continue;
            }
            float start = s - .5f * spacing;
            float3 local;
            bool hasExtra = false;
            uint4 more = 0u;
            [branch] if (paged) {
                uint page = voxels.x & 0x7fffffffu;
                uint4 record = loadAligned<16>((uint4*)level.surfaces + page + offset);
                uint bit = 1u << (offset & 31u);
                uint mask = offset < 32u ? voxels.y : voxels.z;
                uint startRank = offset < 32u ? 0u : countbits(voxels.y);
                hasExtra = (mask & bit) != 0u;
                uint4* samples = (uint4*)level.surfaces + page;
                voxels = record;
                // The child augments the ordinary pair at the same sampling
                // phase. No additional distance texture or marching step.
                [branch] if (hasExtra) {
                    uint3 sub = uint3(frac(p) >= .5f);
                    uint child = sub.x + 2u * sub.y + 4u * sub.z;
                    more = loadAligned<16>(samples + 64u + 8u * (startRank + countbits(mask & (bit - 1u))) + child);
                }
                local = origin - (floor(p) + .5f);
                stride = spacing;
            } else {
                // Sample in a brick-local frame, independent of the first
                // surviving step. A retry cannot shift the lattice.
                local = origin - (floor(p * .25f) * 4.f + 2.f);
            }
            float low = start - (behind + .00001f), high = start + stride + (ahead + .00001f);
            uint crossMask = 0u;
#if OC_SDF_CROSS_SHELL
            // Zero for ordinary packets and for an absent first child.
            crossMask = more.x == 0xffffffffu ? 0u : more.x >> 27u;
#endif
            oc_clip_pair(voxels, level.ring.w, crossMask, local, dir, low, high, anchor, dt, nearT, tmax,
                         last, interval.y, roots, ids);
            [branch] if (hasExtra) {
                oc_clip_pair(more, level.ring.w, crossMask >> 2u, local, dir, low, high, anchor, dt, nearT, tmax,
                             last, interval.y, extraRoots, extraIds);
                // Use adjacent compare-exchanges to preserve primary-first
                // tie ordering even if the first footprint is rejected.
                oc_clip_order(roots.y, extraRoots.x, ids.y, extraIds.x);
                oc_clip_order(roots.x, roots.y, ids.x, ids.y);
                oc_clip_order(extraRoots.x, extraRoots.y, extraIds.x, extraIds.y);
                oc_clip_order(roots.y, extraRoots.x, ids.y, extraIds.x);
            }
            s += stride;
            if (roots.x < 3.402823466e38f) {
                // A confirmed shell, several roots or a late root from
                // a refined cell can change owners across packets.
                competing = (voxels.z & 0xf8000000u) == 0x08000000u || roots.y < 3.402823466e38f ||
                            (hasExtra && roots.x >= s - .5f * spacing);
#if OC_SDF_INTERIOR_SHADOW
                // In a cell, |root-center| <= sqrt(3)/2 + .6875 + 1.125
                // plus roundoff. For an inline brick add at most one
                // lattice spacing of overshoot to 2*sqrt(3)+.6875+1.125.
                // Bound the ray parameter and reject clamped texels.
#if OC_SDF_EXTRA_INTERIOR
                bool proof = (ids.x & 0x80000000u) != 0u;
#else
                bool primary = voxels.z == 0xffffffffu ? voxels.w == 1u : (voxels.z & 0x10000000u) != 0u;
                bool proof = primary && ids.x == voxels.x;
#endif
                interior = proof && abs(roots.x) <= 2048.f &&
                           all(p >= 0.f) && all(p < float(n));
#endif
                break;
            }
        }
        if (opaqueShadow && interior) {
            // No consumer of this path reads anything except is_miss().
            TriangleHit blocked = oc_trace_miss();
            blocked.inst_id = 0u;
            return blocked;
        }
        // Walk seams and ordered roots. A redirect keeps the sampled
        // t, including on the second pair and during an alpha retry.
        uint seam = 0u;
        uint resolved = ids.x & indexMask;
        [loop] while (roots.x < 3.402823466e38f) {
            float candidate = roots.x;
            float t = anchor + candidate * dt;
            bool again;
            uint links;
            TriangleHit hit = oc_clip_surface(level, charts, resolved, origin + dir * candidate,
                                               seam, again, links);
            if (again) {
                ++seam;
                continue;
            }
            if (hit.inst_id != 0xffffffffu) {
                bool repeat = resolved == rejected;
                if (rejected != 0xffffffffu && t - ray.org_min.w < .015625f * dt) {
                    uint delta = rejected + 513u - resolved;
                    uint3 edges = uint3(links, links >> 10u, links >> 20u) & 1023u;
                    repeat = repeat || (delta > 1u && any(edges == delta));
                }
                if (t < tmin) rejected = resolved;
                else {
#if OC_SDF_ORDER_OVERLAP
                    // A packet covers [start-behind, start+stride+ahead].
                    // Once a competing crossing is found, cap the search at
                    // the last sample whose support can still precede it.
                    // Several packets can overlap, even on the fine lattice.
                    // Preserve the first representative of a chart and
                    // its smooth seam. If a later packet replaced it with
                    // a slightly earlier seam estimate, an alpha retry
                    // would encounter the first estimate *before* seeing
                    // the retry marker. Never collapse unrelated sheets.
                    if (!shadow && nearestChart != 0xffffffffu) {
                        if (t >= distance) break;
                        uint delta = nearestChart + 513u - resolved;
                        uint3 edges = uint3(links, links >> 10u, links >> 20u) & 1023u;
                        repeat = repeat || resolved == nearestChart ||
                                 (distance - t < .015625f * dt && delta > 1u && any(edges == delta));
                        competing = true;
                    }
                    float cutoff = candidate + .5f * spacing + behind + .0001f;
                    if (!shadow && !repeat && competing && s <= cutoff) {
                        nearest = hit;
                        nearestChart = resolved;
                        distance = t;
                        tmax = t;
                        stop = min(stop, cutoff);
                        break;
                    }
#endif
                    if (!repeat) {
                        distance = t;
                        return hit;
                    }
                }
            }
            roots = float2(roots.y, extraRoots.x);
            ids = uint2(ids.y, extraIds.x);
            extraRoots = float2(extraRoots.y, 3.402823466e38f);
            extraIds = uint2(extraIds.y, 0u);
            resolved = ids.x & indexMask;
            seam = 0u;
        }
    }
    return nearest;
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

TriangleHit oc_clip_patch_march(float4* fields, uint64_t excluded, uint* refs, uint begin, uint end, Ray ray,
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
            if (excluded != 0 && (((uint*)excluded)[id >> 5u] & (1u << (id & 31u))) != 0u) continue;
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
    OCClipData data = *((OCClipData*)(handle + 256u));
    OCClipGrid grid = *((OCClipGrid*)data.exterior);
    float4* fields = (float4*)data.charts;
    uint* offsets = (uint*)(data.exterior + 64u);
    uint* ids = offsets + grid.dims.x * grid.dims.y * grid.dims.z + 1u;
    float stop = min(ray.dir_max.w, interval.y);
    float tolerance = min(1.e-4f, 1.e-5f * grid.cell);
    TriangleHit best = oc_trace_miss();
    if (grid.giants != 0u) {
        // Outliers are independent of the regular bins' bounds.
        float start = max(interval.x, min(0.f, ray.org_min.w));
        best = oc_clip_patch_march(fields, data.excluded, ids, grid.references, grid.references + grid.giants,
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
            TriangleHit hit = oc_clip_patch_march(fields, data.excluded, ids, begin, end, ray, invSpeed,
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

TriangleHit oc_static_trace(uint64_t handle, Ray ray, bool shadow, bool opaqueShadow, out float distance) {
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
    OCClipData data = *((OCClipData*)(handle + 256u));
    // Terminate misses at the known world bounds, including the halo
    // needed to reconstruct a zero crossing near the last surface.
    float margin = levels[0].grid.w;
    float3 lower = data.lower.xyz - margin, upper = data.upper.xyz + margin;
    if (any(parallel & ((origin < lower) | (origin > upper)))) return oc_trace_miss();
    float3 a = (lower - origin) * invDir, b = (upper - origin) * invDir;
    float3 lo = select(parallel, bounds.xxx, min(a, b));
    float3 hi = select(parallel, bounds.yyy, max(a, b));
    bounds = float2(max(lo.x, max(lo.y, lo.z)), min(hi.x, min(hi.y, hi.z)));
    if (max(bounds.x, ray.org_min.w) > min(bounds.y, ray.dir_max.w)) return oc_trace_miss();
    float2 c = bounds, m = bounds, f = bounds;
    uint exterior = 0u;
    int first = 2, last = 2;
    if (levels[0].field.w == 2u) {
        f = oc_clip_interval(levels[0], origin, invDir, parallel, bounds);
        first = 1;
        last = 3;
    } else if (levels[0].field.w == 0u) {
        c = oc_clip_interval(levels[2], origin, invDir, parallel, bounds);
        exterior = levels[2].field.z;
        if (c.x >= c.y && exterior == 0u) return oc_trace_miss();
        m = oc_clip_interval(levels[1], origin, invDir, parallel, c);
        f = oc_clip_interval(levels[0], origin, invDir, parallel, m);
        first = exterior != 0u && ray.org_min.w < c.x ? -1 : 0;
        last = exterior != 0u && ray.dir_max.w > c.y ? 5 : 4;
    }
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
            hit = oc_clip_march(levels[index], (float4*)data.charts, ray, rsqrt(speed2), interval,
                                interval.y == c.y || index == 3, shadow, opaqueShadow, distance);
        if (hit.inst_id != 0xffffffffu) return hit;
    }
    return oc_trace_miss();
}
