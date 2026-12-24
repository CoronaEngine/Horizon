#include "Horizon.h"
#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include <stdexcept>

HardwareExecutor::DeviceMemoryStats HardwareExecutor::deviceMemoryStats()
{
    return getHardwareContext().getMainDevice()->resourceManager.deviceMemoryStats();
}

HardwareExecutor::HardwareExecutor()
    : impl_(std::make_unique<Impl>())
{
}

HardwareExecutor::HardwareExecutor(HardwareExecutor&&) noexcept = default;
HardwareExecutor::~HardwareExecutor() = default;
HardwareExecutor& HardwareExecutor::operator=(HardwareExecutor&&) noexcept = default;

HardwareExecutor& HardwareExecutor::operator<<(Command command)
{
    if (!command.impl_) return *this;
    auto& pending = HardwareBackendAccess::state(*this).pending;
    auto entry = command.impl_->queueEntry(std::move(command.impl_));
    auto* gpu = std::get_if<RecordedCommand>(&entry);
    if (gpu && gpu->type == CommandRecordVulkan::ExecutorType::Invalid)
        return *this;

    pending.push_back(std::move(entry));
    return *this;
}

HardwareExecutor& HardwareExecutor::commit()
{
    return commit({});
}

HardwareExecutor& HardwareExecutor::commit(std::shared_ptr<const void> owner)
{
    auto& state = HardwareBackendAccess::state(*this);
    auto& pending = state.pending;
    auto& executor = state.backend;
    // A display command can split this commit into several native submissions.
    struct SubmissionScope {
        HardwareExecutorVulkan& executor;
        ~SubmissionScope() { executor.submissionOwner.reset(); }
    } scope{executor};
    executor.submissionOwner = std::move(owner);
    while (!pending.empty()) {
        size_t count = 0;
        while (count < pending.size() && std::holds_alternative<RecordedCommand>(pending[count]))
            ++count;
        const bool hasDisplay = count < pending.size();
        auto& batch = executor.commandList;
        batch.reserve(count);
        for (size_t i = 0; i < count; ++i)
            batch.push_back(std::move(std::get<RecordedCommand>(pending[i])));

        try {
            if (hasDisplay)
                std::get<std::shared_ptr<const Command::Impl::Display>>(pending[count])->submit(executor);
            executor.commit(hasDisplay); // A skipped display still submits its work and dependencies.
        } catch (...) {
            // Successful submissions have already taken ownership of their records.
            // Restore only unsent work and leave the display and its suffix queued for retry.
            const size_t submitted = count - batch.size();
            for (size_t i = 0; i < batch.size(); ++i)
                std::get<RecordedCommand>(pending[submitted + i]) = std::move(batch[i]);
            batch.clear();
            pending.erase(pending.begin(), pending.begin() + submitted);
            throw;
        }
        pending.erase(pending.begin(), pending.begin() + count + hasDisplay);
    }
    return *this;
}

HardwareExecutor& HardwareExecutor::wait(HardwareExecutor* other)
{
    if (!impl_) return *this;
    if (!other || other == this)
        impl_->backend.waitForAllDeferredResources();
    else if (other->impl_)
        impl_->backend.wait(other->impl_->backend);
    return *this;
}
