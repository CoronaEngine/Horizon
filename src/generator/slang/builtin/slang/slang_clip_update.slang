// Seed one 4^3 brick per group. The halo extends beyond the requested
// window so results depend on the world sample, not the camera history.
#ifndef OC_SDF_EXTRA_INTERIOR
#define OC_SDF_EXTRA_INTERIOR 1
#endif
#ifndef OC_SDF_CROSS_SHELL
#define OC_SDF_CROSS_SHELL 1
#endif

struct ClipPush {
    uint64_t grid, triangles, jobs, pages, surfaces, scratch;
    int3 lower;
    uint first;
    uint3 bricks;
    uint cells;
    float cellSize;
    uint textureIndex, axis, invalidate;
    int3 retainedLo;
    uint removedFirst;
    int3 retainedHi;
    uint removedCount;
};
[[vk::push_constant]] ConstantBuffer<ClipPush> clip;

struct Grid {
    float3 lo; float cell;
    float3 hi; float invCell;
    uint3 dims; uint giants;
    uint triangles, references, pad0, pad1;
};
struct Triangle {
    float3 a;
    uint instance;
    float3 b;
    uint primitive;
    float3 c;
    uint pad;
};

// Sparse voxels store an index into these shared surface charts. Keep the
// origin in world space and evaluate gradients relative to it to avoid
// large dot-product offsets on far-away objects.
void bakePatch(uint index) {
    if (index >= clip.cells) return;
    Triangle tri = ((Triangle*)clip.triangles)[index];
    float3 u = tri.b - tri.a, v = tri.c - tri.a;
    float3 normal = cross(u, v);
    float area = length(normal);
    float4* field = (float4*)clip.surfaces + 4u * index;
    if (!(area > 0.f)) {
        [unroll] for (uint i = 0; i < 4; ++i) field[i] = 0.f;
        return;
    }
    normal /= area;
    float3 gradB = cross(v, normal) / area;
    float3 gradC = cross(normal, u) / area;
    float maxEdge = max(length(u - v), max(length(u), length(v)));
    // The smallest altitude converts a barycentric violation into a
    // conservative world-space distance to the chart's footprint.
    field[0] = float4(tri.a, asfloat(tri.instance));
    field[1] = float4(normal, asfloat(tri.primitive));
    field[2] = float4(gradB, area / maxEdge);
    field[3] = float4(gradC, asfloat(tri.pad));
}

float3 edgeOffset(float3 delta, float3 edge) {
    return delta - edge * saturate(dot(delta, edge) / dot(edge, edge));
}

uint2 packSample(uint id, float d, float3 g) {
    float2 e = g.xy / max(dot(abs(g), float3(1.f)), 1.e-20f);
    // A sign reversal of the whole signed sample preserves its zero.
    // Put every derivative on the same hemisphere at bake time.
    if (g.z < 0.f) {
        e = -e;
        d = -d;
    }
    // Quantize on the same lattice for either token size. The integer
    // distance covers [-4,4) cells, including brick-center samples.
    bool fineOct = (clip.invalidate & 4u) != 0u;
    uint2 oct = fineOct ? uint2(round(e * 1016.f) + 1016.f) :
                          uint2(round(e * 127.f) + 127.f) * 8u;
    uint q = uint(int(round(d * 8192.f))) & 65535u;
    uint detail = ((oct.x & 7u) << 21u) | ((oct.y & 7u) << 24u);
    return uint2(id | detail, q | ((oct.x >> 3u) << 16u) | ((oct.y >> 3u) << 24u));
}

uint2 encodeHermite(uint token, float3 normal, float3 p, out float d) {
    d = 0.f;
    if (token == 0xffffffffu) return uint2(0xffffffffu,0u);
    float3 a = ((Triangle*)clip.triangles)[token].a;
    d = dot(p - a, normal) / (clip.cellSize * dot(abs(normal), float3(1.f)));
    return packSample(token, d, normal);
}

// Certify a ball around the sampled point for opaque visibility. Its
// projection must be strictly inside all three chart edges. The local
// root is already computed from a quantized scalar + derivative, so a
// large interior margin alone does not guarantee the height check.
bool interiorOccluder(uint token, float3 n, float3 p, float radius, float d) {
    float cell = clip.cellSize;
    // Reject small patches before fetching the vertices. A triangle
    // containing a disk of radius r has double area >= 6*sqrt(3)*r^2.
    float minArea = 10.f * (radius * cell) * (radius * cell);
    float area2 = dot(n,n);
    if (token == 0xffffffffu || !(abs(d) < 3.5f && area2 > minArea * minArea)) return false;
    // Rounding the octahedron perturbs x,y by at most .5/q and z by
    // 1/q. Converting from L1 back to unit length costs at most sqrt(3).
    // With q=127 and radius 2.75, the height error is < .047 cells,
    // including the 1/16384 scalar error. The larger inline brick ball
    // requires the q=1016 encoding. Keep .018 for float roundoff.
    if (radius > 2.75f && (clip.invalidate & 4u) == 0u) return false;
    Triangle t = ((Triangle*)clip.triangles)[token];
    float3 extent = max(max(abs(t.a), abs(t.b)), max(abs(t.c), abs(p)));
    if (!(cell >= 1.e-7f && cell <= 1.e5f && all(extent <= 2048.f * cell))) return false;
    float3 ab = t.b - t.a, ac = t.c - t.a;
    float area = sqrt(area2);
    float3 normal = n / area;
    float3 gb = cross(ac, normal), gc = cross(normal, ab);
    float3 q = p - t.a;
    float b = dot(q, gb), c = dot(q, gc);
    float3 widths = float3(length(gb+gc), length(gb), length(gc));
    return all(float3(area-b-c, b, c) > (radius+.0625f) * cell * widths);
}

// The canonical hemisphere loses the original facing. Classify thin
// opposing walls before folding their normals. The signed L1 distances
// cancel the sample offset for parallel walls, even at a brick center.
// The first token's top bits belong to the distance seed. In the second
// token bit 27 marks a shell. For other pairs bits 28 and 29 certify
// the first and second footprints independently, in unsorted order.
// Preserve the absent ID sentinel, using its unused payload in that case.
uint4 encodePair(uint a, float3 ga, uint b, float3 gb, float3 p, float radius) {
    float da, db;
    uint2 first = encodeHermite(a, ga, p, da);
    uint2 second = encodeHermite(b, gb, p, db);
    float opposite = dot(ga, gb);
    float gap = abs(da + db);
    if (b != 0xffffffffu && opposite < 0.f &&
        opposite * opposite >= .99f * dot(ga, ga) * dot(gb, gb) &&
        gap >= .00390625f && gap <= .25f)
        second.x |= 0x08000000u;
    else {
#if OC_SDF_EXTRA_INTERIOR
        // Supplemental samples use exactly the parent's anchor and
        // support. Use the same conservative ball for both packets.
        if (radius == 0.f) radius = 2.75f;
        if (b != 0xffffffffu && interiorOccluder(b, gb, p, radius, db))
            second.x |= 0x20000000u;
#endif
        if (radius > 0.f && interiorOccluder(a, ga, p, radius, da)) {
            if (b == 0xffffffffu) second.y = 1u;
            else second.x |= 0x10000000u;
        }
    }
    return uint4(first, second);
}

#if OC_SDF_CROSS_SHELL
// Check both footprints at a common point in the child octant. The
// signed edge tests are invariant to displacement along the chart normal.
bool insideSheet(Triangle tri, float3 p, float3 n) {
    float3 ab = tri.b - tri.a, ac = tri.c - tri.a;
    float3 v = cross(p - tri.a, n);
    float b = -dot(ac, v), c = dot(ab, v);
    return b > 0.f && c > 0.f && b + c < dot(n, n);
}

// A thin wall can straddle the ordinary and supplemental pairs. Use
// original orientations here, before the octahedral hemisphere fold.
// Only the two proven partners receive the short self-hit margin.
uint crossShellMask(Triangle* source, uint2 parent, uint2 child, float3 p) {
    uint mask = 0u;
    if (child.x == 0xffffffffu) return mask;
    [loop] for (uint i = 0u; i < 2u; ++i) {
        if (parent[i] == 0xffffffffu) continue;
        Triangle a = source[parent[i]];
        float3 n = cross(a.b - a.a, a.c - a.a);
        if (!insideSheet(a, p, n)) continue;
        float3 projected = p - n * (dot(n, p - a.a) / dot(n, n));
        [loop] for (uint j = 0u; j < 2u; ++j) {
            if (child[j] == 0xffffffffu) continue;
            Triangle b = source[child[j]];
            if (a.instance != b.instance) continue;
            float3 g = cross(b.b - b.a, b.c - b.a);
            float cosine = dot(n, g);
            if (!(cosine < 0.f && cosine * cosine >= .999f * dot(n,n) * dot(g,g))) continue;
            float gap = abs(dot(g, projected - b.a));
            float unit = clip.cellSize * dot(abs(g), float3(1.f));
            if (gap >= .00390625f * unit && gap <= .25f * unit && insideSheet(b, projected, g))
                mask |= (1u << i) | (4u << j);
        }
    }
    return mask;
}
#endif

bool excluded(uint id) {
    if (clip.removedCount == 0u || id == 0xffffffffu) return false;
    if (id == 0x07ffffffu) return false;
    uint mask = ((uint*)clip.jobs)[clip.removedFirst + (id >> 5u)];
    return (mask & (1u << (id & 31u))) != 0u;
}

// Construction only. The narrow band retains a sampled distance and
// surface identity. Material coordinates are evaluated at the SDF root.
void consider(Triangle tri, uint id, float3 p, inout float best2, inout float side,
              inout uint token, inout float3 gradient) {
    float3 lo = min(tri.a, min(tri.b, tri.c)), hi = max(tri.a, max(tri.b, tri.c));
    float3 delta = max(0.f, max(lo - p, p - hi));
    if (dot(delta, delta) >= best2) return;
    float3 ab = tri.b - tri.a, ac = tri.c - tri.a, ap = p - tri.a;
    float3 n = cross(ab, ac);
    float area2 = dot(n, n);
    float height = dot(n, ap);
    if (!(area2 > 0.f) || height * height >= best2 * area2) return;

    float3 v = cross(ap, n);
    float b = -dot(ac, v) / area2;
    float c = dot(ab, v) / area2;
    float2 w = float2(1.f - b - c, b);
    float d2 = height * height / area2;
    float3 g = n;
    if (min(min(w.x, w.y), c) < 0.f) {
        // Rank nearby sheets by point-to-surface distance. Material
        // coverage will be checked at the recovered position.
        float3 x = edgeOffset(ap, ab);
        float3 y = edgeOffset(ap, ac);
        float3 z = edgeOffset(p - tri.b, tri.c - tri.b);
        float3 v0 = dot(x,x) <= dot(y,y) ? x : y;
        float3 v1 = dot(v0,v0) <= dot(z,z) ? v0 : z;
        d2 = dot(v1,v1);
        // Preserve the signed sample of the local sheet across a
        // sub-voxel edge. Coverage is resolved by the material map.
    }
    if (d2 < best2) {
        best2 = d2;
        side = height < 0.f ? -1.f : 1.f;
        token = id;
        gradient = g;
    }
}


// Dense bins can contain tens of thousands of tiny faces. Let the whole
// group share that work instead of serially scanning a bin in each lane.
struct Surface {
    float d2;
    float side;
    uint id;
    float3 gradient;
};

Surface emptySurface(float limit2) {
    Surface s;
    s.d2 = limit2;
    s.side = 1.f;
    s.id = 0xffffffffu;
    s.gradient = 0.f;
    return s;
}

// Keep two distinct nearest Hermite samples for corners and thin sheets.
// An overlapping CSR reference must not occupy both layers.
void samplePair(Triangle* triangles, uint id, float3 point, inout Surface first, inout Surface second, inout Surface third, inout Surface fourth) {
    if (id == first.id || id == second.id || id == third.id || id == fourth.id || excluded(id)) return;
    Surface value = emptySurface(fourth.d2);
    consider(triangles[id], id, point, value.d2, value.side, value.id, value.gradient);
    if (value.id == 0xffffffffu) return;
    if (value.d2 < first.d2) {
        fourth = third;
        third = second;
        second = first;
        first = value;
    } else if (value.d2 < second.d2) {
        fourth = third;
        third = second;
        second = value;
    } else if (value.d2 < third.d2) {
        fourth = third;
        third = value;
    } else fourth = value;
}

groupshared uint scores[64], owners[64], nextScores[64], nextOwners[64];
groupshared uint invalidated;

uint4 denseWinner(Grid grid, uint* offsets, uint* refs, Triangle* triangles,
                 int3 brick, uint3 first, uint3 last, uint lane, uint part, uint parts) {
    float cell = clip.cellSize;
    float limit2 = 2.25f * cell * cell;
    float3 base = (float3(brick * 4) + .5f) * cell;
    // Pack the distance rank and the original surface ID into one
    // atomic minimum when there are at least twelve fractional bits.
    uint bits = uint(firstbithigh(grid.triangles)) + 1u;
    bool packed = bits <= 20u;
    uint mask = (1u << bits) - 1u;
    float scale = float((0xffffffffu >> bits) - 1u) / (1.5f * cell);
    scores[lane] = packed ? 0xffffffffu : asuint(limit2);
    owners[lane] = 0xffffffffu;
    nextScores[lane] = packed ? 0xffffffffu : asuint(limit2);
    nextOwners[lane] = 0xffffffffu;
    GroupMemoryBarrierWithGroupSync();
    // First reduce exact squared distances. Then reduce ties by source
    // reference. Using two 32-bit operations avoids requiring 64-bit atomics.
    [loop] for (uint pass = 0u; pass < (packed ? 1u : 2u); ++pass) {
        [loop] for (uint z = first.z; z <= last.z; ++z)
        [loop] for (uint y = first.y; y <= last.y; ++y) {
            uint row = grid.dims.x * (y + grid.dims.y * z);
            uint end = offsets[row + last.x + 1u];
            [loop] for (uint k = offsets[row + first.x] + part * 64u + lane; k < end; k += 64u * parts) {
                if (excluded(refs[k])) continue;
                Triangle t = triangles[refs[k]];
                float3 a = min(t.a, min(t.b, t.c)), b = max(t.a, max(t.b, t.c));
                float3 delta = max(0.f, max(a - (base + 3.f * cell), base - b));
                if (dot(delta, delta) > limit2) continue;
                // Keep the first bin shared by this face and brick only.
                uint3 once = max(first, uint3(clamp((a - grid.lo) * grid.invCell - .00025f,
                                                      0.f, float3(grid.dims - 1u))));
                if (y != once.y || z != once.z || k >= offsets[row + once.x + 1u]) continue;
                int3 lo = max(int3(0), int3(ceil((a - base) / cell - 1.501f)));
                int3 hi = min(int3(3), int3(floor((b - base) / cell + 1.501f)));
                [loop] for (int iz = lo.z; iz <= hi.z; ++iz)
                [loop] for (int iy = lo.y; iy <= hi.y; ++iy)
                [loop] for (int ix = lo.x; ix <= hi.x; ++ix) {
                    uint targetCell = uint(ix + 4 * iy + 16 * iz);
                    float3 p = (float3(brick * 4 + int3(ix, iy, iz)) + .5f) * cell;
                    float d2 = limit2, side = 1.f;
                    uint token = 0xffffffffu;
                    float3 gradient = 0.f;
                    consider(t, refs[k], p, d2, side, token, gradient);
                    if (d2 >= limit2) continue;
                    uint prev;
                    if (pass == 0u) {
                        uint value = packed ? (uint(round(sqrt(d2) * scale)) << bits) | refs[k] : asuint(d2);
                        InterlockedMin(scores[targetCell], value, prev);
                        value = max(value, prev);
                        InterlockedMin(nextScores[targetCell], value, prev);
                        if (packed) {
                            value = max(value, prev);
                            InterlockedMin(owners[targetCell], value, prev);
                            InterlockedMin(nextOwners[targetCell], max(value, prev));
                        }
                    } else {
                        uint ref = k;
                        if (asuint(d2) == scores[targetCell]) {
                            InterlockedMin(owners[targetCell], k, prev);
                            ref = max(k, prev);
                        }
                        if (asuint(d2) == nextScores[targetCell]) InterlockedMin(nextOwners[targetCell], ref);
                    }
                }
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (packed) {
        uint4 pair = uint4(scores[lane], nextScores[lane], owners[lane], nextOwners[lane]);
        if (parts > 1u) return pair;
        return select(pair == 0xffffffffu, pair, pair & mask);
    }
    uint a = owners[lane], b = nextOwners[lane];
    return uint4(a != 0xffffffffu ? refs[a] : 0xffffffffu, b != 0xffffffffu ? refs[b] : 0xffffffffu, 0xffffffffu, 0xffffffffu);
}


uint* partitionJob(uint index) {
    return (uint*)clip.jobs + clip.removedFirst + clip.removedCount + 4u * index;
}
uint4* partitionScores() {
    return (uint4*)((uint*)clip.scratch + clip.textureIndex);
}

void seedPartition(uint index, uint lane) {
    uint* job = partitionJob(index);
    int3 brick = asint(uint3(job[0], job[1], job[2]));
    Grid grid = *((Grid*)clip.grid);
    uint* offsets = (uint*)(clip.grid + 64u);
    uint* refs = offsets + (grid.dims.x * grid.dims.y * grid.dims.z + 1u);
    float3 brickLo = (float3(brick * 4) - 1.f) * clip.cellSize;
    float3 brickHi = (float3(brick * 4) + 5.f) * clip.cellSize;
    float3 limit = float3(grid.dims - 1u);
    uint3 groupFirst = uint3(clamp((brickLo - grid.lo) * grid.invCell - .00025f, 0.f, limit));
    uint3 groupLast = uint3(clamp((brickHi - grid.lo) * grid.invCell + .00025f, 0.f, limit));
    uint4 winner = denseWinner(grid, offsets, refs, (Triangle*)clip.triangles, brick,
                               groupFirst, groupLast, lane, job[3] & 65535u, job[3] >> 16u);
    partitionScores()[index * 64u + lane] = winner;
}

// Merge the four smallest packed distance/identity keys. Reversing one
// sorted list makes a bitonic sequence. Only its lower half is needed.
uint4 mergeWinners(Grid grid, uint first, uint lane) {
    uint count = partitionJob(first)[3] >> 16u;
    uint4* data = partitionScores() + 64u * first + lane;
    uint4 best = 0xffffffffu;
    [loop] for (uint i = 0u; i < count; ++i) {
        uint4 joined = min(best, data[64u * i].wzyx);
        uint2 lo = min(joined.xy, joined.zw);
        uint2 hi = max(joined.xy, joined.zw);
        best = uint4(min(lo.x, lo.y), max(lo.x, lo.y), min(hi.x, hi.y), max(hi.x, hi.y));
    }
    uint bits = uint(firstbithigh(grid.triangles)) + 1u;
    return select(best == 0xffffffffu, best, best & ((1u << bits) - 1u));
}

// Within a narrow stack of parallel layers, keep the distances visible
// from each side. Do not exchange crossing sheets or extrapolate a
// neighboring footprint into a hole.
void extendSheet(Surface s, float3 p, float3 normal, float band2,
                 inout float2 ends, inout Surface low, inout Surface high) {
    if (s.id == 0xffffffffu || s.d2 > band2) return;
    float3 g = normalize(s.gradient);
    float alignment = dot(g,normal);
    if (abs(alignment) < .999f) return;
    float d = dot(g, p - ((Triangle*)clip.triangles)[s.id].a);
    float r2 = s.d2-d*d;
    if (r2 > 0.006400f * clip.cellSize * clip.cellSize) return;
    float x = alignment * d;
    if (x < ends.x) { ends.x = x; low = s; }
    if (x > ends.y) { ends.y = x; high = s; }
}

void selectSheets(float3 p, inout Surface a, inout Surface b, Surface c, Surface d) {
    float cell2 = clip.cellSize * clip.cellSize;
    float band2 = 1.265625f * cell2;
    if (c.id == 0xffffffffu || c.d2 > band2) return;
    Triangle* source = (Triangle*)clip.triangles;
    float3 normal = normalize(a.gradient);
    float d0 = dot(normal, p - source[a.id].a);
    if (a.d2 - d0*d0 <= .0025f * cell2 && abs(dot(normal, normalize(b.gradient))) >= .999f) {
        Surface low = a, high = a;
        float2 ends = d0;
        extendSheet(b, p, normal, band2, ends, low, high);
        extendSheet(c, p, normal, band2, ends, low, high);
        extendSheet(d, p, normal, band2, ends, low, high);
        if (ends.y - ends.x > .003f * clip.cellSize) {
            a = low;
            b = high;
            return;
        }
    }

    // A chart reachable via a smooth edge need not consume the second
    // sample. Prefer distinct support, especially the far side of a wall.
    // Penalize samples outside the footprint by their lateral distance.
    uint links = source[a.id].pad;
    uint3 edges = uint3(links, links >> 10u, links >> 20u) & 1023u;
    float best = 3.402823466e38f;
    Surface choice = b;
    [unroll] for (uint i = 0; i < 3u; ++i) {
        Surface s = i == 0u ? b : i == 1u ? c : d;
        if (s.id == 0xffffffffu) continue;
        float3 n = normalize(s.gradient);
        float h = dot(n, p - source[s.id].a);
        float cosine = dot(n, normal);
        float score = s.d2 + max(0.f, s.d2 - h*h);
        uint delta = s.id + 513u - a.id;
        if (delta > 1u && any(edges == delta) && cosine > .99f &&
            abs(d0 - h*cosine) < .05f * clip.cellSize) score += .25f * cell2;
        if (cosine < -.99f) score -= .125f * cell2;
        if (score < best) {
            best = score;
            choice = s;
        }
    }
    b = choice;
}

// Classify bricks by the number of independent sheets in the narrow band.
// With at most two, a single coarse Hermite sample per sheet is sufficient.
groupshared uint lowest, highest, mixed, occupiedPairs;
// Coarse records remain the conservative source for the distance sweep.
// Only selected cells own octants. Match the page budget in software_clipmap.cpp.
static const uint maxParents = 18u;
groupshared uint4 support[64];
groupshared uint parents[maxParents];
groupshared uint tiers[8], admitted[2];
groupshared uint2 border[3 * maxParents];

// Page numbers remain stable when a level grows. Only the builder needs
// the allocation stride; mixed headers expose the absolute uint4 offset.
uint extraCapacity() { return clip.invalidate >> 3u; }
uint pageBase(uint page) { return page * (64u + extraCapacity()); }

uint lowerCount(uint2 bits, uint lane) {
    uint lower = (1u << (lane & 31u)) - 1u;
    return lane < 32u ? countbits(bits.x & lower) : countbits(bits.x) + countbits(bits.y & lower);
}

// Preserve the sorted, independent samples displaced by selectSheets.
// Keep a second possible zero at corners even if the first is a seam.
void reserveSheet(Surface s, uint2 picked, inout Surface c, inout Surface d) {
    if (s.id == 0xffffffffu || any(picked == s.id)) return;
    if (c.id == 0xffffffffu) c = s;
    else if (d.id == 0xffffffffu) d = s;
}

float3 coarseGradient(Triangle* triangles, uint id) {
    if (id == 0xffffffffu) return 0.f;
    Triangle tri = triangles[id];
    return cross(tri.b-tri.a, tri.c-tri.a);
}

// Give a real extra layer priority over tessellation on one smooth chart.
// Classify in the original orientation, before folding the octahedral normal.
bool independentSheet(Surface s, float3 normal, float origin, float band2) {
    if (s.id == 0xffffffffu || s.d2 > band2) return false;
    if (dot(normal, normalize(s.gradient)) < .99f) return true;
    return abs(dot(normal, ((Triangle*)clip.triangles)[s.id].a) - origin) > .003f * clip.cellSize;
}

// The neighbor page may belong to another slab or to a previous ring turn.
// Sample the shared face directly from the immutable construction grid instead.
// Never depend on the order of work groups, or on which window was resident.
uint2 faceCandidates(float3 p, uint4 known) {
    Grid grid = *((Grid*)clip.grid);
    uint* offsets = (uint*)(clip.grid + 64u);
    uint* refs = offsets + (grid.dims.x * grid.dims.y * grid.dims.z + 1u);
    Triangle* source = (Triangle*)clip.triangles;
    uint first = 0u, count = 0u;
    if ((clip.invalidate & 2u) == 0u && grid.references != 0u) {
        uint3 cell = uint3(clamp((p - grid.lo) * grid.invCell, 0.f, float3(grid.dims - 1u)));
        uint bin = cell.x + grid.dims.x * (cell.y + grid.dims.y * cell.z);
        first = offsets[bin];
        count = offsets[bin + 1u] - first;
    }
    // Bound work even for a bin with millions of references. The coarse
    // distance and the original four sheets always use the full reduction.
    uint stride = max(1u, (count + 63u) / 64u);
    uint bins = (count + stride - 1u) / stride;
    float2 scores = .75f * clip.cellSize * clip.cellSize;
    uint2 ids = 0xffffffffu;
    [loop] for (uint j = 0u; j < bins + grid.giants; ++j) {
        uint id = refs[j < bins ? first + j * stride : grid.references + (j - bins)];
        if (any(known == id) || excluded(id)) continue;
        Surface s = emptySurface(scores.y);
        consider(source[id], id, p, s.d2, s.side, s.id, s.gradient);
        if (s.id == 0xffffffffu) continue;
        if (s.d2 < scores.x) {
            scores = float2(s.d2, scores.x);
            ids = uint2(id, ids.x);
        } else {
            scores.y = s.d2;
            ids.y = id;
        }
    }
    return ids;
}

void recordBrick(uint4* headers, uint slot, uint page, uint lane, int3 brick, Surface first, Surface second, Surface c, Surface d) {
    uint a = first.id, b = second.id;
    if (lane == 0u) {
        lowest = 0xffffffffu;
        highest = 0u;
        mixed = 0u;
        occupiedPairs = 0u;
        admitted[0] = admitted[1] = 0u;
    }
    if (lane < 8u) tiers[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint word = lane >> 5u;
    uint bit = 1u << (lane & 31u);
    float cell2 = clip.cellSize * clip.cellSize;
    float band2 = 1.265625f * cell2;
    bool risk = c.id != 0xffffffffu && c.d2 <= band2;
    uint tier = 0u;
    if (risk) {
        float3 n = normalize(first.gradient);
        float origin = dot(n, ((Triangle*)clip.triangles)[a].a);
        bool distinct = independentSheet(c, n, origin, band2) || independentSheet(d, n, origin, band2);
        tier = (c.d2 <= .5625f * cell2 ? 0u : 2u) + (distinct ? 0u : 1u);
        InterlockedOr(tiers[2u * tier + word], bit);
    }
    // One bit per adjacent x pair. Include any potential child, even
    // when it ultimately loses the second-stage allocation competition.
    if (a != 0xffffffffu || b != 0xffffffffu || risk)
        InterlockedOr(occupiedPairs, 1u << (lane >> 1u));
    if (a != 0xffffffffu) {
        InterlockedMin(lowest, min(a,b));
        InterlockedMax(highest, b == 0xffffffffu ? a : max(a,b));
    }
    GroupMemoryBarrierWithGroupSync();
    if (risk) {
        uint rank = lowerCount(uint2(tiers[2u*tier], tiers[2u*tier + 1u]), lane);
        [unroll] for (uint i = 0; i < 3u; ++i)
            if (i < tier) rank += countbits(tiers[2u*i]) + countbits(tiers[2u*i + 1u]);
        if (rank < min(extraCapacity() >> 3u, maxParents)) InterlockedOr(admitted[word], bit);
    }
    if ((a != 0xffffffffu && a != lowest && a != highest) ||
        (b != 0xffffffffu && b != lowest && b != highest)) InterlockedOr(mixed,1u);
    GroupMemoryBarrierWithGroupSync();
    uint2 extra = uint2(admitted[0], admitted[1]);
    uint base = pageBase(page);
    support[lane] = uint4(a, b, c.id, d.id);
    if ((admitted[word] & bit) != 0u) {
        parents[lowerCount(extra, lane)] = lane;
    }
    GroupMemoryBarrierWithGroupSync();
    uint parentCount = countbits(extra.x) + countbits(extra.y);
    // One additional face probe serves four octants. Only saturated
    // stencils can be missing a fifth candidate at the brick boundary.
    if (lane < 3u * parentCount) {
        uint parent = parents[lane / 3u];
        uint axis = lane % 3u;
        int3 cell = int3(parent, parent>>2u, parent>>4u) & 3;
        int sign = cell[axis] == 0 ? -1 : (cell[axis] == 3 ? 1 : 0);
        uint2 ids = 0xffffffffu;
        if (sign != 0 && support[parent].w != 0xffffffffu) {
            float3 p = float3(brick*4 + cell) + .5f;
            p[axis] += .5f * float(sign);
            ids = faceCandidates(p * clip.cellSize, support[parent]);
        }
        border[lane] = ids;
    }
    GroupMemoryBarrierWithGroupSync();
    // Query a compact stencil once at build time. Each child
    // carries up to two samples not already in the parent's first pair.
    // Rank at the child center but encode relative to the parent so that
    // crossing a subcell boundary never changes the root of a shared sheet.
    uint fineCount = 8u * parentCount;
    Triangle* source = (Triangle*)clip.triangles;
    [loop] for (uint index = lane; index < fineCount; index += 64u) {
        uint parent = parents[index >> 3u];
        int3 cell = int3(parent, parent>>2u, parent>>4u) & 3;
        int3 direction = 2 * (int3(index, index>>1u, index>>2u) & 1) - 1;
        float3 center = (float3(brick*4 + cell) + .5f) * clip.cellSize;
        float3 pos = center + .25f * clip.cellSize * float3(direction);
        uint2 ignore = support[parent].xy;
        Surface x = emptySurface(4.f * clip.cellSize * clip.cellSize), y = x;
        [loop] for (uint k = 0u; k < 8u; ++k) {
            int3 near = cell + direction * (int3(k, k >> 1u, k >> 2u) & 1);
            uint4 ids;
            if (any(uint3(near) >= 4u)) {
                if (countbits(k) != 1u) continue;
                ids = uint4(border[3u * (index >> 3u) + uint(firstbitlow(k))], 0xffffffffu, 0xffffffffu);
            } else ids = support[near.x + 4 * near.y + 16 * near.z];
            [loop] for (uint j = 0u; j < 4u; ++j) {
                uint id = ids[j];
                if (id == 0xffffffffu || any(id == ignore) || id == x.id || id == y.id) continue;
                Surface z = emptySurface(y.d2);
                consider(source[id], id, pos, z.d2, z.side, z.id, z.gradient);
                if (z.id != 0xffffffffu) {
                    if (z.d2 < x.d2) { y = x; x = z; }
                    else y = z;
                }
            }
        }
        uint4 packet = encodePair(x.id, x.gradient, y.id, y.gradient, center, 0.f);
#if OC_SDF_CROSS_SHELL
        // Children never seed the distance sweep. Their first token's
        // bits 27..30 can describe the four individual shell guards
        // without changing the parent or any of the other seven octants.
        packet.x |= crossShellMask(source, ignore, uint2(x.id, y.id), pos) << 27u;
#endif
        ((uint4*)clip.surfaces)[base + 64u + index] = packet;
    }
    if (lane == 0u) {
        // A removal can turn an occupied brick into an empty one. It is
        // safe to skip this brick alone until the next directional sweep.
        uint4 code = uint4(0xffffffffu, 0x11111111u, 0x11111111u, 0x11111111u);
        // Negative polarity keeps an older zero-filled header conservative.
        if (mixed != 0u || any(extra != 0u)) code = uint4(0x80000000u | base, extra, ~occupiedPairs);
        else if (lowest != 0xffffffffu) {
            uint second = highest != lowest ? highest : 0xffffffffu;
            float3 center = float3(brick * 4 + 2) * clip.cellSize;
            Triangle* triangles = (Triangle*)clip.triangles;
            code = encodePair(lowest, coarseGradient(triangles, lowest),
                              second, coarseGradient(triangles, second), center, 7.f);
        }
        headers[slot] = code;
    }
}

// Empty boxes extend in the signed direction of each axis. Fold rows
// with an intersection in the prior axes and a union in the new axis.
groupshared uint3 priorLine[48];
void accumulateEmpty(uint3 group, uint lane) {
    uint axis = clip.axis - 4u;
    uint n = clip.cells >> 2u;
    uint4* headers = (uint4*)((uint*)clip.pages + n*n*n);
    uint index = axis == 0u ? lane + n*(group.x + n*group.y) :
                 axis == 1u ? group.x + n*(lane + n*group.y) : group.x + n*(group.y + n*lane);
    bool empty = false;
    if (lane < n) {
        uint4 code = headers[index];
        empty = code.x == 0xffffffffu;
        priorLine[lane] = !empty ? uint3(0) : axis == 0u ? uint3(15) : code.yzw;
    }
    AllMemoryBarrierWithGroupSync();
    if (!empty) return;
    uint3 packed = 0u;
    uint channels = 1u << axis;
    uint3 along = uint3(axis == 0u, axis == 1u, axis == 2u);
    [loop] for (uint k = 0u; k < channels*2u; ++k) {
        uint shift = (k & (channels - 1u))*4u;
        uint3 sizes = 15u, best = 1u;
        uint score = 0u;
        uint idx = lane;
        [loop] for (uint i = 1u; i <= min(n,15u); ++i) {
            uint3 prev = (priorLine[idx] >> shift) & 15u;
            if (prev.x == 0u) break;
            sizes = min(sizes, prev);
            uint3 span = select(along != 0u, uint3(i), sizes);
            uint measure = span.x * span.y * span.z * min(span.x,min(span.y,span.z));
            if (measure > score) {
                score = measure;
                best = span;
            }
            idx += k < channels ? 1u : n-1u;
            idx = min(idx,idx-n);
        }
        packed |= best << (k * 4u);
    }
    headers[index].yzw = packed;
}

[shader("compute")]
[numthreads(4, 4, 4)]
void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    if (clip.axis == 7u) {
        seedPartition(group.x, lane);
        return;
    }
    if (clip.axis >= 4u) {
        accumulateEmpty(group, lane);
        return;
    }
    if (clip.axis == 3u) {
        bakePatch(clip.first + group.x * 64u + lane);
        return;
    }
    bool refresh = (clip.invalidate & 1u) != 0u;
    bool outliersOnly = (clip.invalidate & 2u) != 0u;
    int3 brick = clip.lower + int3(group) - (refresh ? 0 : 2);
    uint3 dims = clip.bricks * 4u + 16u;
    uint3 coord = group * 4u + local;
    uint index = coord.x + dims.x * (coord.y + dims.y * coord.z);
    uint3 relative = refresh ? group : group - 2u;
    int n = int(clip.cells / 4u);
    uint3 ring = uint3(abs(brick)) % uint(n);
    ring = select((brick < 0) & (ring != 0u), uint(n) - ring, ring);
    uint slot = ring.x + uint(n) * (ring.y + uint(n) * ring.z);
    if (refresh || (all(brick >= clip.retainedLo) && all(brick < clip.retainedHi))) {
        uint old = ((uint*)clip.pages)[slot];
        if (old == 0xffffffffu) {
            if (!refresh) ((uint*)clip.scratch)[index] = 0x40000000u;
            return;
        }
        uint4 cached = ((uint4*)clip.surfaces)[pageBase(old) + lane];
        bool valid = true;
        if (refresh) {
            if (lane == 0u) invalidated = 0u;
            GroupMemoryBarrierWithGroupSync();
            uint mask = (clip.invalidate & 4u) != 0u ? 0x001fffffu : 0x07ffffffu;
            if ((cached.x != 0xffffffffu && excluded(cached.x & mask)) ||
                (cached.z != 0xffffffffu && excluded(cached.z & mask))) InterlockedOr(invalidated, 1u);
            // A detached mesh may own only a supplemental sample.
            uint4 header = ((uint4*)((uint*)clip.pages + uint(n*n*n)))[slot];
            if (header.x == (0x80000000u | pageBase(old)) &&
                any(header.yz != 0u)) {
                uint count = 8u * (countbits(header.y) + countbits(header.z));
                [loop] for (uint i = lane; i < count; i += 64u) {
                    uint4 tail = ((uint4*)clip.surfaces)[pageBase(old) + 64u + i];
                    if ((tail.x != 0xffffffffu && excluded(tail.x & mask)) ||
                        (tail.z != 0xffffffffu && excluded(tail.z & mask)))
                        InterlockedOr(invalidated, 1u);
                }
            }
            AllMemoryBarrierWithGroupSync();
            valid = invalidated == 0u;
        }
        if (valid) {
            if (!refresh) ((uint*)clip.scratch)[index] = cached.x == 0xffffffffu ? 0x40000000u : 2u * (cached.x >> 27u);
            return;
        }
    }
    uint4* headers = (uint4*)((uint*)clip.pages + uint(n * n * n));
    uint page = 0xffffffffu, split = 0u;
    if (all(relative < clip.bricks)) {
        uint j = relative.x + clip.bricks.x * (relative.y + clip.bricks.y * relative.z);
        uint job = ((uint*)clip.jobs)[clip.first + j];
        if (job != 0xffffffffu) {
            split = job >> 17u;
            page = job & 0x1ffffu;
        }
        if (lane == 0u && !refresh) {
            ((uint*)clip.pages)[slot] = page;
        }
        // The first/last sample centers lie half a voxel inside this brick.
        // Their 1.5-voxel band fits the one-voxel expansion tested by
        // ClipResidency. Halo bricks have no residency information.
        if (page == 0xffffffffu) {
            if (!refresh && lane == 0u) headers[slot] = uint4(0xffffffffu, 0u, 0xffffffffu, 0u);
            if (!refresh) ((uint*)clip.scratch)[index] = 0x40000000u;
            return;
        }
    }
    float3 p = (float3(brick * 4 + int3(local)) + .5f) * clip.cellSize;
    float cell2 = clip.cellSize * clip.cellSize;
    // The exact narrow band extends half a cell beyond the surface records.
    // Mid- and far-field distances are computed separately by propagation.
    Surface nearest = emptySurface(2.25f * cell2), other = nearest, third = nearest, fourth = nearest;
    Grid grid = *((Grid*)clip.grid);
    uint* offsets = (uint*)(clip.grid + 64u);
    uint* refs = offsets + (grid.dims.x * grid.dims.y * grid.dims.z + 1u);
    Triangle* triangles = (Triangle*)clip.triangles;
    [loop] for (uint j = 0u; j < grid.giants; ++j)
        samplePair(triangles, refs[grid.references + j], p, nearest, other, third, fourth);
    float3 brickLo = (float3(brick * 4) - 1.f) * clip.cellSize;
    float3 brickHi = (float3(brick * 4) + 5.f) * clip.cellSize;
    if (!outliersOnly && grid.references != 0u && all(brickHi >= grid.lo) && all(brickLo <= grid.hi)) {
        float3 limit = float3(grid.dims - 1u);
        uint3 groupFirst = uint3(clamp((brickLo - grid.lo) * grid.invCell - .00025f, 0.f, limit));
        uint3 groupLast = uint3(clamp((brickHi - grid.lo) * grid.invCell + .00025f, 0.f, limit));
        uint count = 0u;
        [loop] for (uint z = groupFirst.z; z <= groupLast.z; ++z)
        [loop] for (uint y = groupFirst.y; y <= groupLast.y; ++y) {
            uint row = grid.dims.x * (y + grid.dims.y * z);
            count += offsets[row + groupLast.x + 1u] - offsets[row + groupFirst.x];
        }
        if (count > 192u) {
            uint4 winner;
            if (split != 0u) winner = mergeWinners(grid, split - 1u, lane);
            else winner = denseWinner(grid, offsets, refs, triangles, brick, groupFirst, groupLast, lane, 0u, 1u);
            if (winner.x != 0xffffffffu) samplePair(triangles, winner.x, p, nearest, other, third, fourth);
            if (winner.y != 0xffffffffu) samplePair(triangles, winner.y, p, nearest, other, third, fourth);
            if (winner.z != 0xffffffffu) samplePair(triangles, winner.z, p, nearest, other, third, fourth);
            if (winner.w != 0xffffffffu) samplePair(triangles, winner.w, p, nearest, other, third, fourth);
        } else {
            uint3 first = uint3(clamp((p - 1.5f * clip.cellSize - grid.lo) * grid.invCell - .00025f, 0.f, limit));
            uint3 last = uint3(clamp((p + 1.5f * clip.cellSize - grid.lo) * grid.invCell + .00025f, 0.f, limit));
            [loop] for (uint z = first.z; z <= last.z; ++z)
            [loop] for (uint y = first.y; y <= last.y; ++y) {
                uint row = grid.dims.x * (y + grid.dims.y * z);
                uint end = offsets[row + last.x + 1u];
                [loop] for (uint k = offsets[row + first.x]; k < end; ++k)
                    samplePair(triangles, refs[k], p, nearest, other, third, fourth);
            }
        }
    }
    // Cache the unsigned seed (0..24 sixteenths) in the primary token.
    // The EDT uses its low bit as padding, independent of the sheet side.
    uint q = uint(round(sqrt(nearest.d2) * (16.f / clip.cellSize)));
    if (!refresh) ((uint*)clip.scratch)[index] = nearest.id == 0xffffffffu ? 0x40000000u : q * 2u;
    if (page != 0xffffffffu) {
        Surface first = nearest, runnerUp = other;
        selectSheets(p, nearest, other, third, fourth);
        Surface c = emptySurface(2.25f * cell2), d = c;
        if (third.id != 0xffffffffu && third.d2 <= 1.265625f * cell2) {
            uint2 picked = uint2(nearest.id, other.id);
            reserveSheet(first, picked, c, d);
            reserveSheet(runnerUp, picked, c, d);
            reserveSheet(third, picked, c, d);
            reserveSheet(fourth, picked, c, d);
        }
        recordBrick(headers, slot, page, lane, brick, nearest, other, c, d);
        uint4 value = encodePair(nearest.id, nearest.gradient, other.id, other.gradient, p, 2.75f);
        value.x |= q << 27u;
        ((uint4*)clip.surfaces)[pageBase(page) + lane] = value;
    }
}
