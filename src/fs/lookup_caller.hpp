#pragma once

#include "ok/smp/cpu.hpp"
#include "ok/user/user.hpp"

#include <utility>

namespace ok::fs
{
// Node::lookup_child_retained has no credentials argument. The synchronous
// provider call stays on this CPU, including across a nested lookup.
class LookupCaller final : private NonCopyable
{
public:
    explicit LookupCaller(user::UserId uid)
        : previous_(std::exchange(current_[smp::current_cpu()], uid))
    {
    }

    ~LookupCaller()
    {
        current_[smp::current_cpu()] = previous_;
    }

    static bool system()
    {
        return user::is_system_uid(current_[smp::current_cpu()]);
    }

private:
    user::UserId previous_;
    inline static constinit std::array<user::UserId, smp::max_cpus> current_{};
};
} // namespace ok::fs
