#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include "minimap_activation_guard.h"

#include <string>

MinimapActivationGuard::~MinimapActivationGuard()
{
    Release();
}

MinimapActivationGuard::MinimapActivationGuard(MinimapActivationGuard&& other) noexcept
    : semaphore_(other.semaphore_)
{
    other.semaphore_ = nullptr;
}

MinimapActivationGuard& MinimapActivationGuard::operator=(MinimapActivationGuard&& other) noexcept
{
    if (this != &other)
    {
        Release();
        semaphore_ = other.semaphore_;
        other.semaphore_ = nullptr;
    }
    return *this;
}

bool MinimapActivationGuard::TryAcquire() noexcept
{
    if (semaphore_ != nullptr)
        return false;

    try
    {
        std::wstring name = L"Local\\Shroudweave.Minimap.Process.";
        name += std::to_wstring(GetCurrentProcessId());
        HANDLE semaphore = CreateSemaphoreW(nullptr, 1, 1, name.c_str());
        if (semaphore == nullptr)
            return false;
        if (WaitForSingleObject(semaphore, 0) != WAIT_OBJECT_0)
        {
            CloseHandle(semaphore);
            return false;
        }
        semaphore_ = semaphore;
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool MinimapActivationGuard::Release() noexcept
{
    if (semaphore_ == nullptr)
        return true;

    HANDLE semaphore = static_cast<HANDLE>(semaphore_);
    if (!ReleaseSemaphore(semaphore, 1, nullptr))
        return false;
    semaphore_ = nullptr;
    CloseHandle(semaphore);
    return true;
}

void MinimapActivationGuard::RetainUntilProcessExit() noexcept
{
    // Losing this process-owned handle intentionally keeps the semaphore at 0.
    semaphore_ = nullptr;
}
