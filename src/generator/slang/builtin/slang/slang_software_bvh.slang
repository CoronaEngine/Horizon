// TinyBVH's binary TLAS with a CWBVH or SDF mesh behind the same Accel ABI.
// The TLAS near-first walk follows TinyBVH's traverse_tlas.cl; instance IDs and
// primitive IDs are separate uint32 values, with no demo-specific bit packing.
#ifdef OC_SOFTWARE_SDF
#include "slang_software_sdf.slang"
#else
#include "tinybvh_cwbvh.slang"
#endif

struct OCSoftwareMesh { uint64_t nodes; uint64_t triangles; };
struct OCSoftwareAccel { uint64_t nodes; uint64_t indices; uint64_t instances; uint64_t meshes; };
struct OCSoftwareInstance {
    uint64_t mesh_index;
    uint64_t padding;
    float4 row0;
    float4 row1;
    float4 row2;
};
struct OCSoftwareNode {
    float3 bmin;
    uint leftFirst;
    float3 bmax;
    uint count;
};

bool oc_software_box(OCSoftwareNode node, Ray ray, float limit, out float nearT) {
    nearT = ray.org_min.w;
    float farT = limit;
    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        float o = ray.org_min[axis], d = ray.dir_max[axis];
        if (d == 0.f) {
            if (o < node.bmin[axis] || o > node.bmax[axis]) return false;
        } else {
            float a = (node.bmin[axis] - o) / d, b = (node.bmax[axis] - o) / d;
            nearT = max(nearT, min(a, b));
            farT = min(farT, max(a, b));
        }
    }
    return nearT <= farT;
}

TriangleHit oc_software_trace(uint64_t handle, Ray ray, bool anyHit, out float distance) {
    TriangleHit result = oc_trace_miss();
    distance = 0.f;
    if (handle == 0 || ray.org_min.w > ray.dir_max.w) return result;
    OCSoftwareAccel accel = *((OCSoftwareAccel*)handle);
    OCSoftwareNode* nodes = (OCSoftwareNode*)accel.nodes;
    uint* indices = (uint*)accel.indices;
    OCSoftwareInstance* instances = (OCSoftwareInstance*)accel.instances;
    OCSoftwareMesh* meshes = (OCSoftwareMesh*)accel.meshes;
    uint stack[64]; // Host validates TinyBVH's depth before upload.
    uint stackPtr = 0, nodeIndex = 0;
    float closest = ray.dir_max.w;
    while (true) {
        OCSoftwareNode node = nodes[nodeIndex];
        if (node.count != 0) {
            for (uint i = 0; i < node.count; ++i) {
                uint instanceID = indices[node.leftFirst + i];
                OCSoftwareInstance instance = instances[instanceID];
                OCSoftwareMesh mesh = meshes[instance.mesh_index];
                if (mesh.nodes == 0) continue;
                float4 origin = float4(ray.org_min.xyz, 1.f);
                float3 O = float3(dot(instance.row0, origin), dot(instance.row1, origin), dot(instance.row2, origin));
                // Do not normalize: affine transforms must preserve the ray's t.
                float3 D = float3(dot(instance.row0.xyz, ray.dir_max.xyz),
                                 dot(instance.row1.xyz, ray.dir_max.xyz), dot(instance.row2.xyz, ray.dir_max.xyz));
                float t;
                uint primitive;
                float2 bary;
#ifdef OC_SOFTWARE_SDF
                if (!oc_sdf_trace(mesh.nodes, O, D, ray.org_min.w, closest, t, primitive, bary)) continue;
#else
                // Parallel axes are tested by containment in the CWBVH walk.
                float3 rD = float3(D.x == 0.f ? 0.f : 1.f / D.x,
                                   D.y == 0.f ? 0.f : 1.f / D.y,
                                   D.z == 0.f ? 0.f : 1.f / D.z);
                float4 hit = cwbvh_traverse((float4*)mesh.nodes, (float4*)mesh.triangles,
                                            O, D, rD, ray.org_min.w, closest, anyHit);
                primitive = asuint(hit.w);
                if (primitive == 0xffffffffu) continue;
                t = hit.x;
                bary = float2(1.f - hit.y - hit.z, hit.y);
#endif
                closest = t;
                distance = t;
                result.inst_id = instanceID;
                result.prim_id = primitive;
                result.bary = bary;
                if (anyHit) return result;
            }
        } else {
            uint left = node.leftFirst, right = left + 1;
            float leftT, rightT;
            bool hitLeft = oc_software_box(nodes[left], ray, closest, leftT);
            bool hitRight = oc_software_box(nodes[right], ray, closest, rightT);
            if (hitLeft || hitRight) {
                if (hitLeft && hitRight) {
                    bool leftFirst = leftT <= rightT;
                    stack[stackPtr++] = leftFirst ? right : left;
                    nodeIndex = leftFirst ? left : right;
                } else nodeIndex = hitLeft ? left : right;
                continue;
            }
        }
        if (stackPtr == 0) break;
        nodeIndex = stack[--stackPtr];
    }
    return result;
}

TriangleHit oc_trace_closest_with_distance(uint64_t handle, Ray ray, out float distance) {
    return oc_software_trace(handle, ray, false, distance);
}

TriangleHit oc_trace_closest(uint64_t handle, Ray ray) {
    float distance;
    return oc_software_trace(handle, ray, false, distance);
}

bool oc_trace_occlusion(uint64_t handle, Ray ray) {
    float distance;
    return oc_software_trace(handle, ray, true, distance).inst_id != 0xffffffffu;
}
