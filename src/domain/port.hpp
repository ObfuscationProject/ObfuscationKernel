#pragma once

#include "liblinux/split_net.h"
#include "ok/net/native_udp_executor.hpp"

namespace ok::domain
{
// The network gate covers both the bounded copy calls and the scheduler slice.
// Credit returns on hardware completion, never on consumption of the TX copy.
class Port final
{
public:
    bool attach(ll_net& net, u64 generation, u64 config)
    {
        net::wire::Mac address{};
        for (usize i = 0; i < address.size(); ++i)
        {
            address[i] = static_cast<u8>(config >> (8 * i));
        }
        if (!generation || net_ || (configured_ && address != mac_) || address == net::wire::Mac{} || (address[0] & 1))
        {
            return false;
        }
        configured_ = true;
        mac_ = address;
        generation_ = generation;
        net_ = &net;
        return refresh(config);
    }

    bool refresh(u64 config)
    {
        auto& link = net_->link;
        if (link.generation != generation_ || link.reserved || link.up != ((config >> 48) & 1)
            || __builtin_memcmp(link.mac, mac_.data(), mac_.size()))
        {
            return false;
        }
        for (usize i = 0; i < mac_.size(); ++i)
        {
            if (mac_[i] != static_cast<u8>(config >> (8 * i)))
            {
                return false;
            }
        }
        up_ = link.up;
        // Called when the worker parks. Its driver may have more frames than fit.
        full_ = net_->rx.tail - net_->rx.head >= LL_NET_COUNT;
        emptied_ = false;
        return true;
    }

    // COMMIT can run on another CPU while the gated worker is parked.
    template <class Worker>
    void set_reaper(Worker& worker)
    {
        worker_ = &worker;
        reap_tx_ = [](void* object) { return static_cast<Worker*>(object)->reap_for_shutdown(); };
    }

    Status shutdown_transmit_idle(usize& remaining)
    {
        const bool valid = !worker_ || reap_tx_(worker_);
        remaining = pending();
        if (!valid)
        {
            return Status::io_error("network domain TX completion");
        }
        return remaining ? Status::would_block("network domain owns frames") : Status{};
    }

    void detach()
    {
        cancelled_ += outstanding_ - done_;
        outstanding_ = done_ = 0;
        net_ = nullptr;
        worker_ = nullptr;
        reap_tx_ = nullptr;
        generation_ = 0;
        up_ = corrupt_ = full_ = emptied_ = false;
    }

    [[nodiscard]] net::InterfaceConfig config() const
    {
        return {.mac = mac_};
    }

    [[nodiscard]] bool corrupt() const
    {
        return corrupt_;
    }

    [[nodiscard]] usize pending() const
    {
        return outstanding_ - done_;
    }

    [[nodiscard]] u64 cancelled() const
    {
        return cancelled_;
    }

    // The ring of received frames was full when the worker parked and has room now.
    [[nodiscard]] bool emptied() const
    {
        return emptied_;
    }

    [[nodiscard]] bool up() const
    {
        return up_ && !corrupt_ && net_ && net_->link.generation == generation_;
    }

    bool complete()
    {
        if (!pending())
        {
            return false;
        }
        ++done_;
        return true;
    }

    Result<net::NativeUdpTransmitState> reap(usize budget)
    {
        const usize count = done_ < budget ? done_ : budget;
        done_ -= count;
        outstanding_ -= count;
        return net::NativeUdpTransmitState{count, up() ? LL_NET_COUNT - outstanding_ : 0};
    }

    Status try_transmit(std::span<const std::byte> frame)
    {
        if (frame.size() < 14 || frame.size() > LL_FRAME_MAX)
        {
            return Status::invalid_argument("domain Ethernet length");
        }
        if (up() && outstanding_ < LL_NET_COUNT)
        {
            const int sent =
                ll_frame_put(&net_->tx, generation_, reinterpret_cast<const u8*>(frame.data()), frame.size());
            if (sent == 1)
            {
                ++outstanding_;
                return {};
            }
            corrupt_ = sent < 0;
        }
        if (net_)
        {
            ++net_->link.stats.tx_busy;
        }
        return Status::would_block("domain transmit back pressure");
    }

    Result<usize> receive(std::span<std::byte> frame)
    {
        ll_frame* item{};
        const int got = up() ? ll_frame_peek(&net_->rx, generation_, &item) : 0;
        if (got != 1)
        {
            corrupt_ |= got < 0;
            return Status::not_found("no domain frame");
        }
        const usize size = item->length;
        if (frame.size() < size)
        {
            return Status::overflow("short Ethernet buffer");
        }
        __builtin_memcpy(frame.data(), item->data, size);
        ll_frame_release(&net_->rx);
        if (full_ && net_->rx.head == net_->rx.tail)
        {
            full_ = false;
            emptied_ = true;
        }
        return size;
    }

private:
    ll_net* net_{};
    void* worker_{};
    bool (*reap_tx_)(void*){};
    net::wire::Mac mac_{};
    u64 generation_{}, cancelled_{};
    usize outstanding_{}, done_{};
    bool up_{}, corrupt_{}, configured_{}, full_{}, emptied_{};
};

static_assert(net::NativeUdpTransport<Port>);
} // namespace ok::domain
