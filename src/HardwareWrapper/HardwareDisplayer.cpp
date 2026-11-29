#include "Horizon.h"
#include "HardwareWrapperVulkan/DisplayVulkan/DisplayManager.h"
#include "HardwareWrapperVulkan/HardwareVulkan/HardwareExecutorVulkan.h"
#include <mutex>

struct HardwareDisplayer::Impl
{
    void* surface;
    DisplayManager manager{};
    std::mutex mutex;
};

HardwareDisplayer::HardwareDisplayer(void* surface)
    : impl_(std::make_shared<Impl>(surface))
{
}

uint32_t HardwareDisplayer::vulkanSurfaceFormat() const
{
    if (!impl_) return VK_FORMAT_UNDEFINED;
    std::lock_guard lock(impl_->mutex);
    return impl_->manager.prepareSurface(impl_->surface);
}

HardwareExecutor::Command HardwareDisplayer::operator()(const HardwareImage& image) const
{
    return HardwareExecutor::Command(std::make_shared<HardwareExecutor::Command::Impl::Display>(impl_, image));
}

void HardwareExecutor::Command::Impl::Display::submit(HardwareExecutorVulkan& executor) const
{
    if (!target || !target->surface || !image) return;
    std::lock_guard lock(target->mutex);
    target->manager.displayFrame(target->surface, image, executor);
}
