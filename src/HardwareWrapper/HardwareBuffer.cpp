#include "Horizon.h"
#include "HardwareWrapper/HardwareContext.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"

#include <stdexcept>

VkBufferUsageFlags convertBufferUsage(HardwareBuffer::Usage const usage)
{
    using enum HardwareBuffer::Usage;
    VkBufferUsageFlags vkUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    switch (usage)
    {
    case VertexBuffer:
    case IndexBuffer:
        vkUsage |= usage == VertexBuffer ? VK_BUFFER_USAGE_VERTEX_BUFFER_BIT : VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        if (getHardwareContext().getMainDevice()->deviceManager.getFeaturesUtils().accelerationStructure)
            vkUsage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
        vkUsage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        break;
    case RasterIndirect:
        vkUsage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        break;
    case UniformBuffer:
        vkUsage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        break;
    case StorageBuffer:
        if (getHardwareContext().getMainDevice()->deviceManager.getFeaturesUtils().accelerationStructure)
            vkUsage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
        // A compute-produced stream can also feed a runtime indexed draw directly.
        vkUsage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        break;
    default:
        break;
    }

    return vkUsage;
}

namespace {
ResourceManager::BufferHardwareWrap& requireBuffer(const std::shared_ptr<ResourceManager::BufferHardwareWrap>& buffer)
{
    if (!buffer) throw std::runtime_error("Empty HardwareBuffer handle");
    return *buffer;
}

void releaseBuffer(ResourceManager::BufferHardwareWrap* buffer)
{
    buffer->resourceManager->destroyBuffer(*buffer);
    delete buffer;
}
}

HardwareBuffer HardwareBuffer::parameterUpload(uint32_t bytes)
{
    HardwareBuffer buffer;
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    buffer.impl_.reset(new Impl(manager.createMappedBuffer(bytes, ResourceManager::MappedBuffer::Parameters)), releaseBuffer);
    return buffer;
}

HardwareBuffer HardwareBuffer::upload(uint32_t bytes, const void* data)
{
    if (!bytes || !data) throw std::invalid_argument("Upload requires a nonempty source");
    HardwareBuffer buffer;
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    buffer.impl_.reset(new Impl(manager.createMappedBuffer(bytes, ResourceManager::MappedBuffer::Upload)), releaseBuffer);
    manager.writeMapped(*buffer.impl_, data, bytes);
    return buffer;
}

HardwareBuffer HardwareBuffer::readback(uint32_t bytes)
{
    if (!bytes) throw std::invalid_argument("Readback requires a nonzero size");
    HardwareBuffer buffer;
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    buffer.impl_.reset(new Impl(manager.createMappedBuffer(bytes, ResourceManager::MappedBuffer::Readback)), releaseBuffer);
    return buffer;
}

HardwareExecutor::Command HardwareBuffer::createDeviceLocal(Usage usage, const void* data,
                                                            size_t elementCount, size_t elementSize)
{
    if (elementSize == 0)
        throw std::invalid_argument("Device-local buffer element size must be nonzero");
    if (usage == Usage::VertexBuffer && elementSize % 4 != 0)
        throw std::invalid_argument("Raster vertex stride must be divisible by four");
    if (usage == Usage::IndexBuffer && elementSize != 2 && elementSize != 4)
        throw std::invalid_argument("Raster indices must be 2 or 4 bytes wide");
    if (elementCount && !data)
        throw std::invalid_argument("A nonempty device-local buffer requires initial data");

    if (elementCount > UINT32_MAX || elementSize > UINT32_MAX)
        throw std::length_error("Device-local buffer dimensions exceed the supported range");

    const auto count = static_cast<uint32_t>(elementCount);
    const auto stride = static_cast<uint32_t>(elementSize);
    auto destination = deviceLocal(count, stride, usage);
    HardwareExecutor::Command upload(nullptr);
    if (count) {
        const uint64_t bytes = uint64_t(count) * stride;
        // The byte-oriented staging API is 32-bit. Preserve the structured
        // buffer path for larger count/stride products.
        auto staging = bytes <= UINT32_MAX
            ? HardwareBuffer::upload(static_cast<uint32_t>(bytes), data)
            : HardwareBuffer(count, stride, Usage::StorageBuffer, data);
        upload = staging.copyTo(destination);
    }
    *this = std::move(destination);
    return upload;
}

HardwareBuffer HardwareBuffer::deviceLocal(uint32_t count, uint32_t stride, Usage usage)
{
    HardwareBuffer result;
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    result.impl_.reset(new Impl(manager.createBuffer(count, stride, convertBufferUsage(usage), false, true)), releaseBuffer);
    return result;
}

HardwareBuffer HardwareBuffer::privateDeviceLocal(uint32_t count, uint32_t stride, Usage usage)
{
    HardwareBuffer result;
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    result.impl_.reset(new Impl(manager.createPrivateDeviceBuffer(count, stride, convertBufferUsage(usage))), releaseBuffer);
    return result;
}

HardwareBuffer::HardwareBuffer(uint32_t bufferSize, uint32_t elementSize, Usage usage, const void* data, bool useDedicated)
{
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    impl_.reset(new Impl(manager.createBuffer(bufferSize, elementSize, convertBufferUsage(usage), true, useDedicated)),
                releaseBuffer);
    if (data && impl_->bufferAllocInfo.pMappedData)
        manager.writeMapped(*impl_, data, static_cast<size_t>(bufferSize) * elementSize);
}

HardwareBuffer::HardwareBuffer(const ExternalHandle& memHandle, uint32_t bufferSize, uint32_t elementSize, uint32_t allocSize, Usage usage)
{
    ResourceManager::ExternalMemoryHandle memoryHandle;
#if _WIN32 || _WIN64
    memoryHandle.handle = memHandle.handle;
#else
    memoryHandle.fd = memHandle.fd;
#endif
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    impl_.reset(new Impl(manager.importBufferMemory(memoryHandle, bufferSize, elementSize, allocSize, convertBufferUsage(usage))),
                releaseBuffer);
}

HardwareBuffer::HardwareBuffer(const ExternalHandle& handle, uint32_t count, uint32_t stride,
                               const VulkanImportInfo& info)
{
    ResourceManager::ExternalMemoryHandle native{
#ifdef _WIN32
        handle.handle
#else
        handle.fd
#endif
    };
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    impl_.reset(new Impl(manager.importBufferMemory(native, count, stride, info.allocationBytes,
                                                     info.bufferUsage, &info)), releaseBuffer);
}

HardwareBuffer::operator bool() const
{
    return impl_ && impl_->bufferHandle != VK_NULL_HANDLE;
}

bool HardwareBuffer::copyFromData(const void *inputData, const uint64_t size) const
{
    if (inputData == nullptr || size == 0)
    {
        return false;
    }
    if (!impl_)
    {
        CFW_LOG_WARNING("Cannot copy data to an uninitialized HardwareBuffer.");
        return false;
    }
    if (!impl_->bufferAllocInfo.pMappedData || size > uint64_t(impl_->elementCount) * impl_->elementSize) return false;
    impl_->resourceManager->writeMapped(*impl_, inputData, size);
    return true;
}

bool HardwareBuffer::copyToData(void *outputData, const uint64_t size) const
{
    if (outputData == nullptr || size == 0)
    {
        return false;
    }
    if (!impl_)
    {
        CFW_LOG_WARNING("Cannot copy uninitialized HardwareBuffer to out data.");
        return false;
    }
    if (!impl_->bufferAllocInfo.pMappedData || size > uint64_t(impl_->elementCount) * impl_->elementSize) return false;
    impl_->resourceManager->copyBufferToHost(*impl_, outputData, size);
    return true;
}

void *HardwareBuffer::getMappedData() const
{
    return requireBuffer(impl_).bufferAllocInfo.pMappedData;
}

void HardwareBuffer::flushMapped() const
{
    auto& buffer = requireBuffer(impl_);
    if (!buffer.bufferAllocInfo.pMappedData)
        throw std::logic_error("Cannot flush an unmapped buffer");
    buffer.resourceManager->flushMapped(buffer, size_t(buffer.elementCount) * buffer.elementSize);
}

uint64_t HardwareBuffer::getElementCount() const
{
    return requireBuffer(impl_).elementCount;
}

uint64_t HardwareBuffer::getElementSize() const
{
    return requireBuffer(impl_).elementSize;
}

HardwareBuffer::ExternalHandle HardwareBuffer::exportBufferMemory(VulkanImportInfo* info)
{
    ExternalHandle winHandle{};
    auto& buffer = requireBuffer(impl_);
    if (buffer.privateAllocation)
        throw std::invalid_argument("Private buffers cannot be exported");
    ResourceManager::ExternalMemoryHandle memory_handle = buffer.resourceManager->exportBufferMemory(buffer, info);
#if _WIN32 || _WIN64
    winHandle.handle = memory_handle.handle;
#else
    winHandle.fd = memory_handle.fd;
#endif

    return winHandle;
}
