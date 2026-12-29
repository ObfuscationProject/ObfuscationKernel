#pragma once

#include "native_syscall_origin.hpp"
#include "socket_access.hpp"

namespace ok::user::native
{
// Immediate image authority only. The operation guard owns its original OFD.
template <abi::linux_user::Profile Selected>
class LinuxUdpImmediateAccess final
{
    friend class LinuxUdpReceiveCoordinator<Selected>;

    friend class runtime_detail::LinuxUdpOperationRuntimeAuthority;

public:
    using Origins = SyscallOriginTable<Selected>;
    using Capture = typename Origins::LinuxUdpImmediateCapture;
    LinuxUdpImmediateAccess(const LinuxUdpImmediateAccess&) = delete;
    LinuxUdpImmediateAccess& operator=(const LinuxUdpImmediateAccess&) = delete;
    LinuxUdpImmediateAccess& operator=(LinuxUdpImmediateAccess&&) = delete;

    LinuxUdpImmediateAccess(LinuxUdpImmediateAccess&& other) noexcept
        : capture_(std::move(other.capture_))
    {
    }

    [[nodiscard]] static Result<LinuxUdpImmediateAccess> acquire(
        Origins& origins,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread
    )
    {
        auto capture = origins.linux_udp_immediate_capture(process, thread);
        if (!capture)
        {
            return capture.status();
        }
        return LinuxUdpImmediateAccess(std::move(capture.value()));
    }

    [[nodiscard]] bool live() const
    {
        return capture_.live();
    }

    [[nodiscard]] bool revalidate() const
    {
        return capture_.revalidate();
    }

    [[nodiscard]] u64 raw_syscall() const
    {
        return capture_.raw_syscall();
    }

    [[nodiscard]] LinuxUdpImmediateOperation operation() const
    {
        return capture_.operation();
    }

    void delivered_locally()
    {
        local_ = true;
    }

    void reset()
    {
        capture_.reset();
    }

    [[nodiscard]] Status range(uptr address, usize bytes, bool write)
    {
        static_cast<void>(write);
        if (!live())
        {
            return lost();
        }
        return check_range(address, bytes);
    }

    [[nodiscard]] Status read(uptr address, std::span<std::byte> output)
    {
        auto space = capture_.address_space();
        if (!space)
        {
            return lost();
        }
        const auto range_status = check_range(address, output.size());
        if (!range_status || output.empty())
        {
            return range_status;
        }
        return socket_access(
            *this,
            space.value(),
            static_cast<uptr>(address),
            output.size(),
            false,
            [&]
            {
                return arch::execution::copy_from_user(
                    space.value(),
                    output.data(),
                    static_cast<uptr>(address),
                    output.size()
                );
            }
        );
    }

    [[nodiscard]] Status write(uptr address, std::span<const std::byte> input)
    {
        auto space = capture_.address_space();
        if (!space)
        {
            return lost();
        }
        const auto range_status = check_range(address, input.size());
        if (!range_status || input.empty())
        {
            return range_status;
        }
        return socket_access(
            *this,
            space.value(),
            static_cast<uptr>(address),
            input.size(),
            true,
            [&]
            {
                return arch::execution::copy_to_user(
                    space.value(),
                    static_cast<uptr>(address),
                    input.data(),
                    input.size()
                );
            }
        );
    }

private:
    static Status check_range(uptr address, usize bytes)
    {
        constexpr u64 mask = abi::linux_user::Codec<Selected>::word_mask;
        namespace hw = arch::execution;
        if (address > mask || bytes > mask || address > hw::user_end || bytes > hw::user_end - address
            || (bytes && address < hw::user_begin))
        {
            return Status::fault("Linux UDP interval exceeds the supported user range");
        }
        return {};
    }

    explicit LinuxUdpImmediateAccess(Capture&& capture)
        : capture_(std::move(capture))
    {
    }

    Status lost()
    {
        capture_.reset();
        return Status::denied("Linux UDP immediate access lost its current captured image");
    }

    Capture capture_;
    bool local_{};
};
} // namespace ok::user::native
