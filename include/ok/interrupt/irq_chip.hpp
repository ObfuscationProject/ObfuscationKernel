#pragma once

#include "ok/arch/code_publication.hpp"
#include "ok/core/concepts.hpp"
#include "ok/core/types.hpp"
#include "ok/interrupt/interrupt.hpp"
#include "ok/smp/lock.hpp"
#include "ok/smp/return_work.hpp"

#include <array>
#include <atomic>
#include <concepts>

namespace ok::interrupt
{

using IrqLine = u16;
inline constexpr usize max_irq_lines = 256;

enum class IrqTrigger : u8
{
    edge,
    level,
};

// Static-dispatch contract for an interrupt controller backend. Each profile
// supplies one implementation (the 8259A pair, x86_64's I/O APIC with the 8259
// pair as fallback, GICv2, the PLIC, EIOINTC with PCH-PIC, Malta's 8259 pair,
// the MPIC), selected as PlatformIrqChip in
// src/interrupt/platform_irq.cpp; generic code is instantiated over it. No
// virtual call sits on the interrupt path.
template <typename Chip>
concept IrqChip = requires(Chip chip, const Chip cchip, IrqLine line, IrqTrigger trigger) {
    { chip.initialize() } -> std::same_as<Status>;
    { chip.configure(line, trigger) } -> std::same_as<Status>;
    { chip.mask(line) } -> std::same_as<Status>;
    { chip.unmask(line) } -> std::same_as<Status>;
    { chip.acknowledge(line) } -> std::same_as<Status>;
    { chip.end_of_interrupt(line) } -> std::same_as<Status>;
    { cchip.line_count() } -> std::convertible_to<usize>;
    { cchip.name() } -> std::convertible_to<std::string_view>;
};

// A controller that can deliver a line to one chosen CPU (GICv2 ITARGETSR,
// the PLIC's per-hart contexts, I/O APIC destinations). The router calls
// route() with its lock held.
template <typename Chip>
concept RoutableIrqChip = IrqChip<Chip> && requires(Chip chip, IrqLine line, smp::CpuId cpu) {
    { chip.route(line, cpu) } -> std::same_as<Status>;
};

// Hosted model chip: records state so the router can be tested without
// hardware. It is explicitly not an interrupt controller. Model threads may
// stand in for CPUs, so its records are atomic.
class ModelIrqChip final
{
public:
    Status initialize()
    {
        initialized_ = true;
        return Status::success();
    }

    Status configure(IrqLine line, IrqTrigger trigger)
    {
        if (!initialized_)
        {
            return Status{StatusCode::not_initialized, "irq chip not initialised"};
        }
        if (line >= line_count())
        {
            return Status{StatusCode::invalid_argument, "irq line out of range"};
        }
        triggers_[line] = trigger;
        return Status::success();
    }

    Status mask(IrqLine line)
    {
        return set_masked(line, true);
    }

    Status unmask(IrqLine line)
    {
        return set_masked(line, false);
    }

    Status acknowledge(IrqLine line)
    {
        if (!initialized_ || line >= line_count())
        {
            return Status{StatusCode::invalid_argument, "irq line out of range"};
        }
        acknowledged_[line].fetch_add(1, std::memory_order_relaxed);
        return Status::success();
    }

    Status end_of_interrupt(IrqLine line)
    {
        if (!initialized_ || line >= line_count())
        {
            return Status{StatusCode::invalid_argument, "irq line out of range"};
        }
        completed_[line].fetch_add(1, std::memory_order_relaxed);
        return Status::success();
    }

    Status route(IrqLine line, smp::CpuId cpu)
    {
        if (!initialized_ || line >= line_count() || cpu >= smp::max_cpus)
        {
            return Status{StatusCode::invalid_argument, "irq line or CPU out of range"};
        }
        routes_[line].store(cpu, std::memory_order_relaxed);
        return Status::success();
    }

    [[nodiscard]] usize line_count() const
    {
        return 32;
    }

    [[nodiscard]] std::string_view name() const
    {
        return "model-irq-chip";
    }

    [[nodiscard]] bool masked(IrqLine line) const
    {
        return line < line_count() && masked_[line].load(std::memory_order_relaxed);
    }

    [[nodiscard]] usize acknowledged(IrqLine line) const
    {
        return line < line_count() ? acknowledged_[line].load(std::memory_order_relaxed) : 0;
    }

    [[nodiscard]] usize completed(IrqLine line) const
    {
        return line < line_count() ? completed_[line].load(std::memory_order_relaxed) : 0;
    }

    [[nodiscard]] smp::CpuId routed(IrqLine line) const
    {
        return line < line_count() ? routes_[line].load(std::memory_order_relaxed) : smp::CpuId{0};
    }

private:
    Status set_masked(IrqLine line, bool value)
    {
        if (!initialized_)
        {
            return Status{StatusCode::not_initialized, "irq chip not initialised"};
        }
        if (line >= line_count())
        {
            return Status{StatusCode::invalid_argument, "irq line out of range"};
        }
        masked_[line].store(value, std::memory_order_relaxed);
        return Status::success();
    }

    bool initialized_{false};
    std::array<std::atomic<bool>, 32> masked_{};
    std::array<IrqTrigger, 32> triggers_{};
    std::array<std::atomic<usize>, 32> acknowledged_{};
    std::array<std::atomic<usize>, 32> completed_{};
    std::array<std::atomic<smp::CpuId>, 32> routes_{};
};

static_assert(RoutableIrqChip<ModelIrqChip>);

// Bottom-half handler for one line: services the device (reads its interrupt
// status, consumes completions) with interrupts disabled, outside trap context.
using IrqHandler = void (*)(void* context, IrqLine line);

// Splits an interrupt into a bounded top half and a deferred bottom half. The
// top half runs in the trap path of the CPU that took the line: it
// acknowledges the line, masks it so a level-triggered device cannot re-enter
// before it is serviced, records it pending and completes it at that CPU's
// controller interface. drain() runs on any CPU and calls each pending line's
// handlers once, then unmasks the line. No device code and no allocation runs
// in trap context.
//
// SMP: line records, handler lists, statistics and every chip
// read-modify-write sequence sit under one irq_router lock, taken with
// interrupts masked and never held while a handler runs. A drain claims
// pending work, running ownership and a handler snapshot under that lock.
// Other drains leave a running line pending for its owner's recheck. Handlers
// of different lines run concurrently on different CPUs.
//
// A chip that drops edges arriving while a line is masked (the x86 I/O APIC;
// loses_masked_edges()) keeps its edge-triggered lines unmasked instead: an
// edge during the bottom half runs another top half, which marks the line
// pending again, and the recheck serves it without waiting for a later drain.
//
// unbind() removes the handler under the lock and then waits, outside it and
// serving this CPU's interrupts, until no other CPU runs the line's handlers,
// so the caller may free the context after success. A local snapshot must
// finish before removing any of its handlers.
template <IrqChip Chip>
class IrqRouter final : private NonCopyable
{
public:
    // A line may be shared (PCI INTx); its handlers run in bind order.
    static constexpr usize max_line_handlers = 4;
    // Handler runs of one line per drain: the first and one recheck.
    static constexpr usize drain_passes = 2;

    constexpr explicit IrqRouter(Chip& chip)
        : chip_(chip)
    {
    }

    // The first handler configures the line, routes it to `target` on a
    // routable chip (to CPU 0 when `target` cannot take it) and unmasks it.
    Status bind(
        IrqLine line,
        IrqTrigger trigger,
        IrqHandler handler,
        void* context,
        smp::CpuId target = 0,
        uptr callback = 0,
        const void* binding = nullptr,
        bool exclusive = false,
        u32 pci_generation = 0
    )
    {
        Guard guard(lock_);
        return bind_locked(line, trigger, handler, context, target, callback, binding, exclusive, pci_generation);
    }

    struct PairLine
    {
        IrqLine line;
        IrqTrigger trigger;
        void* context;
        smp::CpuId target;
    };

    Status bind_pair(PairLine first, PairLine second, IrqHandler handler, uptr callback)
    {
        Guard guard(lock_);
        if (first.line == second.line || running_here(first.line) || running_here(second.line))
        {
            return Status::busy("paired IRQ lines overlap or run locally");
        }
        const auto install = [&](PairLine item)
        { return bind_locked(item.line, item.trigger, handler, item.context, item.target, callback, item.context); };
        if (auto status = install(first); !status)
        {
            return status;
        }
        auto result = install(second);
        if (!result)
        {
            // No drain can see the temporary entry under the router lock.
            auto& entry = lines_[first.line];
            if (entry.count == 1 && !chip_.mask(first.line))
            {
                bump(controller_errors_);
            }
            erase(entry, entry.count - 1);
        }
        return result;
    }

    Status unbind_pair(IrqLine a, void* first, IrqLine b, void* second)
    {
        if (a == b || a >= max_irq_lines || b >= max_irq_lines)
        {
            return Status::invalid_argument("invalid IRQ pair");
        }
        {
            Guard guard(lock_);
            if (running_here(a) || running_here(b))
            {
                return Status::busy("local drain owns paired IRQ");
            }
            auto index = [&](IrqLine line, void* owner)
            {
                usize i{};
                while (i < lines_[line].count && lines_[line].handlers[i].binding != owner)
                {
                    ++i;
                }
                return i;
            };
            const auto i = index(a, first), j = index(b, second);
            if (!first || !second || i == lines_[a].count || j == lines_[b].count)
            {
                return Status::not_found("incomplete IRQ pair");
            }
            if (lines_[a].count == 1)
            {
                if (auto status = chip_.mask(a); !status)
                {
                    return status;
                }
            }
            if (lines_[b].count == 1)
            {
                if (auto status = chip_.mask(b); !status)
                {
                    if (lines_[a].count == 1 && !running(a) && !lines_[a].pending.load() && !chip_.unmask(a))
                    {
                        bump(controller_errors_);
                    }
                    return status;
                }
            }
            erase(lines_[a], i);
            erase(lines_[b], j);
        }
        wait_not_running(lines_[a]);
        wait_not_running(lines_[b]);
        return {};
    }

private:
    // A message destination belongs to the live binding, including during
    // CPU removal. Do not cache its table pointer in the controller.
    Status route_locked(IrqLine line, smp::CpuId target, const void* message)
    {
        if constexpr (requires { chip_.route(line, target, message); })
        {
            return chip_.route(line, target, message);
        }
        else
        {
            return chip_.route(line, target);
        }
    }

    Status bind_locked(
        IrqLine line,
        IrqTrigger trigger,
        IrqHandler handler,
        void* context,
        smp::CpuId target,
        uptr callback,
        const void* binding,
        bool exclusive = false,
        u32 pci_generation = 0
    )
    {
        if (line >= chip_.line_count() || line >= max_irq_lines || handler == nullptr)
        {
            return Status{StatusCode::invalid_argument, "irq line out of range or without handler"};
        }
        auto& entry = lines_[line];
        if (entry.count && (exclusive || entry.exclusive))
        {
            return Status::busy("exclusive IRQ already in use");
        }
        for (usize i = 0; i < entry.count; ++i)
        {
            if (entry.handlers[i].handler == handler && entry.handlers[i].context == context)
            {
                return Status{StatusCode::already_exists, "irq handler already bound to this line"};
            }
        }
        if (entry.count == max_line_handlers)
        {
            return Status{StatusCode::overflow, "irq line has no free handler slot"};
        }
        if (entry.count != 0 && entry.trigger != trigger)
        {
            return Status{StatusCode::invalid_argument, "irq line is already bound with another trigger"};
        }
        if (entry.count == 0)
        {
            if (auto configured = chip_.configure(line, trigger); !configured.ok())
            {
                return configured;
            }
            entry.trigger = trigger;
            entry.exclusive = exclusive;
            entry.target.store(0, std::memory_order_relaxed);
            entry.pinned = false;
            if constexpr (RoutableIrqChip<Chip>)
            {
                const void* message = exclusive ? binding : nullptr;
                if (target != 0 && route_locked(line, target, message).ok())
                {
                    entry.target.store(target, std::memory_order_relaxed);
                }
                else if (auto routed = route_locked(line, 0, message); !routed.ok())
                {
                    return routed;
                }
            }
        }
        entry.handlers[entry.count++] = {handler, context, callback, binding, pci_generation};
        if (entry.count == 1)
        {
            if (auto unmasked = chip_.unmask(line); !unmasked.ok())
            {
                reset(entry);
                return unmasked;
            }
        }
        return Status::success();
    }

public:
    // Removes one handler; the line is masked when its last handler goes.
    Status unbind(IrqLine line, IrqHandler handler, void* context, const void* binding = nullptr, bool try_only = false)
    {
        if (line >= max_irq_lines)
        {
            return Status{StatusCode::not_found, "irq line not bound"};
        }
        if (!smp::check_class_wait("irq unbind waits for a running handler"))
        {
            return Status::denied("cannot unbind an IRQ in this context");
        }
        auto result = Status::not_found("irq handler not bound to this line");
        auto& entry = lines_[line];
        {
            Guard guard(lock_);
            for (usize i = 0; i < entry.count; ++i)
            {
                if (entry.handlers[i].handler != handler || entry.handlers[i].context != context
                    || entry.handlers[i].binding != binding)
                {
                    continue;
                }
                if (running_here(line) || (try_only && running(line)))
                {
                    return Status::busy("drain still owns device callback");
                }
                if (entry.count == 1)
                {
                    if (auto status = chip_.mask(line); !status)
                    {
                        return status;
                    }
                }
                erase(entry, i);
                result = Status::success();
                break;
            }
        }
        if (!try_only && result.code() != StatusCode::not_found)
        {
            wait_not_running(entry);
        }
        return result;
    }

    // Delivers a bound line to `target` from now on and pins it there: follow()
    // no longer moves it. An interrupt the old CPU already claimed still runs
    // its top half there; pending state is kept.
    Status retarget(IrqLine line, smp::CpuId target)
    {
        if (line >= max_irq_lines)
        {
            return Status{StatusCode::not_found, "irq line not bound"};
        }
        Guard guard(lock_);
        auto& entry = lines_[line];
        if (entry.count == 0)
        {
            return Status{StatusCode::not_found, "irq line not bound"};
        }
        if (entry.target.load(std::memory_order_relaxed) == target)
        {
            entry.pinned = true;
            return Status::success();
        }
        if constexpr (RoutableIrqChip<Chip>)
        {
            if (auto routed = route_locked(line, target, entry.message()); !routed.ok())
            {
                return routed;
            }
            entry.target.store(target, std::memory_order_relaxed);
            entry.pinned = true;
            return Status::success();
        }
        else
        {
            return Status{StatusCode::unsupported, "irq controller delivers to CPU 0 only"};
        }
    }

    // Moves a line bind() placed (not pinned by retarget()) to `target`, the
    // CPU waiting to drain it, as retarget() would. True when it moved.
    bool follow(IrqLine line, smp::CpuId target)
    {
        if constexpr (RoutableIrqChip<Chip>)
        {
            if (line >= max_irq_lines)
            {
                return false;
            }
            Guard guard(lock_);
            auto& entry = lines_[line];
            if (entry.count == 0 || entry.pinned || entry.target.load(std::memory_order_relaxed) == target
                || !route_locked(line, target, entry.message()).ok())
            {
                return false;
            }
            entry.target.store(target, std::memory_order_relaxed);
            return true;
        }
        else
        {
            static_cast<void>(line);
            static_cast<void>(target);
            return false;
        }
    }

    // Moves every bound line delivered to `cpu` to pick(line), deciding and
    // routing under the lock so that a concurrent unbind and rebind is never
    // moved by mistake. A line pick() leaves on `cpu`, or the chip refuses,
    // stays. Returns the lines moved.
    template <typename Pick>
    usize retarget_away(smp::CpuId cpu, Pick pick)
    {
        usize moved = 0;
        if constexpr (RoutableIrqChip<Chip>)
        {
            Guard guard(lock_);
            for (usize line = 0; line < max_irq_lines; ++line)
            {
                auto& entry = lines_[line];
                if (entry.count == 0 || entry.target.load(std::memory_order_relaxed) != cpu)
                {
                    continue;
                }
                const smp::CpuId next = pick(static_cast<IrqLine>(line));
                if (next != cpu && route_locked(static_cast<IrqLine>(line), next, entry.message()).ok())
                {
                    entry.target.store(next, std::memory_order_relaxed);
                    ++moved;
                }
            }
        }
        return moved;
    }

    [[nodiscard]] bool bound(IrqLine line) const
    {
        Guard guard(lock_);
        return line < max_irq_lines && lines_[line].count != 0;
    }

    // Handlers whose function or context lies in [begin, begin + size): the
    // module loader refuses to free memory a bound line can still enter.
    [[nodiscard]] usize handlers_within(uptr begin, usize size, u32 exiting = 0)
    {
        Guard guard(lock_);
        usize found = 0;
        for (const auto& entry : lines_)
        {
            for (usize i = 0; i < entry.count; ++i)
            {
                // Only the pre-exit check may defer this owner's managed
                // handlers. The final image check counts every binding.
                if (exiting && entry.handlers[i].pci_generation == exiting)
                {
                    continue;
                }
                const auto handler = reinterpret_cast<uptr>(entry.handlers[i].handler);
                const auto context = reinterpret_cast<uptr>(entry.handlers[i].context);
                const auto callback = entry.handlers[i].callback;
                const auto binding = reinterpret_cast<uptr>(entry.handlers[i].binding);
                if ((handler >= begin && handler - begin < size) || (context >= begin && context - begin < size)
                    || (binding && binding >= begin && binding - begin < size)
                    || (callback && callback >= begin && callback - begin < size))
                {
                    ++found;
                }
            }
        }
        return found;
    }

    // The CPU a bound line is delivered to.
    [[nodiscard]] smp::CpuId target(IrqLine line) const
    {
        return line < max_irq_lines ? lines_[line].target.load(std::memory_order_relaxed) : smp::CpuId{0};
    }

    // Top half: called with interrupts disabled, on the CPU that took `line`.
    // True when the line was bound and is now pending.
    bool top_half(IrqLine line)
    {
        bool claimed = false;
        {
            Guard guard(lock_);
            if (line >= max_irq_lines || lines_[line].count == 0)
            {
                // Unclaimed: keep it from re-asserting and complete it.
                bump(spurious_);
                if (line >= chip_.line_count())
                {
                    return false;
                }
                static_cast<void>(chip_.mask(line));
            }
            else
            {
                if (!chip_.acknowledge(line).ok() || (masks_in_top_half(lines_[line]) && !chip_.mask(line).ok()))
                {
                    bump(controller_errors_);
                }
                bump(delivered_[line]);
                // New sharers append after the handlers eligible for this event.
                lines_[line].pending_count = lines_[line].count;
                lines_[line].pending.store(true, std::memory_order_release);
                any_pending_.store(true, std::memory_order_seq_cst);
                claimed = true;
            }
        }
        // The completion goes to this CPU's own controller interface.
        if (!chip_.end_of_interrupt(line).ok() && claimed)
        {
            Guard guard(lock_);
            bump(controller_errors_);
        }
        return claimed;
    }

    [[nodiscard]] bool polling_here(IrqLine line, const void* binding) const
    {
        return binding && smp::current_cpu() < smp::max_cpus && running_here(line)
               && invoking_[smp::current_cpu()].binding == binding;
    }

    // Defer only this sharer. A concurrent removal takes its work with it.
    Status defer(IrqLine line, const void* binding)
    {
        Guard guard(lock_);
        if (!polling_here(line, binding))
        {
            return Status::denied("IRQ poll outside its handler");
        }
        auto& entry = lines_[line];
        for (usize i = 0; i < entry.count; ++i)
        {
            if (entry.handlers[i].binding == binding)
            {
                entry.deferred |= 1u << i;
                entry.pending.store(true, std::memory_order_release);
                return {};
            }
        }
        return Status::not_found("IRQ poll binding removed");
    }

    usize drain()
    {
        return drain([](IrqLine) {});
    }

    usize drain(auto completed)
    {
        return drain(completed, [](IrqLine) {});
    }

    // Complete under running ownership. Publish retries outside the lock.
    usize drain(auto completed, auto republished)
    {
        if (smp::current_cpu() >= smp::max_cpus || !any_pending_.exchange(false, std::memory_order_acq_rel))
        {
            return 0;
        }
        usize serviced = 0;
        const auto self = running_value(smp::current_cpu());
        for (IrqLine line = 0; line < max_irq_lines; ++line)
        {
            auto& entry = lines_[line];
            bool retry = false;
            // The recheck after the handlers: an edge that arrived while they
            // ran (an unmasked I/O APIC line), or a pending flag a concurrent
            // drain left pending, is served now, once. A line that is pending
            // again after that (a device that keeps edging) is left for the
            // next drain, so it cannot hold this one on a single line.
            for (usize pass = 0; entry.pending.load(std::memory_order_relaxed); ++pass)
            {
                if (pass == drain_passes)
                {
                    retry = true;
                    break;
                }
                // This CPU owns the line until it unmasks it and clears
                // `running`. The handlers run from a snapshot, without the lock.
                std::array<Handler, max_line_handlers> handlers{};
                usize count = 0;
                u32 eligible{};
                {
                    Guard guard(lock_);
                    // An unbind may have dropped the event since the scan.
                    if (!entry.pending.load(std::memory_order_relaxed))
                    {
                        break;
                    }
                    if (entry.running.load(std::memory_order_relaxed) != 0)
                    {
                        // Another CPU (or this one, from inside a handler)
                        // runs the line: it serves the flag at its recheck.
                        retry = true;
                        break;
                    }
                    entry.pending.store(false, std::memory_order_relaxed);
                    entry.retired = false;
                    entry.running.store(self, std::memory_order_relaxed);
                    running_lines_.store(running_lines_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                    handlers = entry.handlers;
                    count = entry.count;
                    eligible = ((1u << entry.pending_count) - 1) | entry.deferred;
                    entry.pending_count = entry.deferred = 0;
                }
                // A handler may be module code bound since this CPU last
                // synchronized (ok/arch/code_publication.hpp).
                arch::synchronize_published_code();
                for (usize i = 0; i < count; ++i)
                {
                    if (!(eligible & (1u << i)))
                    {
                        continue;
                    }
                    auto& current = invoking_[smp::current_cpu()];
                    const auto previous = current;
                    current = handlers[i];
                    handlers[i].handler(handlers[i].context, line);
                    current = previous;
                }
                completed(line);
                Guard guard(lock_);
                bump(serviced_[line]);
                ++serviced;
                // A polled device suppresses its own notifications. Keep peers live.
                if (!entry.retired && !entry.pending_count && !chip_.unmask(line).ok())
                {
                    bump(controller_errors_);
                }
                running_lines_.store(running_lines_.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
                entry.running.store(0, std::memory_order_release);
                if (entry.deferred)
                {
                    retry = true;
                    break;
                }
            }
            if (retry)
            {
                any_pending_.store(true, std::memory_order_seq_cst);
                smp::return_work[0].post();
                republished(line);
            }
        }
        return serviced;
    }

    // Some CPU runs a line's handlers now: a waiter whose completion such a
    // handler may raise should not halt (nothing would end the halt).
    [[nodiscard]] bool running() const
    {
        return running_lines_.load(std::memory_order_relaxed) != 0;
    }

    [[nodiscard]] bool running(IrqLine line) const
    {
        return line < max_irq_lines && lines_[line].running.load(std::memory_order_acquire) != 0;
    }

    // Only this CPU reads its innermost callback, including during nested drains.
    [[nodiscard]] bool invoking(IrqHandler handler, const void* context) const
    {
        if (smp::current_cpu() >= smp::max_cpus)
        {
            return false;
        }
        const auto& current = invoking_[smp::current_cpu()];
        return current.handler == handler && current.context == context;
    }

    [[nodiscard]] bool running_here(IrqLine line) const
    {
        return line < max_irq_lines
               && lines_[line].running.load(std::memory_order_relaxed) == running_value(smp::current_cpu());
    }

    // Some line may be pending (sequentially consistent with the top half's
    // store, so a waiter that published itself first cannot miss it).
    [[nodiscard]] bool pending() const
    {
        return any_pending_.load(std::memory_order_seq_cst);
    }

    [[nodiscard]] usize delivered(IrqLine line) const
    {
        return line < max_irq_lines ? delivered_[line].load(std::memory_order_relaxed) : 0;
    }

    [[nodiscard]] usize serviced(IrqLine line) const
    {
        return line < max_irq_lines ? serviced_[line].load(std::memory_order_relaxed) : 0;
    }

    [[nodiscard]] usize spurious() const
    {
        return spurious_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] usize controller_errors() const
    {
        return controller_errors_.load(std::memory_order_relaxed);
    }

private:
    using Guard = smp::RankedSpinGuard<smp::LockRank::irq_router>;

    struct Handler
    {
        IrqHandler handler{nullptr};
        void* context{nullptr};
        uptr callback{}; // A module callback behind a kernel wrapper.
        const void* binding{};
        u32 pci_generation{};
    };

    struct Line
    {
        std::array<Handler, max_line_handlers> handlers{};
        usize count{0};
        IrqTrigger trigger{IrqTrigger::edge};
        // Written under the lock; target() reads it without.
        std::atomic<smp::CpuId> target{0};
        // Placed by retarget(), which follow() leaves alone.
        bool pinned{false};
        bool exclusive{};
        // The last unbind sets it: a drain that still runs the old handlers
        // must not unmask the line, which may have a new binding by then.
        bool retired{false};

        const void* message() const
        {
            return exclusive && count ? handlers[0].binding : nullptr;
        }

        // The first handlers, those bound when the pending event arrived.
        usize pending_count{0};
        u32 deferred{};
        std::atomic<bool> pending{false};
        // The CPU running the handlers (running_value), 0 when none. Set and
        // cleared under the lock; unbind() waits for it without the lock.
        std::atomic<u32> running{0};
    };

    [[nodiscard]] static constexpr u32 running_value(smp::CpuId cpu)
    {
        return static_cast<u32>(cpu) + 1;
    }

    // After an unbind: no other CPU may still run a handler snapshot taken
    // before it. Spins outside the lock, serving this CPU's interrupts (a
    // handler may wait for a line routed here). W0: holds no class A lock.
    void wait_not_running(const Line& entry)
    {
        const auto self = running_value(smp::current_cpu());
        const auto busy = [&]
        {
            const auto cpu = entry.running.load(std::memory_order_acquire);
            return cpu != 0 && cpu != self;
        };
        if (!busy())
        {
            return;
        }
        const smp::SpinningScope spinning;
        while (busy())
        {
            smp::serve_while_spinning();
            arch::ArchOperations::spin_pause();
        }
    }

    // Counters change only under the lock and are read without it. A load
    // and a store avoid read-modify-write atomics, which not every profile
    // has.
    static void bump(std::atomic<usize>& counter)
    {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    [[nodiscard]] bool masks_in_top_half(const Line& entry) const
    {
        if constexpr (requires {
                          { chip_.loses_masked_edges() } -> std::convertible_to<bool>;
                      })
        {
            return entry.trigger == IrqTrigger::level || !chip_.loses_masked_edges();
        }
        else
        {
            return true;
        }
    }

    // The removed handler takes its share of a pending event along.
    static void erase(Line& entry, usize i)
    {
        for (usize j = i + 1; j < entry.count; ++j)
        {
            entry.handlers[j - 1] = entry.handlers[j];
        }
        if (i < entry.pending_count)
        {
            --entry.pending_count;
        }
        const auto lower = (1u << i) - 1;
        entry.deferred = (entry.deferred & lower) | ((entry.deferred >> 1) & ~lower);
        entry.handlers[--entry.count] = {};
        if (entry.count == 0)
        {
            reset(entry);
        }
    }

    static void reset(Line& entry)
    {
        entry.handlers = {};
        entry.count = 0;
        entry.trigger = IrqTrigger::edge;
        entry.target.store(0, std::memory_order_relaxed);
        entry.pinned = false;
        entry.retired = true;
        entry.pending_count = 0;
        entry.deferred = 0;
        entry.pending.store(false, std::memory_order_relaxed);
    }

    Chip& chip_;
    mutable smp::RankedSpinLock<smp::LockRank::irq_router> lock_{};
    std::array<Line, max_irq_lines> lines_{};
    std::array<Handler, smp::max_cpus> invoking_{};
    std::array<std::atomic<usize>, max_irq_lines> delivered_{};
    std::array<std::atomic<usize>, max_irq_lines> serviced_{};
    std::atomic<bool> any_pending_{false};
    // Lines whose handlers run now; changed under the lock.
    std::atomic<u32> running_lines_{0};
    std::atomic<usize> spurious_{0};
    std::atomic<usize> controller_errors_{0};
};

} // namespace ok::interrupt
