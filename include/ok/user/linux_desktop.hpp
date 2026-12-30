#pragma once
// The Linux desktop ABI calls (docs/modules/desktop-abi.md): epoll, eventfd,
// timerfd, signalfd, flock and mremap. The Linux bootstrap decodes the profile's registers and
// layouts (ok/abi/linux_desktop.hpp) and calls these; they run under the
// kernel lock (no generated free row names them) and return a negative
// generic errno on failure, which the bootstrap maps to the profile.
#include "ok/sched/signal_mask.hpp"
#include "ok/user/native_poll.hpp"

namespace ok
{
class Kernel;

namespace sched
{
struct ProcessResources;
} // namespace sched
} // namespace ok

namespace ok::user::native
{
i64 desktop_epoll_create(Kernel& kernel, sched::ProcessId pid, bool close_on_exec);
// EPOLL_CTL_ADD (1), DEL (2), MOD (3); `events` are Linux EPOLL* bits.
i64 desktop_epoll_control(Kernel& kernel, sched::ProcessId pid, i32 epfd, u32 operation, i32 fd, u32 events, u64 data);
// `timing` carries the output address, the deadline and the signal-mask
// bookkeeping of a poll; `layout` the capacity and the epoll_event layout.
i64 desktop_epoll_wait(
    Kernel& kernel,
    sched::ProcessId pid,
    i32 epfd,
    PollRequest timing,
    EpollOutput layout,
    bool& complete
);
i64 inotify_init(Kernel& kernel, u32 uid, bool big, bool close_on_exec, bool nonblocking);
i64 inotify_watch(Kernel& kernel, i32 fd, uptr path, u32 mask, bool remove);
usize inotify_bytes(u16 slot, u32 generation);
i64 desktop_eventfd(
    Kernel& kernel,
    sched::ProcessId pid,
    u64 initial,
    bool close_on_exec,
    bool nonblocking,
    bool semaphore
);
// LOCK_SH (1), LOCK_EX (2), LOCK_UN (8); `nonblocking` is LOCK_NB.
i64 desktop_flock(Kernel& kernel, sched::ProcessId pid, i32 fd, u32 operation, bool nonblocking, bool& complete);
// timerfd_create: CLOCK_REALTIME, CLOCK_MONOTONIC,
// CLOCK_BOOTTIME. settime and gettime take and give nanoseconds; settime
// reports the previous setting.
i64 desktop_timerfd_create(Kernel& kernel, sched::ProcessId pid, i32 clock, bool close_on_exec, bool nonblocking);
i64 desktop_timerfd_settime(
    Kernel& kernel,
    sched::ProcessId pid,
    i32 fd,
    bool absolute,
    u64 value_ns,
    u64 interval_ns,
    u64& old_value_ns,
    u64& old_interval_ns
);
i64 desktop_timerfd_gettime(Kernel& kernel, sched::ProcessId pid, i32 fd, u64& value_ns, u64& interval_ns);
// signalfd4: fd -1 creates a signalfd for `mask` (sanitized by the caller);
// an existing signalfd gets the new mask.
i64 desktop_signalfd(
    Kernel& kernel,
    sched::ProcessId pid,
    i32 fd,
    sched::SignalMask mask,
    bool close_on_exec,
    bool nonblocking
);

inline namespace runtime_detail
{
inline constexpr uptr linux_map_fixed_noreplace = 0x100000;
inline constexpr uptr linux_map_locked = 0x2000;
Status native_mlock(
    sched::ProcessResources& resources,
    uptr address,
    usize length,
    bool lock,
    bool privileged = false,
    bool on_fault = false
);
Status native_mlockall(sched::ProcessResources& resources, u32 flags, bool privileged);
Status native_madvise(sched::ProcessResources& resources, uptr address, usize length, u32 advice);
} // namespace runtime_detail

// MREMAP_MAYMOVE only: grows in place when the pages after the mapping are
// free, else moves it; shrinks in place.
i64 desktop_mremap(Kernel& kernel, sched::ProcessId pid, uptr address, usize old_size, usize new_size, bool may_move);
} // namespace ok::user::native
