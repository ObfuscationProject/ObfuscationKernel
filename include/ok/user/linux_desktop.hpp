#pragma once
// The Linux desktop ABI calls (docs/modules/desktop-abi.md): epoll, eventfd,
// flock and mremap. The Linux bootstrap decodes the profile's registers and
// layouts (ok/abi/linux_desktop.hpp) and calls these; they run under the
// kernel lock (no generated free row names them) and return a negative
// generic errno on failure, which the bootstrap maps to the profile.
#include "ok/user/native_poll.hpp"

namespace ok { class Kernel; }
namespace ok::user::native
{
i64 desktop_epoll_create(Kernel &kernel, sched::ProcessId pid, bool close_on_exec);
// EPOLL_CTL_ADD (1), DEL (2), MOD (3); `events` are Linux EPOLL* bits.
i64 desktop_epoll_control(Kernel &kernel, sched::ProcessId pid, i32 epfd, u32 operation, i32 fd, u32 events,
                          u64 data);
// `timing` carries the output address, the deadline and the signal-mask
// bookkeeping of a poll; `layout` the capacity and the epoll_event layout.
i64 desktop_epoll_wait(Kernel &kernel, sched::ProcessId pid, i32 epfd, PollRequest timing, EpollOutput layout,
                       bool &complete);
i64 desktop_eventfd(Kernel &kernel, sched::ProcessId pid, u64 initial, bool close_on_exec, bool nonblocking,
                    bool semaphore);
// LOCK_SH (1), LOCK_EX (2), LOCK_UN (8); `nonblocking` is LOCK_NB.
i64 desktop_flock(Kernel &kernel, sched::ProcessId pid, i32 fd, u32 operation, bool nonblocking, bool &complete);
// MREMAP_MAYMOVE only: grows in place when the pages after the mapping are
// free, else moves it; shrinks in place.
i64 desktop_mremap(Kernel &kernel, sched::ProcessId pid, uptr address, usize old_size, usize new_size,
                   bool may_move);
} // namespace ok::user::native
