#pragma once

#include "port.hpp"

namespace ok::domain
{
// The network service of a domain: the frames that it shares with the kernel's port.
class Ethernet final
{
public:
    Ethernet(Port& port, ll_net& net)
        : port_(port)
        , net_(net)
    {
    }

    [[nodiscard]] Port& port() const
    {
        return port_;
    }

    [[nodiscard]] bool attached() const
    {
        return attached_;
    }

    [[nodiscard]] bool transmitted() const
    {
        return net_.link.stats.tx_packets != 0;
    }

    [[nodiscard]] bool broken() const
    {
        return port_.corrupt();
    }

    [[nodiscard]] bool news(ll_message& event) const
    {
        const bool wake = attached_ && (net_.tx.head != net_.tx.tail || port_.emptied());
        event.operation = wake ? LL_NET_WAKE : 0;
        return wake;
    }

    // The worker parks with every frame taken. The first time its link gets known to the kernel.
    bool publish(u64 generation, u64 config)
    {
        if (net_.tx.head != net_.tx.tail
            || (attached_ ? !port_.refresh(config) : !port_.attach(net_, generation, config)))
        {
            return false;
        }
        attached_ = true;
        return true;
    }

    void close()
    {
        port_.detach();
    }

private:
    Port& port_;
    ll_net& net_;
    bool attached_{};
};
} // namespace ok::domain
