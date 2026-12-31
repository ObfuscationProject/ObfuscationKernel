#pragma once

#include "ok/interrupt/platform.hpp"
#include "ok/smp/kernel_lock.hpp"

namespace ok::smp
{
// A resumed call or a replaced slot may reach a driver through locked
// dispatch. Its worker can be waiting for the kernel lock on another CPU.
class DriverCallWindow final
{
public:
    DriverCallWindow()
    {
        if (held_)
        {
            bkl_unlock();
        }
    }

    ~DriverCallWindow()
    {
        if (held_)
        {
            interrupt::lock_kernel_serving_interrupts();
            bkl_mark_work();
        }
    }

    DriverCallWindow(const DriverCallWindow&) = delete;
    DriverCallWindow& operator=(const DriverCallWindow&) = delete;

private:
    bool held_{kernel_lock.owned_by_current_cpu()};
};
} // namespace ok::smp
