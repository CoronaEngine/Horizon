// Seed one 4^3 brick per group. The halo extends beyond the requested
// window so results depend on the world sample, not the camera history.
struct ClipPush {
    uint64_t grid, triangles, jobs, pages, surfaces, scratch;
    int3 lower;
    uint first;
    uint3 bricks;
    uint cells;
    float cellSize;
    uint textureIndex, axis, pad;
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

float edgeDistance2(float3 delta, float3 edge, out float t) {
    t = saturate(dot(delta, edge) / dot(edge, edge));
    float3 v = delta - edge * t;
    return dot(v, v);
}

// The closest point is either the orthogonal projection or on an edge.
// Save the first two vertex weights, as expected by the tracing ABI.
void consider(Triangle tri, float3 p, inout float best2, inout float side,
              inout uint2 ids, inout float2 bary) {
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
    if (min(min(w.x, w.y), c) < 0.f) {
        float t;
        d2 = edgeDistance2(ap, ab, t);
        w = float2(1.f - t, t);
        float d = edgeDistance2(ap, ac, t);
        if (d < d2) {
            d2 = d;
            w = float2(1.f - t, 0.f);
        }
        d = edgeDistance2(p - tri.b, tri.c - tri.b, t);
        if (d < d2) {
            d2 = d;
            w = float2(0.f, 1.f - t);
        }
    }
    if (d2 < best2) {
        best2 = d2;
        side = height < 0.f ? -1.f : 1.f;
        ids = uint2(tri.instance, tri.primitive);
        bary = w;
    }
}


// Dense bins can contain tens of thousands of tiny faces. Let the whole
// group share that work instead of serially scanning a bin in each lane.
groupshared uint scores[64], owners[64];

uint denseWinner(Grid grid, uint* offsets, uint* refs, Triangle* triangles,
                 int3 brick, uint3 first, uint3 last, uint lane) {
    float cell = clip.cellSize;
    float limit2 = 2.25f * cell * cell;
    float3 base = (float3(brick * 4) + .5f) * cell;
    scores[lane] = asuint(limit2);
    owners[lane] = 0xffffffffu;
    GroupMemoryBarrierWithGroupSync();
    // First reduce exact squared distances. Then reduce ties by source
    // reference. Using two 32-bit operations avoids requiring 64-bit atomics.
    [loop] for (uint pass = 0u; pass < 2u; ++pass) {
        [loop] for (uint z = first.z; z <= last.z; ++z)
        [loop] for (uint y = first.y; y <= last.y; ++y) {
            uint row = grid.dims.x * (y + grid.dims.y * z);
            uint end = offsets[row + last.x + 1u];
            [loop] for (uint k = offsets[row + first.x] + lane; k < end; k += 64u) {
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
                    uint2 ids = uint2(0xffffffffu);
                    float2 bary = float2(0.f);
                    consider(t, p, d2, side, ids, bary);
                    if (d2 >= limit2) continue;
                    if (pass == 0u) InterlockedMin(scores[targetCell], asuint(d2));
                    else if (asuint(d2) == scores[targetCell]) InterlockedMin(owners[targetCell], k);
                }
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    return owners[lane];
}

[shader("compute")]
[numthreads(4, 4, 4)]
void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    int3 brick = clip.lower + int3(group) - 2;
    uint3 dims = clip.bricks * 4u + 16u;
    uint3 coord = group * 4u + local;
    uint index = coord.x + dims.x * (coord.y + dims.y * coord.z);
    uint3 relative = group - 2u;
    uint page = 0xffffffffu;
    if (all(relative < clip.bricks)) {
        uint j = relative.x + clip.bricks.x * (relative.y + clip.bricks.y * relative.z);
        page = ((uint4*)clip.jobs)[clip.first + j].w;
        if (lane == 0u) {
            int n = int(clip.cells / 4u);
            uint3 ring = uint3((brick % n + n) % n);
            ((uint*)clip.pages)[ring.x + uint(n) * (ring.y + uint(n) * ring.z)] = page;
        }
        // The first/last sample centers lie half a voxel inside this brick.
        // Their 1.5-voxel band fits the one-voxel expansion tested by
        // ClipResidency. Halo bricks have no residency information.
        if (page == 0xffffffffu) {
            ((uint*)clip.scratch)[index] = 0x40000000u;
            return;
        }
    }
    float3 p = (float3(brick * 4 + int3(local)) + .5f) * clip.cellSize;
    float cell2 = clip.cellSize * clip.cellSize;
    // The exact narrow band extends half a cell beyond the surface records.
    // Mid- and far-field distances are computed separately by propagation.
    float best2 = 2.25f * cell2, side = 1.f;
    uint2 ids = uint2(0xffffffffu);
    float2 bary = float2(0.f);
    Grid grid = *((Grid*)clip.grid);
    uint* offsets = (uint*)(clip.grid + 64u);
    uint* refs = offsets + (grid.dims.x * grid.dims.y * grid.dims.z + 1u);
    Triangle* triangles = (Triangle*)clip.triangles;
    [loop] for (uint j = 0u; j < grid.giants; ++j)
        consider(triangles[refs[grid.references + j]], p, best2, side, ids, bary);
    float3 brickLo = (float3(brick * 4) - 1.f) * clip.cellSize;
    float3 brickHi = (float3(brick * 4) + 5.f) * clip.cellSize;
    if (grid.references != 0u && all(brickHi >= grid.lo) && all(brickLo <= grid.hi)) {
        float3 limit = float3(grid.dims - 1u);
        uint3 groupFirst = uint3(clamp((brickLo - grid.lo) * grid.invCell - .00025f, 0.f, limit));
        uint3 groupLast = uint3(clamp((brickHi - grid.lo) * grid.invCell + .00025f, 0.f, limit));
        uint count = 0u;
        [loop] for (uint z = groupFirst.z; z <= groupLast.z; ++z)
        [loop] for (uint y = groupFirst.y; y <= groupLast.y; ++y) {
            uint row = grid.dims.x * (y + grid.dims.y * z);
            count += offsets[row + groupLast.x + 1u] - offsets[row + groupFirst.x];
        }
        if (count > 768u) {
            uint winner = denseWinner(grid, offsets, refs, triangles, brick, groupFirst, groupLast, lane);
            if (winner != 0xffffffffu)
                consider(triangles[refs[winner]], p, best2, side, ids, bary);
        } else {
            uint3 first = uint3(clamp((p - 1.5f * clip.cellSize - grid.lo) * grid.invCell - .00025f, 0.f, limit));
            uint3 last = uint3(clamp((p + 1.5f * clip.cellSize - grid.lo) * grid.invCell + .00025f, 0.f, limit));
            [loop] for (uint z = first.z; z <= last.z; ++z)
            [loop] for (uint y = first.y; y <= last.y; ++y) {
                uint row = grid.dims.x * (y + grid.dims.y * z);
                uint end = offsets[row + last.x + 1u];
                [loop] for (uint k = offsets[row + first.x]; k < end; ++k)
                    consider(triangles[refs[k]], p, best2, side, ids, bary);
            }
        }
    }
    // Upper bits track squared grid distance to the nearest seed, low
    // bits preserve its magnitude and signed side under integer minima.
    uint q = uint(round(sqrt(best2) * (16.f / clip.cellSize)));
    ((uint*)clip.scratch)[index] = ids.x == 0xffffffffu ? 0x40000000u : (2u * q + uint(side < 0.f));

    if (page != 0xffffffffu) {
        uint* record = (uint*)clip.surfaces + 3u * (64u * page + lane);
        uint2 w = uint2(saturate(bary) * 65535.f + .5f);
        record[0] = best2 <= cell2 ? ids.x : 0xffffffffu;
        record[1] = ids.y;
        record[2] = w.x | (min(w.y, 65535u - w.x) << 16u);
    }
}
