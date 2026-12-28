// One immutable local distance field per changed pose. The 16-word header
// precedes a directory of 4^3 pages, primary and sparse secondary samples,
// three float4 surface rows per primitive and a bounded queue of wide faces.
struct BuildGrid {
    uint64_t vertices, indices, grid;
    uint vertexCount, count, vertexStride, indexStride;
    uint side, triangles, passIndex, first;
    uint64_t previous;
    uint total, changed;
    float3 lower, upper;
};
[[vk::push_constant]] ConstantBuffer<BuildGrid> pc;
groupshared uint scratch[6];
groupshared uint publishedPages[128];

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

bool loadFace(BuildGrid job, uint id, out float3 a, out float3 b, out float3 c) {
    uint* tri = (uint*)job.indices + id * job.indexStride;
    uint3 v = uint3(tri[0], tri[1], tri[2]);
    a = b = c = 0.f;
    bool valid = all(v < job.vertexCount) && all(v != v.yzx);
    if (valid) {
        a = position(job, v.x);
        b = position(job, v.y);
        c = position(job, v.z);
        valid = all(isfinite(a)) && all(isfinite(b)) && all(isfinite(c));
        if (!valid) a = b = c = 0.f;
    }
    return valid;
}

// Only internal grid storage is 16-byte aligned. Input vertex and
// index streams can use any supported word-aligned stride and offset.
void snapshot(BuildGrid job, uint lane, uint id, uint* words) {
    if (lane < 6u) scratch[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (id < job.count) {
        float3 a, b, c;
        bool valid = loadFace(job, id, a, b, c);
        float4* mesh = (float4*)(words + job.triangles + 12u * (job.first + id));
        storeAligned<16>(mesh, float4(a, 0.f));
        storeAligned<16>(mesh + 1u, float4(b, 0.f));
        storeAligned<16>(mesh + 2u, float4(c, 0.f));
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
    uint layers;
};

uint3 fitField(float3 extent, float longest, uint side, out float cell) {
    cell = max(1.e-8f, longest / float(side - 3u));
    return min(uint3(side), uint3(ceil(extent * (1.f / cell))) + 3u);
}

uint volume(uint3 dims) {
    uint3 padded = (dims + 3u) & ~3u;
    return padded.x * padded.y * padded.z;
}

uint flagOffset(BuildGrid job) {
    return 16u + job.side * job.side * job.side / 64u;
}

uint pageOffset(BuildGrid job) {
    uint flags = flagOffset(job);
    return job.passIndex == 0u ? flags : flags + ((flags - 16u + 127u) / 128u) * 4u;
}

// The surface table follows a fixed 64:16 split of the sample allocation.
uint layerOffset(BuildGrid job, uint offset) {
    return offset + ((job.triangles - offset) / 5u) * 4u;
}

Field makeField(BuildGrid job, uint* words, uint id) {
    Field field;
    float3 low = job.lower, high = job.upper;
    if (job.passIndex == 0u) {
        [unroll] for (uint k = 0; k < 3; ++k) {
            low[k] = -unorderedFloat(words[8u + k]);
            high[k] = unorderedFloat(words[11u + k]);
        }
        // If every input face was invalid, expose an empty, finite field.
        if (words[8] == 0u || !all(isfinite(high - low))) low = high = 0.f;
    }
    float3 extent = high - low;
    float longest = max(extent.x, max(extent.y, extent.z));
    field.offset = pageOffset(job);
    field.layers = layerOffset(job, field.offset);
    uint capacity = field.layers - field.offset;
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
        if (job.passIndex != 0u) {
            words[8] = asuint(field.low.x);
            words[9] = asuint(field.low.y);
            words[10] = asuint(field.low.z);
            words[11] = asuint(field.invCell);
        }
    }
    return field;
}

// The small-face pass fitted the volume for the queued wide splats.
Field poseField(BuildGrid job, uint* words) {
    Field field;
    field.dims = uint3(words[4], words[5], words[6]);
    bool empty = all(field.dims == 3u);
    field.low = empty ? 0.f : -float3(unorderedFloat(words[8]), unorderedFloat(words[9]), unorderedFloat(words[10]));
    field.invCell = empty ? 0.f : 1.f / asfloat(words[3]);
    if (job.passIndex != 0u) {
        field.low = job.lower;
        field.invCell = asfloat(words[11]);
    }
    field.offset = pageOffset(job);
    field.layers = layerOffset(job, field.offset);
    return field;
}

// Six 5-bit coordinates cover the largest supported 20^3 brick grid.
// The top bit denotes valid coverage. Keep the last built range even if
// all samples of that face lost ownership to a different surface.
uint pageRange(float3 a, float3 ab, float3 ac, uint3 dims) {
    float3 lo = a + min(0.f, min(ab, ac)), hi = a + max(0.f, max(ab, ac));
    uint3 first = uint3(clamp(ceil(lo - band - .001f), 0.f, float3(dims-1u))) >> 2u;
    uint3 last = uint3(clamp(floor(hi + band + .001f), 0.f, float3(dims-1u))) >> 2u;
    return 0x80000000u | first.x | (first.y << 5u) | (first.z << 10u) |
           (last.x << 15u) | (last.y << 20u) | (last.z << 25u);
}

bool pageMask(uint* words, uint at, uint mask, bool mark, inout uint fresh) {
    if (!mark) return (words[at] & mask) != 0u;
    uint before;
    InterlockedOr(words[at], mask, before);
    fresh += countbits(mask & ~before);
    return false;
}

bool pages(uint* words, Field field, uint range, uint flags, bool mark) {
    if (range == 0u) return false;
    uint3 lo = uint3(range, range >> 5u, range >> 10u) & 31u;
    uint3 hi = uint3(range >> 15u, range >> 20u, range >> 25u) & 31u;
    uint3 dims = (field.dims + 3u) >> 2u;
    // One contiguous x-run fits in at most two flag words. Fold the
    // exact same masks for old/new pose invalidation and competitor replay.
    uint span = hi.x - lo.x;
    uint run = 0xffffffffu >> (31u - span);
    uint fresh = 0u;
    [loop] for (uint z = lo.z; z <= hi.z; ++z)
    [loop] for (uint y = lo.y; y <= hi.y; ++y) {
        uint brick = lo.x + dims.x * (y + dims.y * z);
        uint at = flags + (brick >> 5u), shift = brick & 31u;
        if (pageMask(words, at, run << shift, mark, fresh)) return true;
        if (shift + span >= 32u) {
            if (pageMask(words, at + 1u, run >> (32u - shift), mark, fresh)) return true;
        }
    }
    // Only the thread that first claimed a bit counts it. The next
    // dispatch reads the total, so one atomic per range suffices.
    if (mark && fresh != 0u) InterlockedAdd(words[15], fresh);
    return false;
}

bool moved(BuildGrid job, uint face) {
    uint mask = ((uint*)pc.vertices)[job.changed + (face >> 5u)];
    return (mask & (1u << (face & 31u))) != 0u;
}

// The caller supplies a verified face mask, and guarantees identical
// topology and fitting bounds. Also validate the previous grid layout
// here before reading any saved ranges.
bool sameLattice(BuildGrid job, Field field) {
    uint* prior = (uint*)job.previous;
    return prior[7] == job.triangles && all(uint3(prior[4], prior[5], prior[6]) == field.dims) &&
           all(asuint(field.low) == uint3(prior[8], prior[9], prior[10])) &&
           asuint(field.invCell) == prior[11];
}

void markPages(BuildGrid job, uint id, uint* words) {
    uint face = job.first + id;
    if (!moved(job, face)) return;
    Field field = poseField(job, words);
    if (!sameLattice(job, field)) return;
    uint* prior = (uint*)job.previous;
    uint flags = flagOffset(job);
    uint previous = prior[job.triangles + 12u*job.total + face];
    pages(words, field, previous, flags, true);
    float3 a, b, c;
    if (!loadFace(job, id, a, b, c)) return;
    uint range = pageRange((a - field.low) * field.invCell + 1.f, (b-a)*field.invCell,
                           (c-a)*field.invCell, field.dims);
    // Sub-voxel motion often leaves the complete page footprint unchanged.
    // Its old coverage is already dirty, including all losing competitors.
    if (range != previous) pages(words, field, range, flags, true);
}

bool partialGrid(BuildGrid job, Field field, uint* words) {
    // A few very wide moving faces can span almost the whole field.
    // In that case use the normal seeding path, with no copy or filtering.
    return sameLattice(job, field) && words[15] * 4u <= (volume(field.dims) / 64u);
}

// Bit 30 is free in the previous coverage record. This value is transient:
// seedFace overwrites it before the new pose can be published.
static const uint replayFace = 0x40000000u;
groupshared uint priorRanges[128];
groupshared uint reuseCost;

// Price a tile of 128 *faces*, not just the moved subset or the number of
// dirty pages. Every previous range is tested, even for a face that lost
// every sample. A valid moving face's old range was marked in pass 4.
// Range zero (a previously invalid face) still needs the movement mask.
void transferCharts(BuildGrid job, Field field, uint first, uint lane, uint* words, uint* prior) {
    uint count = min(128u, job.total - first);
    uint ranges = job.triangles + 12u * job.total + first;
    if (lane == 0u) reuseCost = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint range = 0u;
    if (lane < count) {
        range = prior[ranges + lane];
        if (pages(words, field, range, flagOffset(job), false)) range = replayFace;
        else {
            // A one-page range contains at most 64 cells, below the wide
            // queue threshold. Never speculatively replay a possible wide
            // splat or a missing chart just to save a few scattered reads.
            bool narrow = range != 0u && ((range ^ (range >> 15u)) & 0x7fffu) == 0u;
            InterlockedAdd(reuseCost, narrow ? 1u : 128u);
        }
    }
    priorRanges[lane] = range;
    GroupMemoryBarrierWithGroupSync();
    // When at least 15/16 of a tile already needs re-seeding, skip the
    // sparse three-row gather. Unchanged cells keep their identical packed
    // winners; publishSample ignores a duplicate primary when folding.
    bool replay = reuseCost <= (count >> 4u);
    if (lane < count) words[ranges + lane] = replay ? replayFace : range;
    if (replay) return;
    uint base = job.triangles + 12u * first;
    [unroll] for (uint row = 0u; row < 3u; ++row) {
        uint i = row * 128u + lane;
        if (i < count * 3u && priorRanges[i / 3u] != replayFace) {
            uint at = base + 4u * i;
            storeAligned<16>((uint4*)(words + at), loadAligned<16>((uint4*)(prior + at)));
        }
    }
}

void transferPose(BuildGrid job, uint id, uint lane, uint* words) {
    Field field = poseField(job, words);
    bool partial = partialGrid(job, field, words);
    uint* prior = (uint*)job.previous;
    uint count = volume(field.dims) >> 2u;
    for (uint i = id; i < count; i += 16384u) {
        uint brick = i >> 4u;
        uint flags = words[flagOffset(job) + (brick >> 5u)];
        bool keep = partial && (flags & (1u << (brick & 31u))) == 0u;
        uint page = keep ? prior[16u + brick] : 0u;
        if ((i & 15u) == 0u) words[16u + brick] = page;
        uint base = field.offset + i * 4u;
        storeAligned<16>((uint4*)(words + base), page == 0u ? uint4(0u) : loadAligned<16>((uint4*)(prior + base)));
        if ((i & 3u) == 0u) {
            uint extra = field.layers + i;
            storeAligned<16>((uint4*)(words + extra), (page & 0x80000000u) == 0u ?
                             uint4(0u) : loadAligned<16>((uint4*)(prior + extra)));
        }
    }
    if (!partial) return;
    for (uint first = id - lane; first < job.total; first += 16384u) {
        transferCharts(job, field, first, lane, words, prior);
        GroupMemoryBarrierWithGroupSync();
    }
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

// Replace the temporary snapshot in place. Use cell coordinates for
// all three rows to avoid large residuals far from world space zero.
void writeSurface(float4* rows, Seed s) {
    float3 ga = -s.gradB - s.gradC;
    float3 gb = s.gradB;
    float3 p = s.a + .5f;
    storeAligned<16>(rows, float4(s.normal, -dot(s.normal, p)));
    storeAligned<16>(rows + 1u, float4(ga, 1.f - dot(ga, p)));
    storeAligned<16>(rows + 2u, float4(gb, -dot(gb, p)));
}

float edgeDistance(float3 p, float3 edge, float invLength2) {
    float3 v = p - edge * saturate(dot(p, edge) * invLength2);
    return dot(v, v);
}

// One 128-thread group often has many faces competing for the same cells.
// Accumulate two distinct winners per cell before folding the secondary
// layer. Hash collisions fall back to the original device atomics.
static const uint groupSlots = 256u;
groupshared uint sampleKeys[groupSlots];
groupshared uint primarySamples[groupSlots];
groupshared uint secondarySamples[groupSlots];

void publishSample(uint* words, uint offset, uint layers, uint key, uint record, uint runner) {
    uint brick = key >> 6u, slot = key & 63u;
    uint page = offset + brick * 64u;
    uint prior;
    InterlockedExchange(publishedPages[brick & 127u], page, prior);
    if (prior != page) InterlockedOr(words[16u + brick], page);
    uint old;
    InterlockedMax(words[page + slot], record, old);
    // The best loser is either the runner-up in this group or the lower
    // of the two device competitors. An unchanged page can already hold
    // an identical winner, which must not displace a different runner-up.
    uint other = max(runner, old == record ? 0u : min(old, record));
    uint rank = other >> 25u;
    if (rank < 79u) return; // second layer only within 0.75 cells
    // Fold 4^3 cells onto 16 lanes *after* resolving the exact cell. The
    // Z tag disambiguates the four sources. The surface supplies the sign.
    uint z = slot >> 4u;
    uint folded = (slot & 15u) ^ (z | (z << 2u));
    uint address = layers + brick * 16u + folded;
    uint second = ((rank - 64u) << 26u) | (((other >> 1u) & 0xffffffu) << 2u) | z;
    InterlockedMax(words[address], second, old);
    if (old == 0u) InterlockedOr(words[16u + brick], 0x80000000u);
}

void splat(uint* words, Field field, Seed s, uint id, uint3 cell, bool combine) {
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
    // The fitted field never exceeds the existing page budget. Stable
    // addresses let small and wide splats publish the same page without
    // allocating, clearing, or waiting for another thread.
    uint brick = bpos.x + dims.x * (bpos.y + dims.y * bpos.z);
    uint slot = (cell.x & 3u) + 4u*(cell.y & 3u) + 16u*(cell.z & 3u);
    uint key = brick * 64u + slot;
    if (combine) {
        uint at = (key ^ (key >> 8u) ^ (key >> 15u)) & (groupSlots - 1u);
        uint owner;
        InterlockedCompareExchange(sampleKeys[at], 0xffffffffu, key, owner);
        if (owner == 0xffffffffu || owner == key) {
            uint old;
            InterlockedMax(primarySamples[at], record, old);
            if (old != 0u && old != record) InterlockedMax(secondarySamples[at], min(old, record));
            return;
        }
    }
    publishSample(words, field.offset, field.layers, key, record, 0u);
}

// A single thread usually touches only a handful of samples. Large faces
// are queued once for group-parallel processing in the next dispatch.
void seedFace(BuildGrid job, uint id, uint* words, uint* queue, bool combine) {
    uint localId = id;
    id += job.first;
    Field field;
    if (job.passIndex == 0u) field = makeField(job, words, id);
    else field = poseField(job, words);
    float4* rows = (float4*)(words + job.triangles + 12u * id);
    uint rangeAt = job.triangles + 12u * job.total + id;
    if (job.passIndex == 2u && partialGrid(job, field, words)) {
        uint priorRange = words[rangeAt];
        if (priorRange != replayFace && (priorRange != 0u || !moved(job, id))) return;
    }
    float3 vertex, b, c;
    if (job.passIndex != 0u) {
        words[rangeAt] = 0u;
        if (!loadFace(job, localId, vertex, b, c)) return;
    } else {
        vertex = loadAligned<16>(rows).xyz;
        b = loadAligned<16>(rows + 1u).xyz;
        c = loadAligned<16>(rows + 2u).xyz;
    }
    float3 a = (vertex - field.low) * field.invCell + 1.f;
    float3 ab = (b - vertex) * field.invCell;
    float3 ac = (c - vertex) * field.invCell;
    Seed s;
    if (!makeSeed(a, ab, ac, s)) return;
    if (job.passIndex != 0u) words[rangeAt] = pageRange(a, ab, ac, field.dims);
    float3 lo = a + min(0.f, min(ab, ac)), hi = a + max(0.f, max(ab, ac));
    uint3 first = uint3(max(0.f, ceil(lo - band)));
    uint3 last = uint3(min(float3(field.dims - 1u), floor(hi + band)));
    uint3 width = last - first + 1u;
    // Bound the serial tail of a group. The projected pass below tests
    // the same band and owns the same face ID, regardless of queue order.
    if (width.x * width.y * width.z > 96u) {
        if (job.passIndex != 0u) {
            storeAligned<16>(rows, float4(vertex, 0.f));
            storeAligned<16>(rows + 1u, float4(b, 0.f));
            storeAligned<16>(rows + 2u, float4(c, 0.f));
        }
        uint slot;
        InterlockedAdd(words[14], 1u, slot);
        queue[slot] = id;
        return;
    }
    writeSurface(rows, s);
    // One loop keeps lanes with differently shaped footprints together.
    uint3 cell = first;
    [loop] for (uint i = 0u; i < width.x * width.y * width.z; ++i) {
        splat(words, field, s, id, cell, combine);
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
    Field field = poseField(job, words);
    [loop] for (uint slot = group; slot < words[14]; slot += groups) {
        uint id = queue[slot];
        float4* rows = (float4*)(words + job.triangles + 12u * id);
        float3 vertex = loadAligned<16>(rows).xyz;
        float3 a = (vertex - field.low) * field.invCell + 1.f;
        float3 ab = (loadAligned<16>(rows + 1u).xyz - vertex) * field.invCell;
        float3 ac = (loadAligned<16>(rows + 2u).xyz - vertex) * field.invCell;
        Seed s;
        // Only valid faces are queued. Finish all reads before publishing
        // the new surface mapping over this face's temporary positions.
        makeSeed(a, ab, ac, s);
        AllMemoryBarrierWithGroupSync();
        if (lane == 0u) writeSurface(rows, s);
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
                splat(words, field, s, id, cell, false);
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
        // The page domain has a reconstruction halo. Only its inner
        // support can return a crossing; keep room for uncertain edges.
        bool compact = all(uint3(header[4],header[5],header[6]) <= 24u);
        halfSize -= asfloat(header[3]) * (compact ? 1.48f : 1.f);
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
        // The host dispatches up to 128 groups of 128 lanes per field.
        // Fit the completed pose once. The other lanes do not touch the
        // published header. A partial build transfers samples in pass 7.
        uint begin = job.passIndex != 0u ? 16u : 0u;
        uint end = job.passIndex == 2u ? pageOffset(job) : job.triangles;
        for (uint i = begin + 4u*index.x; i < end; i += 65536u)
            storeAligned<16>((uint4*)(words + i), uint4(0u));
        if (index.x == 0u && job.passIndex != 0u) {
            *((uint4*)(words + 12u)) = 0u;
            makeField(job, words, 0u);
        }
        return;
    }
    uint id = index.x + pc.first;
    if (pc.passIndex == 0u) {
        if (id - lane >= job.count) return;
        snapshot(job, lane, id, words);
        return;
    }
    if (pc.passIndex == 4u) {
        if (id < job.count) markPages(job, id, words);
        return;
    }
    if (pc.passIndex == 7u) {
        transferPose(job, id, lane, words);
        return;
    }
    uint* queue = words + job.triangles + (job.passIndex != 0u ? 13u : 12u) * job.total;
    // All barriers below are group-uniform, including the last partial
    // group and the padding rows when meshes in a batch vary in size.
    uint first = id - lane;
    if (pc.passIndex == 1u && first >= job.count) return;
    bool combine = pc.passIndex == 1u && first + 128u <= job.count;
    publishedPages[lane] = 0u;
    if (combine) {
        [unroll] for (uint i = lane; i < groupSlots; i += 128u) {
            sampleKeys[i] = 0xffffffffu;
            primarySamples[i] = 0u;
            secondarySamples[i] = 0u;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (pc.passIndex == 1u) {
        if (id < job.count) seedFace(job, id, words, queue, combine);
        if (combine) {
            GroupMemoryBarrierWithGroupSync();
            uint offset = pageOffset(job);
            uint layers = layerOffset(job, offset);
            [unroll] for (uint i = lane; i < groupSlots; i += 128u) {
                uint key = sampleKeys[i];
                if (key != 0xffffffffu)
                    publishSample(words, offset, layers, key, primarySamples[i], secondarySamples[i]);
            }
        }
    } else if (pc.passIndex == 2u) {
        // Every non-empty job runs this pass, even with an empty wide queue.
        // The snapshot's upper bound (words 11..13) has been consumed by
        // makeField. Keep the pose lattice in 8..11, and publish both
        // sample bases for independent voxel reads.
        if (id == 0u) {
            words[13] = pageOffset(job);
            words[12] = layerOffset(job, words[13]);
        }
        seedLarge(job, lane, id / 128u, words, queue);
    }
}
