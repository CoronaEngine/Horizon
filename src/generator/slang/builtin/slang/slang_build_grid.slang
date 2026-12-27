// One immutable local distance field per changed pose. The 16-word header
// precedes a directory of sparse 4^3 pages, signed distance/owner samples, three float4
// surface rows per primitive and one bounded queue of large primitive IDs.
struct BuildGrid {
    uint64_t vertices, indices, grid;
    uint vertexCount, count, vertexStride, indexStride;
    uint side, triangles, passIndex, first;
};
[[vk::push_constant]] ConstantBuffer<BuildGrid> pc;
groupshared uint scratch[6];

uint ordered(float x) {
    uint u = asuint(x);
    return (u >> 31u) != 0u ? ~u : u ^ 0x80000000u;
}

float unorderedFloat(uint u) {
    return asfloat((u >> 31u) != 0u ? u ^ 0x80000000u : ~u);
}

float3 position(BuildGrid job, uint i) {
    float* p = (float*)job.vertices + job.vertexStride * i;
    return float3(p[0], p[1], p[2]);
}

void snapshot(BuildGrid job, uint lane, uint id, uint* words) {
    if (lane < 6u) scratch[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (id < job.count) {
        uint* tri = (uint*)job.indices + id * job.indexStride;
        uint3 v = uint3(tri[0], tri[1], tri[2]);
        float3 a = 0.f, b = 0.f, c = 0.f;
        bool valid = all(v < job.vertexCount) && all(v != v.yzx);
        if (valid) {
            a = position(job, v.x);
            b = position(job, v.y);
            c = position(job, v.z);
            valid = all(isfinite(a)) && all(isfinite(b)) && all(isfinite(c));
            if (!valid) a = b = c = 0.f;
        }
        float4* mesh = (float4*)(words + job.triangles + 12u * id);
        mesh[0] = float4(a, 0.f);
        mesh[1] = float4(b, 0.f);
        mesh[2] = float4(c, 0.f);
        if (valid) {
            float3 lo = min(a, min(b, c)), hi = max(a, max(b, c));
            [unroll] for (uint i = 0; i < 3u; ++i) {
                InterlockedMax(scratch[i], ordered(-lo[i]));
                InterlockedMax(scratch[3u + i], ordered(hi[i]));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane < 6u) InterlockedMax(words[8u + lane], scratch[lane]);
}

// A narrow band in voxel units. The outer samples support finding roots
// between centers and accepting thin surfaces without dilating the mesh.
static const float band = 1.015625f;

struct Field {
    float3 low;
    float invCell;
    uint3 dims;
    uint offset;
};

uint3 fitField(float3 extent, float longest, uint side, out float cell) {
    cell = max(1.e-8f, longest / float(side - 3u));
    return min(uint3(side), uint3(ceil(extent * (1.f / cell))) + 3u);
}

uint volume(uint3 dims) {
    uint3 padded = (dims + 3u) & ~3u;
    return padded.x * padded.y * padded.z;
}

Field makeField(BuildGrid job, uint* words, uint id) {
    Field field;
    float3 low, high;
    [unroll] for (uint k = 0; k < 3; ++k) {
        low[k] = -unorderedFloat(words[8u + k]);
        high[k] = unorderedFloat(words[11u + k]);
    }
    // If every input face was invalid, expose an empty, finite field.
    if (words[8] == 0u || !all(isfinite(high - low))) low = high = 0.f;
    float3 extent = high - low;
    float longest = max(extent.x, max(extent.y, extent.z));
    uint side = job.side / 4u;
    field.offset = 16u + side * side * side;
    uint capacity = job.triangles - field.offset;
    float cell;
    field.dims = fitField(extent, longest, job.side, cell);
    // Long, thin meshes usually fit at full resolution. The allocation
    // always holds a half-side cube. For a rounder pose, keep that safe
    // lower bound and approach the largest fitting grid in four probes.
    if (volume(field.dims) > capacity) {
        uint lower = job.side / 2u, upper = job.side;
        [unroll] for (uint probe = 0u; probe < 4u; ++probe) {
            uint mid = (lower + upper) / 2u;
            float unused;
            if (volume(fitField(extent, longest, mid, unused)) <= capacity) lower = mid;
            else upper = mid;
        }
        field.dims = fitField(extent, longest, lower, cell);
    }
    field.low = low;
    field.invCell = longest > 0.f ? 1.f / cell : 0.f;
    if (id == 0u) {
        // Center the first surface sample at the local lower bound.
        float3 origin = low - 1.5f * cell;
        words[0] = asuint(origin.x);
        words[1] = asuint(origin.y);
        words[2] = asuint(origin.z);
        words[3] = asuint(cell);
        words[4] = field.dims.x;
        words[5] = field.dims.y;
        words[6] = field.dims.z;
        words[7] = job.triangles;
    }
    return field;
}

// Page allocation and rasterization are separate dispatches. Only the
// winning thread clears the newly reserved 4^3 block. No spinning or GPU
// readback is needed, and pages from the previous pose remain immutable.
void reservePages(BuildGrid job, uint id, uint* words) {
    Field field = makeField(job, words, id);
    float4* points = (float4*)(words + job.triangles + 12u * id);
    float3 a = points[0].xyz;
    float3 b = points[1].xyz;
    float3 c = points[2].xyz;
    if (all(a == b) || all(a == c) || all(b == c)) return;
    float3 lo = (min(a,min(b,c)) - field.low) * field.invCell + 1.f;
    float3 hi = (max(a,max(b,c)) - field.low) * field.invCell + 1.f;
    uint3 first = uint3(max(0.f, ceil(lo - band - .001f))) >> 2;
    uint3 last = uint3(min(float3(field.dims - 1u), floor(hi + band + .001f))) >> 2;
    uint3 dims = (field.dims + 3u) >> 2;
    [loop] for (uint z = first.z; z <= last.z; ++z)
        [loop] for (uint y = first.y; y <= last.y; ++y)
            [loop] for (uint x = first.x; x <= last.x; ++x) {
                uint at = 16u + x + dims.x * (y + dims.y * z);
                uint prior;
                InterlockedCompareExchange(words[at], 0u, 1u, prior);
                if (prior != 0u) continue;
                uint offset;
                InterlockedAdd(words[15], 64u, offset);
                uint page = field.offset + offset;
                [unroll] for (uint j = 0u; j < 16u; ++j)
                    ((uint4*)(words + page))[j] = 0u;
                InterlockedExchange(words[at], page, prior);
            }
}

// The reservation dispatch has already fitted the field. Reuse its scale
// and the original minimum to avoid both the volume search and cancellation
// when a small mesh is located far from its local origin.
Field poseField(uint* words) {
    Field field;
    field.dims = uint3(words[4], words[5], words[6]);
    bool empty = all(field.dims == 3u);
    field.low = empty ? 0.f : -float3(unorderedFloat(words[8]), unorderedFloat(words[9]), unorderedFloat(words[10]));
    field.invCell = empty ? 0.f : 1.f / asfloat(words[3]);
    field.offset = 0u;
    return field;
}

// Integer coordinates are sample centers. Use relative edge vectors even
// for tiny faces attached to a mesh spanning the entire volume.
struct Seed {
    float3 a, ab, ac;
    float3 normal, gradB, gradC;
    float3 invLength2;
};

bool makeSeed(float3 a, float3 ab, float3 ac, out Seed s) {
    s.a = a;
    s.ab = ab;
    s.ac = ac;
    float3 n = cross(ab, ac);
    float area2 = dot(n, n);
    if (!(area2 > 1.e-30f) || !isfinite(area2)) return false;
    float invArea = rsqrt(area2);
    s.normal = n * invArea;
    s.gradB = cross(ac, s.normal) * invArea;
    s.gradC = cross(s.normal, ab) * invArea;
    float3 bc = ac - ab;
    s.invLength2 = 1.f / float3(dot(ab, ab), dot(ac, ac), dot(bc, bc));
    return true;
}

// Replace the temporary snapshot in place. The field stores the surface
// identity, these rows recover continuous coordinates in object space.
void writeSurface(float4* rows, Seed s, float3 vertex, float invCell) {
    float3 ga = -(s.gradB + s.gradC) * invCell;
    float3 gb = s.gradB * invCell;
    rows[0] = float4(s.normal, -dot(s.normal, vertex));
    rows[1] = float4(ga, 1.f - dot(ga, vertex));
    rows[2] = float4(gb, -dot(gb, vertex));
}

float edgeDistance(float3 p, float3 edge, float invLength2) {
    float3 v = p - edge * saturate(dot(p, edge) * invLength2);
    return dot(v, v);
}

void splat(uint* words, Field field, Seed s, uint id, uint3 cell) {
    float3 p = float3(cell) - s.a;
    float height = dot(p, s.normal);
    if (abs(height) > band) return;
    float b = dot(p, s.gradB), c = dot(p, s.gradC);
    float d2 = height * height;
    if (min(min(b, c), 1.f - b - c) < 0.f) {
        float u = edgeDistance(p, s.ab, s.invLength2.x);
        float v = edgeDistance(p, s.ac, s.invLength2.y);
        float w = edgeDistance(p - s.ab, s.ac - s.ab, s.invLength2.z);
        d2 = min(u, min(v, w));
        if (d2 > band * band) return;
    }
    // One atomic selects both distance and owner. Empty is zero, smaller
    // distances win, then the lower original primitive ID wins any tie.
    uint q = uint(round(sqrt(d2) * 64.f));
    uint record = ((127u - min(q, 126u)) << 25u) |
                  ((0xffffffu - id) << 1u) | uint(height < 0.f);
    uint3 dims = (field.dims + 3u) >> 2;
    uint3 bpos = cell >> 2;
    uint page = words[16u + bpos.x + dims.x * (bpos.y + dims.y * bpos.z)];
    if (page == 0u) return;
    uint slot = (cell.x & 3u) + 4u*(cell.y & 3u) + 16u*(cell.z & 3u);
    InterlockedMax(words[page + slot], record);
}

// A single thread usually touches only a handful of samples. Large faces
// are queued once for group-parallel processing in the next dispatch.
void seedFace(BuildGrid job, uint id, uint* words, uint* queue) {
    Field field = poseField(words);
    float4* rows = (float4*)(words + job.triangles + 12u * id);
    float3 vertex = rows[0].xyz;
    float3 a = (vertex - field.low) * field.invCell + 1.f;
    float3 ab = (rows[1].xyz - vertex) * field.invCell;
    float3 ac = (rows[2].xyz - vertex) * field.invCell;
    Seed s;
    if (!makeSeed(a, ab, ac, s)) return;
    float3 lo = a + min(0.f, min(ab, ac)), hi = a + max(0.f, max(ab, ac));
    uint3 first = uint3(max(0.f, ceil(lo - band)));
    uint3 last = uint3(min(float3(field.dims - 1u), floor(hi + band)));
    uint3 width = last - first + 1u;
    if (width.x * width.y * width.z > 128u) {
        uint slot;
        InterlockedAdd(words[14], 1u, slot);
        queue[slot] = id;
        return;
    }
    writeSurface(rows, s, vertex, field.invCell);
    // One loop keeps lanes with differently shaped footprints together.
    uint3 cell = first;
    [loop] for (uint i = 0u; i < width.x * width.y * width.z; ++i) {
        splat(words, field, s, id, cell);
        bool row = cell.x == last.x;
        bool slice = row && cell.y == last.y;
        cell = uint3(row ? first.x : cell.x + 1u, slice ? first.y : cell.y + uint(row), cell.z + uint(slice));
    }
}

// Project the band along the dominant axis. Even for an oblique face
// spanning an entire grid there are at most four samples per column.
void seedLarge(BuildGrid job, uint lane, uint group, uint* words, uint* queue) {
    uint groups = min(job.count, 128u);
    if (group >= min(groups, words[14])) return;
    Field field = poseField(words);
    [loop] for (uint slot = group; slot < words[14]; slot += groups) {
        uint id = queue[slot];
        float4* rows = (float4*)(words + job.triangles + 12u * id);
        float3 vertex = rows[0].xyz;
        float3 a = (vertex - field.low) * field.invCell + 1.f;
        float3 ab = (rows[1].xyz - vertex) * field.invCell;
        float3 ac = (rows[2].xyz - vertex) * field.invCell;
        Seed s;
        // Only valid faces are queued. Finish all reads before publishing
        // the new surface mapping over this face's temporary positions.
        makeSeed(a, ab, ac, s);
        AllMemoryBarrierWithGroupSync();
        if (lane == 0u) writeSurface(rows, s, vertex, field.invCell);
        float3 lo = a + min(0.f, min(ab, ac)), hi = a + max(0.f, max(ab, ac));
        uint3 first = uint3(max(0.f, ceil(lo - band)));
        uint3 last = uint3(min(float3(field.dims - 1u), floor(hi + band)));
        float3 n = abs(s.normal);
        uint w = n.x > n.y ? (n.x > n.z ? 0u : 2u) : (n.y > n.z ? 1u : 2u);
        uint u = (w + 1u) % 3u, v = (w + 2u) % 3u;
        uint width = last[u] - first[u] + 1u;
        uint columns = width * (last[v] - first[v] + 1u);
        float radius = band / n[w];
        [loop] for (uint i = lane; i < columns; i += 128u) {
            uint3 cell = 0u;
            cell[u] = first[u] + i % width;
            cell[v] = first[v] + i / width;
            float h = a[w] - (s.normal[u] * (float(cell[u]) - a[u]) +
                              s.normal[v] * (float(cell[v]) - a[v])) / s.normal[w];
            int z0 = max(int(first[w]), int(ceil(h - radius - .0001f)));
            int z1 = min(int(last[w]), int(floor(h + radius + .0001f)));
            [loop] for (int z = z0; z <= z1; ++z) {
                cell[w] = uint(z);
                splat(words, field, s, id, cell);
            }
        }
    }
}

struct ForwardInstance {
    uint64_t grid;
    uint instance, pad;
    float4 x, y, z;
};
groupshared float3 objLo[32], objHi[32];

// For each group of 32 instances, encode a pair of
// prefix/suffix masks for each of the 32 slabs on each world axis. A ray
// segment can conservatively reject an instance with six mask reads.
void coarseBins(uint group, uint lane, uint* words) {
    uint first = pc.first + group * 32u;
    uint count = min(32u, pc.count - first);
    if (lane < count) {
        ForwardInstance obj = ((ForwardInstance*)pc.vertices)[first + lane];
        uint* header = (uint*)obj.grid;
        float3 lo = float3(asfloat(header[0]), asfloat(header[1]), asfloat(header[2]));
        float3 halfSize = .5f * asfloat(header[3]) * float3(header[4], header[5], header[6]);
        float4 p = float4(lo + halfSize, 1.f);
        float3 center = float3(dot(p,obj.x), dot(p,obj.y), dot(p,obj.z));
        float3 radius = float3(dot(halfSize, abs(obj.x.xyz)), dot(halfSize, abs(obj.y.xyz)),
                               dot(halfSize, abs(obj.z.xyz)));
        radius += 1.e-5f * max(1.f, abs(center) + radius);
        objLo[lane] = center - radius;
        objHi[lane] = center + radius;
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane >= 96u) return;
    uint axis = lane / 32u, binId = lane % 32u;
    float lo = objLo[0][axis], hi = objHi[0][axis];
    for (uint j = 1; j < count; ++j) {
        lo = min(lo, objLo[j][axis]);
        hi = max(hi, objHi[j][axis]);
    }
    uint* block = words + (first / 32u) * 208u;
    float invWidth = 32.f / (hi - lo);
    if (binId == 0u) {
        block[axis] = asuint(lo);
        block[axis + 4u] = asuint(hi);
        block[axis + 8u] = asuint(invWidth);
    }
    uint starts = 0u, ends = 0u;
    for (uint j = 0; j < count; ++j) {
        // Quantize in the same direction as the ray. Reconstructing the
        // last endpoint as lo + 32 * width can lose a distant small object.
        uint firstSlab = uint(clamp((objLo[j][axis] - lo) * invWidth - .001f, 0.f, 31.f));
        uint lastSlab = uint(clamp((objHi[j][axis] - lo) * invWidth + .001f, 0.f, 31.f));
        if (firstSlab <= binId) starts |= 1u << j;
        if (lastSlab >= binId) ends |= 1u << j;
    }
    block[16u + lane] = starts;
    block[112u + lane] = ends;
}

[shader("compute")]
[numthreads(128,1,1)]
void main(uint3 index : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    if (pc.passIndex == 5u) {
        coarseBins(index.x / 128u, lane, (uint*)pc.grid);
        return;
    }
    // The command owns this address table. One Y row per independent pose.
    BuildGrid job = ((BuildGrid*)pc.vertices)[index.y];
    uint* words = (uint*)job.grid;
    if (pc.passIndex == 6u) {
        // The host dispatches up to 32 groups of 128 lanes per mesh.
        for (uint i = index.x; i < 16u + job.side * job.side * job.side / 64u; i += 4096u) words[i] = 0u;
        return;
    }
    uint id = index.x + pc.first;
    if (pc.passIndex == 0u) {
        snapshot(job, lane, id, words);
        return;
    }
    if (pc.passIndex == 3u) {
        if (id < job.count) reservePages(job, id, words);
        return;
    }
    uint* queue = words + job.triangles + 12u * job.count;
    if (pc.passIndex == 1u) {
        if (id < job.count) seedFace(job, id, words, queue);
    } else if (pc.passIndex == 2u) {
        seedLarge(job, lane, id / 128u, words, queue);
    }
}
