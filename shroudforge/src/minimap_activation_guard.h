#pragma once

// Shared across the two backend DLLs by a process-scoped named semaphore.
// Acquire this only during backend initialization, then release after drain.
class MinimapActivationGuard
{
public:
    MinimapActivationGuard() = default;
    ~MinimapActivationGuard();

    MinimapActivationGuard(const MinimapActivationGuard&) = delete;
    MinimapActivationGuard& operator=(const MinimapActivationGuard&) = delete;
    MinimapActivationGuard(MinimapActivationGuard&& other) noexcept;
    MinimapActivationGuard& operator=(MinimapActivationGuard&& other) noexcept;

    bool TryAcquire() noexcept;
    bool Release() noexcept;

    // Keep the process-wide lock held if shutdown cannot prove callback drain.
    // The kernel handle is intentionally left open until process exit.
    void RetainUntilProcessExit() noexcept;

private:
    void* semaphore_ = nullptr;
};
