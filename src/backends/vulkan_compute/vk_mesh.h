//
//

#pragma once

#include "core/stl.h"
#include "util.h"
#include "rhi/rtx/mesh.h"
#include <vulkan/vulkan.h>

namespace ocarina {

class VulkanComputeDevice;

// The source AS is already built and idle. Replace it only after the compact
// copy completes, keeping its old storage alive throughout the copy.
void compact_acceleration_structure(VulkanComputeDevice *device, VkAccelerationStructureTypeKHR type,
                                    VkAccelerationStructureKHR &accel, VkBufferAllocation &storage,
                                    VkDeviceAddress &address) noexcept;

class VkMesh final : public RHIMesh::Impl {
private:
    VulkanComputeDevice *device_;
    MeshParams           params_;

    VkAccelerationStructureKHR  blas_{VK_NULL_HANDLE};
    VkBufferAllocation          blas_buf_{};
    VkDeviceAddress             blas_address_{0};
    VkBufferAllocation          packed_indices_{};
    float3 software_min_{};
    float3 software_max_{};
    uint64_t software_revision_{};

    VkAccelerationStructureGeometryKHR            geom_{};
    VkAccelerationStructureBuildGeometryInfoKHR   build_info_{};
    void build_software_bvh() noexcept;

public:
    VkMesh(VulkanComputeDevice *device, const MeshParams &params)
        : device_(device), params_(params) {}
    ~VkMesh() noexcept override;

    void init_build_input() noexcept;
    void clear() noexcept;
    void build_bvh(const BLASBuildCommand *cmd) noexcept;

    [[nodiscard]] handle_ty blas_handle() const noexcept override { return blas_address_; }
    [[nodiscard]] uint vertex_num()       const noexcept override { return params_.vert_num; }
    [[nodiscard]] uint triangle_num()     const noexcept override { return params_.tri_num; }
    [[nodiscard]] AccelGeomTag geom_tag() const noexcept { return params_.geom_tag; }
    [[nodiscard]] float3 software_min() const noexcept { return software_min_; }
    [[nodiscard]] float3 software_max() const noexcept { return software_max_; }
    [[nodiscard]] uint64_t software_revision() const noexcept { return software_revision_; }
};

}// namespace ocarina
