#pragma once

#include "../../fs/inotify.hpp"
#include "../../ipc/mqueue.hpp"
#include "ok/abi/linux_select.hpp"
#include "ok/net/tcp_stream_poll.hpp"
#include "private.hpp"

namespace ok::user::native::runtime_detail
{
// A fresh, sole caller owns its slots and mappings. Use only resident copies
// and non-serving probes until the backend has spilled the user's FP state.
class ImmediatePoll
{
    static constexpr auto profile = lu::configured_native_profile();
    using Codec = lu::Codec<profile>;
    using Bridge = lu::NativeBridge<profile>;
    using Poll = lu::PollCodec<profile>;
    using Select = lu::SelectCodec<profile>;
    using Desktop = lu::DesktopCodec<profile>;
    using O = lu::Operation;
    using ResultCount = std::optional<usize>;
    static constexpr bool big = Codec::profile.big_endian;
    static constexpr bool swap = big != (std::endian::native == std::endian::big);

    Kernel& kernel;
    sched::ProcessResources& resources;
    const hw::AddressSpace& space;
    bool immediate{};
    PollTimeoutOutput remaining{};
    RepeatContext* caller{};

    bool interval(uptr address, bool wide, bool timeval)
    {
        if (!address)
        {
            return true;
        }
        const auto format = wide ? lu::TimeFormat::kernel_timespec : lu::TimeFormat::legacy_timespec;
        std::array<u8, 16> bytes;
        const usize length = timeval ? 2 * Select::word_bytes : Codec::timespec_size(format);
        if (!hw::copy_from_user(space, bytes.data(), address, length))
        {
            return false;
        }
        auto time =
            timeval ? Select::timeval({bytes.data(), length}) : Codec::decode_timespec({bytes.data(), length}, format);
        if (!time || time.value().seconds < 0)
        {
            return false;
        }
        immediate = !time.value().seconds && !time.value().nanoseconds;
        if (!immediate)
        {
            const auto now = arch::monotonic_nanoseconds();
            if (!now || !hw::user_range(space, address, length, true))
            {
                return false;
            }
            remaining = {
                address,
                Poll::end_time(now.value(), time.value()),
                static_cast<u8>(length / 2),
                big,
                timeval ? PollTimeoutFormat::timeval : PollTimeoutFormat::timespec
            };
        }
        return true;
    }

    std::optional<u16> probe(u16 id, const auto& file, bool linux)
    {
#ifdef OK_SERVICE_POINT
        OK_SERVICE_POINT(descriptions);
#endif
        using Kind = sched::DesktopKind;
        auto& scheduler = kernel.scheduler();
        if (file.desktop.kind == Kind::eventfd)
        {
            if constexpr (std::same_as<std::remove_cvref_t<decltype(file)>, sched::OpenFileDescription>)
            {
                const auto state = scheduler.borrowed_eventfd_readiness(file.desktop);
                return (state.readable ? OK_POLLIN : 0) | (state.writable ? OK_POLLOUT : 0);
            }
            const auto state = scheduler.eventfd_readiness(id);
            if (state)
            {
                return (state.value().readable ? OK_POLLIN : 0) | (state.value().writable ? OK_POLLOUT : 0);
            }
            return {};
        }
        if (file.desktop.kind == Kind::mqueue)
        {
            return sched::mqueue::readiness(file.desktop);
        }
        if (file.desktop.kind == Kind::inotify)
        {
            return fs::notify::available(file.desktop) ? OK_POLLIN : 0;
        }
        if (file.desktop.kind == Kind::timerfd)
        {
            auto now = timerfd_sample(scheduler, id);
            if (!now)
            {
                return {};
            }
            auto ready = scheduler.timerfd_readiness(id, now.value(), file.desktop);
            if (!ready)
            {
                return {};
            }
            return ready.value().readable ? OK_POLLIN : 0;
        }
        if constexpr (std::same_as<std::remove_cvref_t<decltype(file)>, sched::OpenFileDescription>)
        {
            if (file.node && file.node->ram_node() && !(file.flags & posix::o_PATH))
            {
                const auto type = static_cast<const fs::RamNode*>(file.node)->type();
                if (type == fs::NodeType::regular || type == fs::NodeType::directory)
                {
                    return OK_POLLIN | OK_POLLOUT;
                }
            }
        }
        if (file.desktop || file.pid_target || file.process_local() || file.input_console || file.console
            || file.module_file || (file.flags & posix::o_PATH)
            || (file.node && file.pipe == sched::invalid_description))
        {
            return {};
        }
        if constexpr (std::same_as<std::remove_cvref_t<decltype(file)>, sched::PollSource>)
        {
            if (file.route_socket)
            {
                return OK_POLLOUT | file.route_ready;
            }
        }
        else if (file.route.socket)
        {
            return OK_POLLOUT | file.route.ready();
        }
        constexpr auto both = posix::ReadyEvents::readable | posix::ReadyEvents::writable;
        const auto sample = [&]() -> Result<posix::DescriptorReadiness>
        {
            if (file.native_tcp_handle || file.native_udp_handle)
            {
                if (!net::service_gate.try_enter())
                {
                    return Status::busy();
                }
                auto ready =
                    file.native_tcp_handle
                        ? net::native_tcp_descriptor_readiness(
                              kernel.native_tcp(),
                              file.native_tcp_handle,
                              both | posix::ReadyEvents::read_hangup
                          )
                        : net::native_udp_descriptor_readiness(
                              kernel.native_udp_executor().readiness(kernel.native_udp(), file.native_udp_handle),
                              file.readable,
                              file.writable,
                              both | posix::ReadyEvents::read_hangup
                          );
                net::service_gate.leave();
                return ready;
            }
            if constexpr (std::same_as<std::remove_cvref_t<decltype(file)>, sched::PollSource>)
            {
                return kernel.posix().epoll_readiness(id, file, both);
            }
            return linux ? kernel.posix().poll_description<posix::ReadinessPolicy::linux>(id, both)
                         : kernel.posix().poll_description<posix::ReadinessPolicy::native>(id, both);
        };
        auto state = sample();
        if (!state)
        {
            return {};
        }
        return static_cast<u16>(state.value().events);
    }

    // Admission excludes siblings and pending operations. The slot owns the pin.
    const sched::FileDescriptor* slot(i32 fd) const
    {
        const auto* entry = resources.files.entry(fd);
        return entry && entry->used && entry->open ? entry : nullptr;
    }

    std::optional<u16> poll_events(ok_pollfd item, bool linux, const sched::FileDescriptor* file)
    {
        if (item.fd < 0)
        {
            return 0;
        }
        u16 result = OK_POLLNVAL;
        if (file)
        {
            const auto state = probe(file->description, *file->open, linux);
            if (!state)
            {
                return {};
            }
            result = reported_events(
                *state,
                item.events,
                linux ? Poll::read_normal : 0,
                linux ? Poll::write_normal : 0,
                false
            );
        }
        return linux && swap ? std::byteswap(result) : result;
    }

    ResultCount poll(uptr address, usize count, bool linux)
    {
        if (linux && count == 1 && resources.limits.descriptors() > 0)
        {
            std::array<u8, Poll::record_size> input;
#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_WORD_PAIR_MODEL))
            std::optional<smp::KernelWindow> window;
            std::byte* record{};
            if (hw::same_word_page(address, address))
            {
                static_assert(Poll::record_size == sizeof(u64));
                window.emplace(space.root);
                record = hw::read_word_pair(space, address, address, input.data());
                if (!record)
                {
                    return {};
                }
            }
            else
#endif
                if (!hw::copy_from_user(space, input.data(), address, input.size()))
            {
                return {};
            }
            const auto item = Poll::decode(input);
            const auto* file = slot(item.fd);
#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_WORD_PAIR_MODEL))
            // Only the borrowed eventfd samples readiness without taking a lock.
            if (file && file->open->desktop.kind != sched::DesktopKind::eventfd)
            {
                window.reset();
                record = nullptr;
            }
#endif
            auto result = poll_events(item, true, file);
            if (!result || (!*result && !immediate))
            {
                return {};
            }
#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_WORD_PAIR_MODEL))
            if (record)
            {
                __builtin_memcpy(record + offsetof(ok_pollfd, revents), &*result, sizeof(u16));
#ifdef OK_SERVICE_POINT
                OK_SERVICE_POINT(poll_pairs);
#endif
                return *result != 0;
            }
#endif
            if (!hw::copy_to_user(space, address + offsetof(ok_pollfd, revents), &*result, sizeof(u16)))
            {
                return {};
            }
            return *result != 0;
        }
        return poll_array(address, count, linux);
    }

    [[gnu::noinline]] ResultCount poll_array(uptr address, usize count, bool linux)
    {
        if (count > sched::max_process_fds || (linux && count > static_cast<usize>(resources.limits.descriptors())))
        {
            return {};
        }
        constexpr usize stride = Poll::record_size;
        if (count && (count > 1 || !linux) && !hw::user_range(space, address, count * stride, true))
        {
            return {};
        }
        std::array<u16, sched::max_process_fds> results;
        usize ready{};
        for (usize offset = 0; offset < count;)
        {
            std::array<u8, 16 * stride> input;
            const auto n = count - offset < 16 ? count - offset : 16;
            if (!hw::copy_from_user(space, input.data(), address + offset * stride, n * stride))
            {
                return {};
            }
            for (usize i = 0; i < n; ++i)
            {
                ok_pollfd item;
                if (linux)
                {
                    item = Poll::decode(std::span<const u8, stride>{input.data() + i * stride, stride});
                }
                else
                {
                    __builtin_memcpy(&item, input.data() + i * stride, sizeof(item));
                }
                auto result = poll_events(item, linux, slot(item.fd));
                if (!result)
                {
                    return {};
                }
                ready += *result != 0;
                results[offset + i] = *result;
            }
            offset += n;
        }
        if (!ready && !immediate)
        {
            return {};
        }
#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_POLL_OUTPUT_MODEL))
        static_assert(stride == 8 && sizeof(ok_pollfd) == stride && offsetof(ok_pollfd, revents) == 6);
        if (count > 1 && count * stride <= hw::page_size - address % hw::page_size)
        {
            return hw::write_poll_results(space, address, {results.data(), count}) ? ResultCount{ready} : ResultCount{};
        }
#endif
        for (usize i = 0; i < count; ++i)
        {
            if (!hw::copy_to_user(space, address + i * stride + offsetof(ok_pollfd, revents), &results[i], sizeof(u16)))
            {
                return {};
            }
        }
        return ready;
    }

    ResultCount select(const std::array<u64, 6>& a, O op)
    {
        const bool precise = op == O::pselect6 || op == O::pselect6_time64;
        if (precise && a[5])
        {
            return {};
        }
        std::array<u64, 5> args{a[0], a[1], a[2], a[3], a[4]};
        if (Select::old_select && op == O::select)
        {
            std::array<u8, Select::old_argument_bytes> input;
            if (!hw::copy_from_user(space, input.data(), a[0], input.size()))
            {
                return {};
            }
            args = Select::old_arguments(input);
        }
        // Once a result replaces an interest mask we cannot restart on a later
        // fault. Use the recovering copy path for multiple output sets.
        if ((args[1] && (args[2] || args[3])) || (args[2] && args[3]))
        {
            return {};
        }
        const auto count = static_cast<u32>(args[0]);
        if (count > sched::max_process_fds
            || !interval(args[4], Select::word_bytes == 8 || op == O::pselect6_time64, !precise))
        {
            return {};
        }
        const auto length = Select::mask_bytes(count);
        // The one result left may stop between two pages for the same reason.
        const u64 output = args[1] | args[2] | args[3];
        if (output % hw::page_size + length > hw::page_size)
        {
            return {};
        }
        std::array<SelectMask, 3> interests{}, results{};
        std::array<u8, Select::max_mask_bytes> bytes;
        for (usize i = 0; i < 3; ++i)
        {
            const auto at = args[i + 1];
            if (at && length)
            {
                if (!hw::copy_from_user(space, bytes.data(), at, length) || !hw::user_range(space, at, length, true))
                {
                    return {};
                }
                interests[i] = Select::mask({bytes.data(), length}, count);
            }
        }
        usize ready{};
        for (usize fd = 0; fd < count; ++fd)
        {
            if (!interests[0].test(fd) && !interests[1].test(fd) && !interests[2].test(fd))
            {
                continue;
            }
            const auto* file = slot(fd);
            if (!file)
            {
                return {};
            }
            auto state = probe(file->description, *file->open, true);
            if (!state || (*state & OK_POLLNVAL))
            {
                return {};
            }
            if (interests[0].test(fd) && (*state & (OK_POLLIN | OK_POLLHUP | OK_POLLERR)))
            {
                results[0].set(fd);
                ++ready;
            }
            if (interests[1].test(fd) && (*state & (OK_POLLOUT | OK_POLLERR)))
            {
                results[1].set(fd);
                ++ready;
            }
        }
        if (!ready && !immediate)
        {
            return {};
        }
        for (usize i = 0; i < 3; ++i)
        {
            if (args[i + 1] && length)
            {
                constexpr auto width = Select::word_bytes;
                for (usize j = 0; j < length; ++j)
                {
                    bytes[j] = results[i].byte(big ? j ^ (width - 1) : j);
                }
                if (!hw::copy_to_user(space, args[i + 1], bytes.data(), length))
                {
                    return {};
                }
            }
        }
        return ready;
    }

    ResultCount epoll(const std::array<u64, 6>& a)
    {
        auto& scheduler = kernel.scheduler();
        const auto capacity = static_cast<u32>(a[2]);
        const auto output = static_cast<uptr>(a[1]);
        constexpr auto stride = Desktop::event_bytes;
        if (!capacity || capacity > 0x7fffffffU / 16 || !uaccess::user_bounds(output, capacity * stride))
        {
            return {};
        }
        const auto* file = slot(static_cast<i32>(a[0]));
        if (!file || file->open->desktop.kind != sched::DesktopKind::epoll)
        {
            return {};
        }
        sched::EpollSnapshot snapshot;
        sched::EpollCursor cursor{.delivery = true};
        sched::SchedulerState::ImmediateEpoll fast;
        auto listed = scheduler.epoll_registrations(file->description, snapshot, &cursor, &fast);
        if (!listed && listed.status().code() == StatusCode::would_block)
        {
            if (!sample_epoll_timers(scheduler, file->description, file->open->desktop.generation))
            {
                return {};
            }
            fast.timers = true;
            listed = scheduler.epoll_registrations(file->description, snapshot, &cursor, &fast);
        }
        if (!listed)
        {
            return {};
        }
        // The unshared set had a single level-triggered counter at the
        // locked sample. Rotating it then would leave the same ready list.
        if (listed.value() == 1 && fast.counters[0] && !cursor.more && !fast.timers
            && !(snapshot[0].events & (Desktop::epolloneshot | Desktop::epollet)))
        {
#ifdef OK_SERVICE_POINT
            OK_SERVICE_POINT(descriptions);
#endif
            const auto record = epoll_record(fast.counters[0], snapshot[0].data, Desktop::data_offset, swap);
            return hw::copy_to_user(space, output, record.data(), stride) ? ResultCount{1} : ResultCount{};
        }
        std::array<u32, 8> events{};
        usize count{};
        for (usize i = 0; i < listed.value(); ++i)
        {
            if (fast.counters[i])
            {
#ifdef OK_SERVICE_POINT
                OK_SERVICE_POINT(descriptions);
#endif
                events[i] = fast.counters[i];
                ++count;
                continue;
            }
            const auto ticket = snapshot.ticket(i);
            const auto& entry = snapshot[i];
            const auto source = scheduler.poll_source(entry.description, ticket);
            if (!source)
            {
                continue;
            }
            auto state = probe(entry.description, *source, true);
            if (!state)
            {
                return {};
            }
            auto result = reported_events(*state, entry.events, 0x40, 0x100, true);
            if (!result)
            {
                scheduler.epoll_finish(file->description, ticket, entry.edge, false, false, 0);
                continue;
            }
            if (scheduler.epoll_current(ticket))
            {
                events[i] = epoll_mask(result, entry.events);
                ++count;
            }
        }
        if ((!count && static_cast<i32>(a[3])) || (cursor.more && count < capacity))
        {
            return {};
        }
        if (count > 1 && capacity > 1
            && !hw::user_range(space, output, (count < capacity ? count : capacity) * stride, true))
        {
            return {};
        }
        usize written{};
        for (usize i = 0; i < listed.value() && written < capacity; ++i)
        {
            if (!events[i] || (written && !scheduler.epoll_current(snapshot.ticket(i))))
            {
                continue;
            }
            const auto record = epoll_record(events[i], snapshot[i].data, Desktop::data_offset, swap);
            if (!hw::copy_to_user(space, output + written * stride, record.data(), stride))
            {
                return written ? ResultCount{written} : ResultCount{};
            }
            ++written;
            scheduler.epoll_finish(
                file->description,
                snapshot.ticket(i),
                snapshot[i].edge,
                true,
                written == capacity && (count > written || cursor.more),
                0
            );
        }
        return written;
    }

public:
    ImmediatePoll(Kernel& k, sched::ProcessResources& owner, RepeatContext* repeat = nullptr)
        : kernel(k)
        , resources(owner)
        , space(owner.native_space)
        , caller(repeat)
    {
    }

    static bool epoll_number(u64 n)
    {
        return n != lu::unavailable_number && (n == Desktop::epoll_wait || n == Desktop::epoll_pwait);
    }

    ResultCount run(const hw::UserFrame& frame)
    {
        if (resources.personality == Personality::native)
        {
            const auto a = hw::syscall(frame).arguments;
            immediate = !static_cast<i32>(a[2]);
            return poll(a[0], a[1], false);
        }
        const auto number = Bridge::syscall_number(frame);
        const auto op = lu::LinuxNumbers<profile>::lookup(number);
        const bool set = op == O::select || op == O::_newselect || op == O::pselect6 || op == O::pselect6_time64;
        const auto words = set                              ? (Select::old_select && op == O::select           ? 1
                                                               : op == O::pselect6 || op == O::pselect6_time64 ? 6
                                                                                                               : 5)
                           : number == Desktop::epoll_pwait ? 6
                           : number == Desktop::epoll_wait  ? 4
                           : op == O::poll                  ? 3
                                                            : 5;
        const auto decoded = Bridge::decode_call_copying_stack(
            frame,
            words,
            [&](uptr at, std::span<u8> bytes) { return hw::copy_from_user(space, bytes.data(), at, bytes.size()); }
        );
        if (!decoded)
        {
            return {};
        }
        const auto& a = decoded.value().arguments;
        if (epoll_number(number))
        {
            return number == Desktop::epoll_pwait && a[4] ? ResultCount{} : epoll(a);
        }
        if (set)
        {
            return select(a, op);
        }
        if (op == O::poll)
        {
            immediate = !static_cast<i32>(a[2]);
        }
        else if (a[3] || !interval(a[2], Select::word_bytes == 8 || op == O::ppoll_time64, false))
        {
            return {};
        }
        return poll(a[0], static_cast<u32>(a[1]), true);
    }

    void finish() const
    {
        if (remaining.address)
        {
            if (auto now = arch::monotonic_nanoseconds();
                now && !finish_poll_timeout(space, remaining, now.value(), true) && caller)
            {
                // CPU 0 aged the page after interval() checked it.
                caller->spill();
                finish_poll_timeout(space, remaining, now.value());
            }
        }
    }
};
} // namespace ok::user::native::runtime_detail
