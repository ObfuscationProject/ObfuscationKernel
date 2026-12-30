#pragma once
// /dev/events (docs/modules/event-queue.md): where the rest of the kernel
// meets the event queues. Boot installs the hooks with the node, before
// concurrent dispatch; without them no queue exists.
#include "ok/core/module_files.hpp"
#include "ok/sched/wait_registration.hpp"

namespace ok
{
class Kernel;
} // namespace ok

namespace ok::sched
{
class ProcessControlBlock;
struct ProcessResources;
} // namespace ok::sched

namespace ok::event
{
struct Hooks
{
    // The node's operations, to tell its files from other modules' files.
    const ModuleFileOperations* operations{};
    // Every request. It may park the call: `complete` is then false.
    i64 (*control)(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        const ModuleCall& call,
        ModuleFile& file,
        sched::ModuleFileHandle handle,
        i32 fd,
        u32 command,
        uptr argument,
        bool& complete
    ){};
    // The result of an EQ_ENTER whose sleep `ticket` on `key` a signal ends.
    // `retire`: the call goes, and with it its claim as the queue's reader.
    i64 (*interrupted)(u64 key, sched::WaitTicket ticket, bool retire){};
    // The same for a sleep that ended after the call's descriptor went.
    i64 (*abandoned)(sched::WaitTicket ticket){};
    // A descriptor left a process. No spin lock is held.
    void (*descriptor_closed)(const sched::ProcessResources& resources, i32 fd, u16 description){};
};

inline constinit Hooks hooks{};

// The tag of the wait keys of event queues (sched::epoll_wait_key).
[[nodiscard]] constexpr bool wait_key(u64 key)
{
    return (key >> 56) == 0x4a;
}

// Publishes the node (user/runtime/event_queue.cpp).
Status start_service();
} // namespace ok::event
