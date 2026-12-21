#include "Horizon.h"
#include "HardwareWrapper/DisplayVulkan/DisplayManager.h"
#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include <mutex>

struct HardwareDisplayer::Impl
{
    Impl(void* surface, uint32_t imageCount, bool vsync)
        : surface(surface), manager(imageCount, vsync) {}

    void* surface;
    DisplayManager manager;
    std::mutex mutex;
};

HardwareDisplayer::HardwareDisplayer(void* surface)
    : HardwareDisplayer(surface, 0, true)
{
}

HardwareDisplayer::HardwareDisplayer(void* surface, uint32_t imageCount, bool vsync)
    : impl_(std::make_shared<Impl>(surface, imageCount, vsync))
{
}

uint32_t HardwareDisplayer::vulkanSurfaceFormat() const
{
    if (!impl_) return VK_FORMAT_UNDEFINED;
    std::lock_guard lock(impl_->mutex);
    return impl_->manager.prepareSurface(impl_->surface);
}

bool HardwareDisplayer::hasPresentedFrame() const
{
    if (!impl_) return false;
    std::lock_guard lock(impl_->mutex);
    return impl_->manager.hasPresentedFrame();
}

HardwareExecutor::Command HardwareDisplayer::operator()(const HardwareImage& image) const
{
    if (image && ResourceManager::get(image)->depth)
        throw std::invalid_argument("Cannot present a 3D image");
    return HardwareExecutor::Command(std::make_shared<HardwareExecutor::Command::Impl::Display>(impl_, image));
}

void HardwareExecutor::Command::Impl::Display::submit(HardwareExecutorVulkan& executor) const
{
    if (!target || !target->surface || !image) return;
    std::lock_guard lock(target->mutex);
    target->manager.displayFrame(target->surface, image, executor);
}
