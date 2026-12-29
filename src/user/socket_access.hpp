#pragma once

#include "ok/user/uaccess.hpp"

namespace ok::user::native
{
// Resident backend accesses cannot schedule or publish a new frame. Recovery
// and hosted callbacks must return through a fresh origin check.
template <class Access, class Attempt>
requires requires(Access& access, Attempt& once) {
    { access.revalidate() } -> std::same_as<bool>;
    { once() } -> std::same_as<Status>;
}
Status socket_access(
    Access& access,
    const arch::execution::AddressSpace& space,
    uptr address,
    usize bytes,
    bool write,
    Attempt once
)
{
    if (!smp::check_class_wait("socket access under a spin lock"))
    {
        return Status::denied("cannot wait in this context");
    }
#if defined(OK_KERNEL_FREESTANDING)
    constexpr bool callback = false;
#elif defined(OK_NET_COPY_CALLBACK)
    const bool callback = OK_NET_COPY_CALLBACK();
#else
    constexpr bool callback = true;
#endif
    auto status = once();
    if (!status)
    {
        status = uaccess::detail::recover(space, address, bytes, write, uaccess::Attempt{once}, status);
    }
    else if (!callback && access.live())
    {
        return status;
    }
    if (!access.revalidate())
    {
        access.reset();
        return Status::denied("socket access lost its original capture");
    }
    return status;
}
} // namespace ok::user::native
