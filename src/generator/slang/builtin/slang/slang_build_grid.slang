// One immutable object-space grid per changed pose. All offsets below are
// measured in uints. Word 16 starts the CSR offsets, followed by snapshots
// (3 float4 per triangle) and a single pool of source primitive indices.
struct BuildGrid {
    uint64_t vertices, indices, grid;
    uint vertexCount, count, vertexStride, indexStride;
    uint side, triangles, passIndex, first;
};
[[vk::push_constant]] ConstantBuffer<BuildGrid> pc;
groupshared uint scratch[128];

uint ordered(float x) {
    uint u = asuint(x);
    return (u >> 31u) != 0u ? ~u : u ^ 0x80000000u;
}

float unorderedFloat(uint u) {
    return asfloat((u >> 31u) != 0u ? u ^ 0x80000000u : ~u);
}

float3 position(uint i) {
    float* p = (float*)pc.vertices + pc.vertexStride * i;
    return float3(p[0], p[1], p[2]);
}

void snapshot(uint lane, uint id, uint* words) {
    if (lane < 6u) scratch[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (id < pc.count) {
        uint* tri = (uint*)pc.indices + id * pc.indexStride;
        uint3 v = uint3(tri[0], tri[1], tri[2]);
        float3 a = 0.f, b = 0.f, c = 0.f;
        if (all(v < pc.vertexCount)) {
            a = position(v.x);
            b = position(v.y);
            c = position(v.z);
            if (!all(isfinite(a)) || !all(isfinite(b)) || !all(isfinite(c))) a = b = c = 0.f;
        }
        float4* mesh = (float4*)(words + pc.triangles + 12u * id);
        mesh[0] = float4(a, 0.f);
        mesh[1] = float4(b, 0.f);
        mesh[2] = float4(c, 0.f);
        float3 lo = min(a, min(b, c)), hi = max(a, max(b, c));
        [unroll] for (uint i = 0; i < 3u; ++i) {
            InterlockedMax(scratch[i], ordered(-lo[i]));
            InterlockedMax(scratch[3u + i], ordered(hi[i]));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane < 6u) InterlockedMax(words[8u + lane], scratch[lane]);
}

// The longest grid axis is bounded by 32. A single group scans at most
// 32^3+1 bins without allocating or synchronizing a temporary scan buffer.
void scanOffsets(uint lane, uint* bins, uint count) {
    uint size = (count + 127u) / 128u;
    uint begin = lane * size, end = min(begin + size, count);
    uint sum = 0u;
    for (uint j = begin; j < end; ++j) sum += bins[j];
    scratch[lane] = sum;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint k = 1u; k < 128u; k *= 2u) {
        uint add = lane >= k ? scratch[lane - k] : 0u;
        GroupMemoryBarrierWithGroupSync();
        scratch[lane] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    uint offset = scratch[lane] - sum;
    for (uint j = begin; j < end; ++j) {
        offset += bins[j];
        bins[j] = offset;
    }
    if (lane == 127u) bins[count] = scratch[127];
}

void insertPrimitive(uint* bins, uint binId, uint* refs, uint id) {
    if (pc.passIndex == 1u) {
        InterlockedAdd(bins[binId], 1u);
    } else {
        // Turn inclusive ends into exclusive starts. No cursor allocation.
        uint end;
        InterlockedAdd(bins[binId], 0xffffffffu, end);
        refs[end - 1u] = id;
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
    uint* words = (uint*)pc.grid;
    uint id = index.x + pc.first;
    if (pc.passIndex == 4u) {
        coarseBins(index.x / 128u, lane, words);
        return;
    }
    if (pc.passIndex == 0u) {
        snapshot(lane, id, words);
        return;
    }
    uint* bins = words + 16;
    if (pc.passIndex == 2u) {
        scanOffsets(lane, bins, words[4] * words[5] * words[6] + 1u);
        return;
    }
    if (id >= pc.count) return;
    float3 low, high;
    [unroll] for (uint k = 0; k < 3; ++k) {
        low[k] = -unorderedFloat(words[8u + k]);
        high[k] = unorderedFloat(words[11u + k]);
    }
    float3 extent = high - low;
    float cell = max(1.e-8f, max(extent.x, max(extent.y, extent.z)) / float(pc.side - 1u));
    float3 origin = low - .5f * cell;
    uint3 dims = min(uint3(pc.side), max(uint3(1), uint3(ceil(extent / cell)) + 1u));
    if (id == 0u && pc.passIndex == 1u) {
        words[0] = asuint(origin.x);
        words[1] = asuint(origin.y);
        words[2] = asuint(origin.z);
        words[3] = asuint(cell);
        words[4] = dims.x;
        words[5] = dims.y;
        words[6] = dims.z;
        words[7] = pc.triangles;
        words[15] = pc.triangles + 12u * pc.count;
    }
    float4* mesh = (float4*)(words + pc.triangles + 12u * id);
    float3 a = mesh[0].xyz, b = mesh[1].xyz, c = mesh[2].xyz;
    float3 lo = (min(a, min(b, c)) - origin) / cell;
    float3 hi = (max(a, max(b, c)) - origin) / cell;
    uint3 first = uint3(clamp(lo - 1e-4f, 0.f, float3(dims - 1u)));
    uint3 last = uint3(clamp(hi + 1e-4f, 0.f, float3(dims - 1u)));
    uint3 n = last - first + 1u;
    uint volume = n.x * n.y * n.z;
    // Reserve one slot per primitive. Cap the atomic budget even for huge
    // meshes. A giant or an unsuccessful reservation uses the overflow bin.
    uint* tag = words + pc.triangles + 12u * id + 3u;
    if (pc.passIndex == 1u) {
        bool heavy = volume > min(128u, 0xffffffffu / pc.count);
        if (!heavy && volume > 1u) {
            uint before;
            InterlockedAdd(words[14], volume - 1u, before);
            heavy = before + volume - 1u > pc.count * 7u;
        }
        tag[0] = heavy ? 1u : 0u;
    }
    uint* refs = words + pc.triangles + 12u * pc.count;
    if (tag[0] != 0u) {
        insertPrimitive(bins, dims.x * dims.y * dims.z, refs, id);
        return;
    }
    for (uint z = first.z; z <= last.z; ++z)
        for (uint y = first.y; y <= last.y; ++y)
            for (uint x = first.x; x <= last.x; ++x)
                insertPrimitive(bins, x + dims.x * (y + dims.y * z), refs, id);
}
