#include "vk_software_bvh.h"
#include "vk_mesh.h"
#include "vk_accel.h"
#include "vk_compute_device.h"
#include "math/geometry.h"

#define NO_DOUBLE_PRECISION_SUPPORT
#define TINYBVH_IMPLEMENTATION
#include <tiny_bvh.h>

#include <atomic>
#include <cstring>

namespace ocarina {
namespace {

// Build commands already drain their stream before arriving here. Read through
// Vulkan transfers so GPU-written vertices, views and device-local memory all
// follow the same path; a stale CPU-side copy of geometry is never consulted.
vector<uint8_t> read_geometry(VulkanComputeDevice *device, handle_ty address, size_t size) {
    vector<uint8_t> bytes(size);
    if (!size) return bytes;
    auto staging = device->allocate_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                           false, "software_bvh_readback", 1, true);
    VkDeviceSize offset{};
    const auto source = device->get_vk_buffer(address, &offset);
    device->immediate_submit([&](VkCommandBuffer cb) {
        VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        ready.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        ready.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &ready, 0, nullptr, 0, nullptr);
        VkBufferCopy copy{offset, 0, size};
        vkCmdCopyBuffer(cb, source, staging.buffer, 1, &copy);
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &host, 0, nullptr, 0, nullptr);
    });
    void *mapped{};
    OC_VK_CHECK(vmaMapMemory(device->vma_allocator(), staging.alloc, &mapped));
    OC_VK_CHECK(vmaInvalidateAllocation(device->vma_allocator(), staging.alloc, 0, VK_WHOLE_SIZE));
    std::memcpy(bytes.data(), mapped, size);
    vmaUnmapMemory(device->vma_allocator(), staging.alloc);
    device->free_buffer(staging);
    return bytes;
}

void upload_bvh(VulkanComputeDevice *device, VkBufferAllocation &destination, const vector<uint8_t> &bytes) {
    auto staging = device->allocate_buffer(bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                           true, "software_bvh_upload");
    void *mapped{};
    OC_VK_CHECK(vmaMapMemory(device->vma_allocator(), staging.alloc, &mapped));
    std::memcpy(mapped, bytes.data(), bytes.size());
    OC_VK_CHECK(vmaFlushAllocation(device->vma_allocator(), staging.alloc, 0, VK_WHOLE_SIZE));
    vmaUnmapMemory(device->vma_allocator(), staging.alloc);
    device->immediate_submit([&](VkCommandBuffer cb) {
        VkBufferCopy copy{0, 0, bytes.size()};
        vkCmdCopyBuffer(cb, staging.buffer, destination.buffer, 1, &copy);
        VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &ready, 0, nullptr, 0, nullptr);
    });
    device->free_buffer(staging);
}

constexpr size_t aligned16(size_t n) { return (n + 15u) & ~size_t(15u); }

}// namespace

void VkMesh::build_software_bvh() noexcept {
    static std::atomic<uint64_t> revision{};
    software_revision_ = ++revision;
    software_min_ = software_max_ = make_float3(0.f);
    if (!params_.tri_num) return;
    OC_ERROR_IF(params_.vert_stride < 3 * sizeof(float) || params_.tri_stride < 3 * sizeof(uint32_t),
                "Software BVH requires three float coordinates and three uint32 indices");
    const auto vertices = read_geometry(device_, params_.vert_handle + params_.vert_offset,
        size_t(params_.vert_num) * params_.vert_stride);
    const auto indices = read_geometry(device_, params_.tri_handle + params_.tri_offset,
        size_t(params_.tri_num) * params_.tri_stride);
    std::vector<tinybvh::bvhvec4> triangles(size_t(params_.tri_num) * 3u);
    for (uint i = 0; i < params_.tri_num; ++i) {
        uint32_t index[3];
        std::memcpy(index, indices.data() + size_t(i) * params_.tri_stride, sizeof(index));
        for (uint j = 0; j < 3; ++j) {
            OC_ERROR_IF(index[j] >= params_.vert_num, "Software BVH triangle index exceeds vertex view");
            float xyz[3];
            std::memcpy(xyz, vertices.data() + size_t(index[j]) * params_.vert_stride, sizeof(xyz));
            triangles[size_t(i) * 3u + j] = tinybvh::bvhvec4(xyz[0], xyz[1], xyz[2], 0.f);
        }
    }
    tinybvh::BVH8_CWBVH bvh;
    bvh.Build(triangles.data(), params_.tri_num);
    // A CWBVH path cannot exceed the depth of its source binary tree. Validate
    // before upload rather than silently dropping pending children in a shader.
    OC_ERROR_IF(bvh.bvh8.bvh.Depth() >= SoftwareBVHStackSize,
                "TinyBVH exceeds the software traversal stack depth");
    const auto lo = bvh.bvh8.bvh.aabbMin, hi = bvh.bvh8.bvh.aabbMax;
    software_min_ = make_float3(lo.x, lo.y, lo.z);
    software_max_ = make_float3(hi.x, hi.y, hi.z);
    const size_t node_offset = sizeof(SoftwareMeshHeader);
    const size_t tri_offset = node_offset + size_t(bvh.usedBlocks) * sizeof(tinybvh::bvhvec4);
    vector<uint8_t> bytes(tri_offset + size_t(bvh.usedTriBlocks) * sizeof(tinybvh::bvhvec4));
    blas_buf_ = device_->allocate_buffer(bytes.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, "software_blas");
    const SoftwareMeshHeader header{blas_buf_.address + node_offset, blas_buf_.address + tri_offset};
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + node_offset, bvh.bvh8Data, tri_offset - node_offset);
    std::memcpy(bytes.data() + tri_offset, bvh.bvh8Tris, bytes.size() - tri_offset);
    upload_bvh(device_, blas_buf_, bytes);
    blas_address_ = blas_buf_.address;
}

void VkAccel::build_software_tlas(bool update) noexcept {
    if (!mesh_num()) { clear(); return; }
    device_->synchronize_streams();
    bool refit = update && built_ && usage_tag_ == FAST_UPDATE && built_blas_.size() == mesh_num();
    std::vector<tinybvh::bvhvec4> bounds(mesh_num() * 2u);
    vector<SoftwareInstance> descriptors(mesh_num());
    for (size_t i = 0; i < mesh_num(); ++i) {
        const auto *mesh = static_cast<const VkMesh *>(instance_mesh(i).impl());
        if (refit) refit = built_blas_[i] == mesh->software_revision();
        const auto &transform = instances_[i].transform;
        const auto inv = inverse(transform);
        auto &instance = descriptors[i];
        instance.mesh = mesh->blas_handle();
        for (uint r = 0; r < 3; ++r)
            for (uint c = 0; c < 4; ++c) instance.world_to_object[r * 4u + c] = inv[c][r];
        float3 lo = make_float3(std::numeric_limits<float>::max());
        float3 hi = -lo;
        for (uint corner = 0; corner < 8; ++corner) {
            const auto a = mesh->software_min(), b = mesh->software_max();
            const auto p = (transform * make_float4(make_float3(corner & 1 ? b.x : a.x,
                corner & 2 ? b.y : a.y, corner & 4 ? b.z : a.z), 1.f)).xyz();
            lo = min(lo, p);
            hi = max(hi, p);
        }
        bounds[2u * i] = tinybvh::bvhvec4(lo.x, lo.y, lo.z, 0.f);
        bounds[2u * i + 1u] = tinybvh::bvhvec4(hi.x, hi.y, hi.z, 0.f);
    }
    tinybvh::BVH tlas;
    tlas.BuildAABB(bounds.data(), uint32_t(mesh_num()));
    OC_ERROR_IF(tlas.Depth() >= SoftwareBVHStackSize, "TinyBVH TLAS exceeds the software traversal stack depth");
    const size_t node_offset = sizeof(SoftwareAccelHeader);
    const size_t index_offset = node_offset + size_t(tlas.usedNodes) * sizeof(tinybvh::BVH::BVHNode);
    const size_t instance_offset = aligned16(index_offset + size_t(tlas.idxCount) * sizeof(uint32_t));
    vector<uint8_t> bytes(instance_offset + descriptors.size() * sizeof(SoftwareInstance));
    device_->free_buffer(tlas_buf_);
    tlas_buf_ = device_->allocate_buffer(bytes.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, "software_tlas");
    const SoftwareAccelHeader header{tlas_buf_.address + node_offset, tlas_buf_.address + index_offset,
                                     tlas_buf_.address + instance_offset};
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + node_offset, tlas.bvhNode, index_offset - node_offset);
    std::memcpy(bytes.data() + index_offset, tlas.primIdx, size_t(tlas.idxCount) * sizeof(uint32_t));
    std::memcpy(bytes.data() + instance_offset, descriptors.data(), descriptors.size() * sizeof(SoftwareInstance));
    upload_bvh(device_, tlas_buf_, bytes);
    tlas_address_ = tlas_buf_.address;
    built_ = true;
    built_blas_.clear();
    for (size_t i = 0; i < mesh_num(); ++i)
        built_blas_.push_back(static_cast<const VkMesh *>(instance_mesh(i).impl())->software_revision());
    // Rebuilding the small CPU TLAS implements the existing update operation;
    // no mesh vertex readback or BLAS construction occurs for rigid motion.
    if (refit) mark_update(); else mark_build();
}

}// namespace ocarina
