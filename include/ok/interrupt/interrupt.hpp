#pragma once

#include "ok/arch/arch.hpp"
#include "ok/core/types.hpp"
#include "ok/smp/cpu.hpp"

#include <array>
#include <concepts>
#include <span>
#include <string_view>

namespace ok::interrupt
{

using Vector = u16;
inline constexpr usize max_vectors = 256;

enum class DispatchMode : u8
{
    direct,
    priority_masked,
    deferred,
};

class InterruptHandler
{
public:
    virtual ~InterruptHandler() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;
    virtual Status handle(arch::TrapFrame& frame) = 0;
};

using Callback = Status (*)(void* context, arch::TrapFrame& frame);

template <typename F>
concept InterruptCallable = requires(F function, arch::TrapFrame& frame) {
    { function(frame) } -> std::same_as<Status>;
};

class InterruptDispatcher final
{
public:
    void set_mode(DispatchMode mode)
    {
        mode_ = mode;
    }

    [[nodiscard]] DispatchMode mode() const
    {
        return mode_;
    }

    Status register_handler(Vector vector, InterruptHandler& handler);
    Status register_callback(Vector vector, std::string_view name, void* context, Callback callback);
    Status dispatch(arch::TrapFrame& frame);
    // Dispatch to an explicit vector; used by IrqRouter after the chip acknowledged a line.
    Status dispatch_vector(Vector vector, arch::TrapFrame& frame);

    [[nodiscard]] usize handled_count(Vector vector) const;

    [[nodiscard]] std::string_view sample(Vector vector, std::span<u64> out) const
    {
        if (vector >= max_vectors || out.size() != smp::max_cpus)
        {
            return {};
        }
        for (usize i = 0; i < out.size(); ++i)
        {
            out[i] = __atomic_load_n(&handled_counts_[i][vector], __ATOMIC_RELAXED);
        }
        return handlers_[vector].name;
    }

    [[nodiscard]] bool has_handler(Vector vector) const;

private:
    struct Entry
    {
        std::string_view name{};
        InterruptHandler* handler{nullptr};
        void* context{nullptr};
        Callback callback{nullptr};
    };

    DispatchMode mode_{DispatchMode::direct};
    std::array<Entry, max_vectors> handlers_{};

    void handled(Vector vector)
    {
        auto& count = handled_counts_[smp::current_cpu()][vector];
        __atomic_store_n(&count, __atomic_load_n(&count, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    }

    std::array<std::array<usize, max_vectors>, smp::max_cpus> handled_counts_{};
};

class InterruptController
{
public:
    virtual ~InterruptController() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;
    virtual Status initialize() = 0;
    virtual Status enable(Vector vector) = 0;
    virtual Status disable(Vector vector) = 0;
};

class SimulatedInterruptController final : public InterruptController
{
public:
    [[nodiscard]] std::string_view name() const override
    {
        return "simulated-interrupt-controller";
    }

    Status initialize() override;
    Status enable(Vector vector) override;
    Status disable(Vector vector) override;
    [[nodiscard]] bool enabled(Vector vector) const;

private:
    std::array<bool, max_vectors> enabled_{};
    bool initialized_{false};
};

} // namespace ok::interrupt
