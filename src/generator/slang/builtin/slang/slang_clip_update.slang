// One workgroup owns one incoming brick. Retained bricks are never touched.
// Distances are evaluated in world space so incremental and cold builds agree,
// including the samples on opposite sides of the toroidal texture seam.
struct ClipPush {
    uint64_t nodes, triangles, jobs, pages, surfaces;
    uint textureIndex, nodeCount, cells, first;
    float cellSize;
    uint pad;
};
[[vk::push_constant]] ConstantBuffer<ClipPush> clip;
OC_STORAGE_IMAGES [vk::image_format("r8")] RWTexture3D<float> fields[];

struct Node {
    float3 lo;
    uint escape;
    float3 hi;
    uint primitive;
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

[shader("compute")]
[numthreads(4, 4, 4)]
void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint4 job = ((uint4*)clip.jobs)[clip.first + group.x];
    int3 brick = asint(job.xyz);
    int extent = int(clip.cells / 4u);
    uint3 ring = uint3((brick % extent + extent) % extent);
    uint physical = ring.x + uint(extent) * (ring.y + uint(extent) * ring.z);
    if (lane == 0u) ((uint*)clip.pages)[physical] = job.w;

    float3 p = (float3(brick * 4 + int3(local)) + .5f) * clip.cellSize;
    float cell2 = clip.cellSize * clip.cellSize;
    float best2 = 64.f * cell2, side = 1.f;
    uint2 ids = uint2(0xffffffffu);
    float2 bary = float2(0.f);
    Node* nodes = (Node*)clip.nodes;
    Triangle* triangles = (Triangle*)clip.triangles;
    // Preorder with escape links makes pruning independent of tree depth.
    uint i = 0u;
    [loop] while (i < clip.nodeCount) {
        Node node = nodes[i];
        float3 delta = max(0.f, max(node.lo - p, p - node.hi));
        if (dot(delta, delta) >= best2) {
            i = node.escape;
        } else {
            if (node.primitive != 0xffffffffu)
                consider(triangles[node.primitive], p, best2, side, ids, bary);
            ++i;
        }
    }

    float q = min(127.f, round(sqrt(best2) * (16.f / clip.cellSize)));
    fields[clip.textureIndex][ring * 4u + local] = (128.f + side * q) * (1.f / 255.f);
    if (job.w != 0xffffffffu) {
        uint* record = (uint*)clip.surfaces + 3u * (64u * job.w + lane);
        uint2 w = uint2(saturate(bary) * 65535.f + .5f);
        record[0] = best2 <= cell2 ? ids.x : 0xffffffffu;
        record[1] = ids.y;
        record[2] = w.x | (min(w.y, 65535u - w.x) << 16u);
    }
}
