// SceneTable and Instance in software_dynamic.cpp. A static-only view has
// no instance records. A dynamic-only view has a null background pointer.
struct OCGridScene {
    uint64_t background, coarse;
    uint count, slotOffset, slotCount, pad;
};
struct OCGridInstance {
    uint64_t grid;
    uint instance, ranges;
    float4 row0, row1, row2;
};
struct OCGridHeader {
    float3 origin; float cell;
    uint3 dims; uint surfaces;
};

uint oc_local_sample(uint* pages, uint brick, uint3 cell) {
    uint slot = (cell.x & 3u) + 4u*(cell.y & 3u) + 16u*(cell.z & 3u);
    return pages[brick * 64u + slot];
}

// Measure the residual at an already sampled root. A change of nearest
// sheet can flip the sign in free space. Reject such discontinuities.
bool oc_local_surface(float4* surfaces, uint face, float4 point, float radius, out float2 bary) {
    float4 u = loadAligned<16>(surfaces + 3u*face+1u), v = loadAligned<16>(surfaces + 3u*face+2u);
    bary = float2(dot(u,point), dot(v,point));
    float3 error = max(0.f, -float3(bary, 1.f-bary.x-bary.y));
    float3 w = u.xyz + v.xyz;
    float3 scale2 = float3(dot(u.xyz,u.xyz), dot(v.xyz,v.xyz), dot(w,w));
    float height = dot(loadAligned<16>(surfaces + 3u*face), point);
    return all(error*error <= scale2*(radius*radius-height*height));
}

// Sample the narrow-band Hermite field on a fixed half-cell lattice.
// An occupied sample stores signed distance and a surface token. The
// gradient corrects the distance within a cell. Only the final token needs
// the two texture-coordinate gradients, including for skinned meshes.
void oc_local_march(uint64_t handle, OCGridInstance object, Ray ray, bool shadow,
                    inout TriangleHit hit, inout float closest) {
    OCGridHeader grid = *((OCGridHeader*)object.grid);
    float4 pos = float4(ray.org_min.xyz, 1.f);
    float3 O = float3(dot(object.row0, pos), dot(object.row1, pos), dot(object.row2, pos));
    float3 dir = ray.dir_max.xyz;
    float3 D = float3(dot(object.row0.xyz, dir), dot(object.row1.xyz, dir), dot(object.row2.xyz, dir));
    bool3 parallel = D == 0.f;
    float3 inv = 1.f / select(parallel, float3(1.f), D);
    float3 lower = grid.origin, upper = lower + float3(grid.dims) * grid.cell;
    if (any(parallel & ((O < lower) | (O > upper))) || all(parallel)) return;
    float3 a = (lower - O) * inv, b = (upper - O) * inv;
    float3 lo = select(parallel, float3(-3.402823466e38f), min(a, b));
    float3 hi = select(parallel, float3(3.402823466e38f), max(a, b));
    float entry = max(lo.x, max(lo.y, lo.z));
    float leave = min(hi.x, min(hi.y, hi.z));
    if (max(entry, ray.org_min.w) > min(leave, closest)) return;

    // Keep t in world-ray units, including mirrored/non-uniform transforms.
    // Reusing the box entry as the anchor prevents an alpha retry that
    // advances Tmin by one ULP from moving the reconstructed zero crossing.
    float dt = grid.cell * rsqrt(dot(D,D));
    float3 step = D * (dt / grid.cell);
    float3 start = (O + entry * D - lower) / grid.cell;
    // A sub-cell emitter can have just one occupied sample along a column.
    // Straddle its center even on axis-aligned rays. Keep the same phase
    // across brick skips and successive alpha queries.
    bool compact = all(grid.dims <= 24u);
    float phase = compact ? .25f : 0.f;
    // The fit has a 1.5-cell halo on every face. Keep that halo for
    // reconstruction but restrict the walk to a straddling sample pair
    // around the possible zero set. This also works for planar emitters.
    float3 padding = max(0.f, grid.cell * (compact ? 1.48f : 1.f) -
                               1.e-6f * max(abs(lower), abs(upper)));
    if (any(parallel & ((O < lower + padding) | (O > upper - padding)))) return;
    float3 inset = padding * abs(inv);
    float3 left = select(parallel, lo, lo + inset);
    float3 right = select(parallel, hi, hi - inset);
    float enterSurface = max(ray.org_min.w, max(left.x,max(left.y,left.z)));
    float exitSurface = min(closest, min(right.x,min(right.y,right.z)));
    if (enterSurface > exitSurface) return;
    float s = phase + max(0.f, .5f * floor(2.f * (enterSurface-entry)/dt) - .5f);
    float stop = min((leave-entry)/dt, (exitSurface-entry)/dt + .5f);
    float3 invStep = 1.f / select(parallel, float3(1.f), step);
    uint3 bricks = (grid.dims + 3u) >> 2u;
    uint* words = (uint*)object.grid;
    // Full builds and partial transfers zero the complete fitted volume,
    // including unpublished bricks. Its physical slots never move. Read
    // the next voxel independently of the empty-space skip directory.
    uint* pages = words + words[13];
    // Small rigid objects and emitters use a much tighter footprint.
    // Otherwise a clamped UV on the fringe creates fictitious motion.
    float tolerance = compact ? .0001f : .36f;
    float4* surfaces = (float4*)(words + grid.surfaces);
    uint previous = 0;
    float before = 0.f;
    uint bound = 2u * (grid.dims.x + grid.dims.y + grid.dims.z) + 2u;
    [loop] for (uint it = 0u; it < bound && s <= stop; ++it) {
        float3 p = start + step*s;
        uint3 cell = uint3(clamp(p, 0.f, float3(grid.dims-1u)));
        uint3 brick = cell >> 2u;
        uint index = brick.x + bricks.x * (brick.y + bricks.y * brick.z);
        uint sample = oc_local_sample(pages, index, cell);
        if (words[16u + index] == 0u) {
            float3 edge = 4.f * (float3(brick) + select(step > 0.f, float3(1.f), float3(0.f)));
            float3 cut = select(parallel, float3(3.402823466e38f), (edge - start)*invStep);
            s = max(s + .5f, phase + .5f * floor(2.f * (min(cut.x, min(cut.y, cut.z)) - phase)));
            previous = 0u;
            continue;
        }
        if (sample != 0u) {
            uint id = 0xffffffu - ((sample >> 1u) & 0xffffffu);
            float4 gradient = loadAligned<16>(surfaces + 3u*id);
            float3 center = float3(cell) + .5f;
            float d = float(127u - (sample >> 25u)) * ((sample & 1u) != 0u ? -.015625f : .015625f);
            // A compact field checks the footprint at the recovered point,
            // so use the signed normal component even if the sample center
            // lies beyond an edge. Larger fields keep the edge distance.
            float atCenter = dot(gradient, float4(center, 1.f));
            if (compact || abs(atCenter-d) < .008f) d = atCenter;
            d += dot(gradient.xyz, p-center);
            // A narrow band may begin just beyond the first zero. Recover
            // the empty endpoint of this pair from the adjacent signed
            // sample, keeping its gradient and the half-cell phase.
            if (!compact && previous == 0u) {
                before = d - .5f * dot(gradient.xyz, step);
                previous = sample;
            }
            if (previous != 0u && ((d < 0.f) != (before < 0.f))) {
                float f = before / (before - d);
                float t = entry + (s - .5f + .5f*f)*dt;
                if ((compact || abs(t) >= .3f * dt) && t >= ray.org_min.w && t <= closest) {
                    uint prevID = 0xffffffu - ((previous >> 1u) & 0xffffffu);
                    uint face = f < .5f ? prevID : id;
                    // Distance and sign can differ even when both samples
                    // name the same surface. Only resolve distinct owners.
                    if (!compact && prevID != id) {
                        bool front = dot(gradient.xyz,D)<0.f;
                        bool oldFront = dot(loadAligned<16>(surfaces + 3u*prevID).xyz,D)<0.f;
                        if (front != oldFront) face = front == (d < 0.f) ? id : prevID;
                    }
                    float4 point = float4(start + step * (s - .5f + .5f*f), 1.f);
                    float2 bary;
                    bool valid = oc_local_surface(surfaces, face, point, tolerance, bary);
                    if (!valid) {
                        // On shared edges a cell-center tie may have chosen
                        // the other chart. Keep t fixed, including for shadow
                        // and alpha queries. Only recover the surface owner.
                        int3 corner = int3(floor(point.xyz - .5f));
                        [loop] for (uint j = 0u; j < 8u; ++j) {
                            int3 nearCell = corner + int3(uint3(j,j>>1,j>>2)&1u);
                            if (any(uint3(nearCell) >= grid.dims)) continue;
                            uint3 q = uint3(nearCell) >> 2u;
                            uint token = oc_local_sample(pages, q.x+bricks.x*(q.y+bricks.y*q.z), uint3(nearCell));
                            uint candidate = 0xffffffu - ((token >> 1u)&0xffffffu);
                            if (token == 0u || candidate == face) continue;
                            if (!compact && ((dot(loadAligned<16>(surfaces + 3u*candidate).xyz, D) < 0.f) != (d < 0.f))) continue;
                            if (oc_local_surface(surfaces, candidate, point, compact ? tolerance : .2f, bary)) {
                                face = candidate;
                                valid = true;
                                break;
                            }
                        }
                    }
                    if (!valid) {
                        before = d;
                        previous = sample;
                        s += .5f;
                        continue;
                    }
                    uint instance = object.instance;
                    uint primitive = face;
                    if (shadow) {
                        hit.inst_id = instance;
                        return;
                    }
                    if (object.ranges != 0u) {
                        uint* ranges = (uint*)(handle + object.ranges);
                        uint begin = 0u, i = 0u;
                        [loop] while (face >= ranges[i]) {
                            begin = ranges[i];
                            i += 2u;
                        }
                        primitive -= begin;
                        instance = ranges[i+1u];
                    }
                    if (t == closest && (instance > hit.inst_id ||
                        (instance == hit.inst_id && primitive >= hit.prim_id))) return;
                    bary = max(0.f, bary);
                    hit.bary = bary / max(1.f, bary.x+bary.y);
                    hit.inst_id = instance;
                    hit.prim_id = primitive;
                    closest = t;
                    return;
                }
            }
            before = d;
        }
        previous = sample;
        s += .5f;
    }
}

uint oc_grid_candidates(uint* block, Ray ray, float closest, uint count) {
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
    uint mask = block[16 + last.x] & block[48 + last.y] & block[80 + last.z] &
                block[112 + first.x] & block[144 + first.y] & block[176 + first.z];
    if (count <= 12u) return mask;

    // The endpoint box is loose on long diagonals through a crowd. An
    // object hit by the ray must overlap either the prefix or the suffix
    // at every cut. Reuse the same conservative slab masks for both.
    // For a small group, iterating the few remaining bits is cheaper.
    bool3 increasing = start <= end;
    [unroll] for (uint k = 1u; k < 8u; ++k) {
        float3 mid = lerp(start, end, float(k) * .125f);
        uint3 left = uint3(clamp(mid - error, 0.f, 31.f));
        uint3 right = uint3(clamp(mid + error, 0.f, 31.f));
        uint3 rising = uint3(block[16 + right.x], block[48 + right.y], block[80 + right.z]);
        uint3 falling = uint3(block[112 + left.x], block[144 + left.y], block[176 + left.z]);
        uint3 head = select(increasing, rising, falling);
        uint3 tail = select(increasing, falling, rising);
        mask &= (head.x & head.y & head.z) | (tail.x & tail.y & tail.z);
    }
    return mask;
}

TriangleHit oc_grid_trace(uint64_t handle, Ray ray, out float distance, bool shadow) {
    distance = 0.f;
    if (handle == 0 || ray.org_min.w > ray.dir_max.w || !any(ray.dir_max.xyz != 0.f))
        return oc_trace_miss();
    OCGridScene scene = *((OCGridScene*)handle);
    TriangleHit hit = oc_trace_miss();
    if (scene.background != 0) hit = oc_static_trace(scene.background, ray, distance);
    // Both clipmap pages and the exterior field store the bake-time slot.
    // Resolve it before comparing ties against the current dynamic table.
    if (scene.slotCount != 0u && hit.inst_id != 0xffffffffu) {
        hit.inst_id = hit.inst_id < scene.slotCount ? ((uint*)(handle + scene.slotOffset))[hit.inst_id] : 0xffffffffu;
        if (hit.inst_id == 0xffffffffu) {
            hit = oc_trace_miss();
            distance = 0.f;
        }
    }
    // An opaque background already decides the visibility of a shadow ray.
    if (shadow && hit.inst_id != 0xffffffffu) return hit;
    if (scene.count != 0u) {
        OCGridInstance* instances = (OCGridInstance*)(handle + 32u);
        float closest = hit.inst_id == 0xffffffffu ? ray.dir_max.w : distance;
        [loop] for (uint group = 0u; group < scene.count; group += 32u) {
            uint mask;
            if (scene.coarse != 0)
                mask = oc_grid_candidates((uint*)scene.coarse + (group / 32u) * 208u, ray, closest, scene.count);
            else
                mask = (1u << scene.count) - 1u;
            [loop] while (mask != 0u) {
                uint i = group + firstbitlow(mask);
                mask &= mask - 1u;
                oc_local_march(handle, instances[i], ray, shadow, hit, closest);
                if (shadow && hit.inst_id != 0xffffffffu) return hit;
            }
        }
        if (hit.inst_id != 0xffffffffu) distance = closest;
    }
    return hit;
}

TriangleHit oc_trace_closest_with_distance(uint64_t handle, Ray ray, out float distance) {
    return oc_grid_trace(handle, ray, distance, false);
}

TriangleHit oc_trace_closest(uint64_t handle, Ray ray) {
    float distance;
    return oc_trace_closest_with_distance(handle, ray, distance);
}

bool oc_trace_occlusion(uint64_t handle, Ray ray) {
    float distance;
    return oc_grid_trace(handle, ray, distance, true).inst_id != 0xffffffffu;
}
