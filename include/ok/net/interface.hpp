#pragma once

#include <ok/net/fragments.hpp>
#include <ok/net/icmp.hpp>
#include <ok/net/multicast.hpp>
#include <ok/net/neighbour.hpp>
#include <ok/net/route.hpp>
#include "ok/arch/bytes.hpp"

#include <algorithm>
#include <bit>
#include <string_view>

namespace ok::net
{
struct Ipv4Configuration
{
    wire::Ipv4 address{};
    u8 prefix{24};
    std::optional<wire::Ipv4> gateway{};
    // A statically known gateway link address becomes a permanent neighbour.
    std::optional<wire::Mac> gateway_mac{};
};

struct Ipv4AddressSnapshot
{
    wire::Ipv4 address{};
    u8 prefix{};
    u64 valid_until{~u64{0}}, preferred_until{~u64{0}};
    std::array<u8, 16> label{'e', 't', 'h', '0'};
    bool secondary{};

    bool covers(const wire::Ipv4& ip, u8 length) const
    {
        return prefix == length && wire::prefix_match(address, ip, prefix);
    }
};

struct InterfaceConfig
{
    wire::Mac mac{};
    u16 mtu{1500};
    std::optional<Ipv4Configuration> ipv4{};
    // Link-local address, duplicate address detection and SLAAC.
    bool ipv6{true};
    // Optional platform entropy source. An empty result defers rotation.
    std::optional<u64> (*temporary_iid)(){};
};

enum class Ipv6AddressState : u8
{
    tentative,
    preferred,
    deprecated,
    duplicated
};

struct Ipv6AddressSnapshot
{
    wire::Ipv6 address{};
    u8 prefix{};
    Ipv6AddressState state{};
    u64 valid_until{}, preferred_until{};
    bool temporary{}, nodad{}, no_prefix_route{};
};

struct ManualAddressOptions
{
    u32 valid{~u32{0}}, preferred{~u32{0}};
    bool replace{}, nodad{}, no_prefix_route{};
};

struct AdvertisedServer
{
    wire::Ipv6 address{}, router{};
    u64 expires{};
};

// `none`: filtered or dropped; `control`: answered or learned by the
// interface itself (ARP, neighbour discovery, echo).
enum class Delivery : u8
{
    none,
    control,
    ipv4,
    ipv6
};

// A packet for an upper layer: `packet` is the complete network-layer packet
// borrowed until the next receive (input frame or reassembly slot). `multicast` records a link-layer or IP
// group/broadcast destination, which never elicits an ICMP error.
struct Received
{
    Delivery family{};
    u8 protocol{};
    wire::Bytes packet{};
    bool multicast{};
    // Only the matching family is populated. Views borrow the same frame.
    wire::Ipv4Packet v4{};
    wire::Ipv6Packet v6{};
    wire::Icmp message{};
};

struct EchoReply
{
    u8 version{};
    wire::Ipv6 source{};
    u16 identifier{}, sequence{};
    usize size{};
    u64 at{};
};

struct InterfaceStats
{
    u64 received{}, filtered{}, dropped{}, delivered{};
    u64 arp_requests{}, arp_replies{}, arp_conflicts{};
    u64 echo_requests{}, echo_replies{}, icmp_errors{}, icmp_rate_limited{};
    u64 solicitations{}, advertisements{}, router_advertisements{}, dad_conflicts{};
    u64 no_route{}, held{}, control_sent{}, control_dropped{};
};

// One Ethernet interface: link filter, ARP and neighbour discovery, ICMP
// echo and errors, IPv6 address configuration (RFC 4862), and routed egress.
// The owner serializes every call; received frames are borrowed for the call
// and returned packet views borrow them. Frames this interface originates
// (replies, solicitations, held packets) leave through control()/flush().
//
// The configuration view exposes the first IPv4 address for legacy callers.
// Addresses in insertion order share a connected route per subnet. The
// oldest address in each subnet is primary (promote_secondaries enabled).
class EthernetInterface final
{
public:
    // The kernel's only interface: Linux's interface name and index (IPv6
    // scope identifiers use the same index).
    static constexpr std::string_view name{"eth0"};
    static constexpr u32 index = 1;
    static constexpr usize frame_capacity = 1514, minimum_frame = 60, control_capacity = 4;
    // The notification snapshot must still fit one page.
    static constexpr usize max_ipv4_addresses = 5, max_ipv6_addresses = 13;
    static constexpr u64 dad_retransmit_ms = 1000, router_solicitation_interval_ms = 4000;
    static constexpr u8 router_solicitations = 3, default_hop_limit = 64;
    // Longer than all router solicitations together.
    static constexpr u64 carrier_confirm_ms = 15000;
    static constexpr u64 icmp_token_ms = 100;
    static constexpr u8 icmp_burst = 10;
    using Arp = NeighbourCache<wire::Ipv4, 16, 4, 1500>;
    using Nd = NeighbourCache<wire::Ipv6, 16, 4, 1500>;

    EthernetInterface() = default;
    EthernetInterface(const EthernetInterface&) = delete;
    EthernetInterface& operator=(const EthernetInterface&) = delete;

    [[nodiscard]] bool configured() const
    {
        return configured_;
    }

    // Administratively up (Linux IFF_UP); a configured interface starts up.
    [[nodiscard]] bool up() const
    {
        return configured_ && up_;
    }

    // The device's link (Linux IFF_LOWER_UP); running also needs up().
    [[nodiscard]] bool carrier() const
    {
        return carrier_;
    }

    [[nodiscard]] bool running() const
    {
        return up() && carrier_;
    }

    [[nodiscard]] std::optional<wire::Ipv4> ipv4_address() const
    {
        return config_.ipv4 ? std::optional<wire::Ipv4>{config_.ipv4->address} : std::nullopt;
    }

    [[nodiscard]] const InterfaceConfig& config() const
    {
        return config_;
    }

    [[nodiscard]] const InterfaceStats& stats() const
    {
        return stats_;
    }

    [[nodiscard]] const Arp& arp() const
    {
        return arp_;
    }

    template <class Address>
    Status change_neighbour(
        const Address& ip,
        std::optional<wire::Mac> mac,
        NeighbourState state,
        bool router,
        bool create,
        bool replace
    )
    {
        if (!configured_)
        {
            return Status::not_initialized("network interface is not configured");
        }
        if (wire::multicast(ip) || wire::unspecified(ip) || wire::loopback(ip) || local(ip))
        {
            return Status::invalid_argument("invalid neighbour");
        }
        if constexpr (sizeof(Address) == 4)
        {
            if (!unicast(ip) || subnet_broadcast(ip))
            {
                return Status::invalid_argument("invalid IPv4 neighbour");
            }
        }
        else if (!config_.ipv6 || wire::ipv4_mapped(ip))
        {
            return Status::unsupported("IPv6 neighbour unavailable");
        }
        auto& cache = [&]() -> auto&
        {
            if constexpr (sizeof(Address) == 4)
            {
                return arp_;
            }
            else
            {
                return nd_;
            }
        }();
        if (!mac)
        {
            return cache.remove(ip);
        }
        if (!up_)
        {
            return Status::not_initialized("network interface is down");
        }
        if (*mac == wire::Mac{} || wire::multicast(*mac))
        {
            return Status::invalid_argument("invalid neighbour MAC");
        }
        if (cache.find(ip))
        {
            if (!replace)
            {
                return Status::already_exists("neighbour exists");
            }
        }
        else if (!create)
        {
            return Status::not_found("neighbour is unknown");
        }
        return cache.install(ip, *mac, state, now_, router);
    }

    Multicast& multicast()
    {
        return multicast_;
    }

    [[nodiscard]] const Nd& neighbours() const
    {
        return nd_;
    }

    [[nodiscard]] const RouteTable<wire::Ipv4>& routes4() const
    {
        return routes4_;
    }

    [[nodiscard]] const RouteTable<wire::Ipv6>& routes6() const
    {
        return routes6_;
    }

    [[nodiscard]] u16 ipv6_mtu() const
    {
        return mtu6_;
    }

    [[nodiscard]] std::optional<EchoReply> last_echo_reply() const
    {
        return last_echo_;
    }

    [[nodiscard]] u64 now() const
    {
        return now_;
    }

    template <class Visit>
    void each_ipv6(Visit&& visit) const
    {
        for (const auto& a : std::span{addresses_}.first(address_end_))
        {
            if (a.used)
            {
                visit(
                    Ipv6AddressSnapshot{
                        a.address,
                        a.prefix,
                        a.state,
                        a.valid_until,
                        a.preferred_until,
                        a.temporary,
                        a.nodad,
                        a.no_prefix_route
                    }
                );
            }
        }
    }

    template <class Visit>
    void each_server(Visit&& visit) const
    {
        for (const auto& s : servers_)
        {
            if (s.expires > now_)
            {
                visit(s);
            }
        }
    }

    Status configure(const InterfaceConfig& config)
    {
        if (configured_)
        {
            return Status::already_exists("network interface is already configured");
        }
        if (wire::multicast(config.mac) || config.mac == wire::Mac{})
        {
            return Status::invalid_argument("interface link address is not unicast");
        }
        if (config.mtu < 576 || config.mtu > 1500)
        {
            return Status::invalid_argument("interface MTU is outside the Ethernet profile");
        }
        if (config.ipv4)
        {
            const auto& v4 = *config.ipv4;
            if (v4.prefix == 0 || v4.prefix > 30 || !unicast(v4.address))
            {
                return Status::invalid_argument("invalid IPv4 interface address");
            }
            if (v4.gateway
                && (!unicast(*v4.gateway) || *v4.gateway == v4.address
                    || !wire::prefix_match(*v4.gateway, v4.address, v4.prefix)))
            {
                return Status::invalid_argument("IPv4 gateway is not an on-link unicast neighbour");
            }
            if (auto s = routes4_.add({v4.address, v4.prefix, {}, 0, 0, RouteOrigin::connected}); !s)
            {
                return s;
            }
            if (v4.gateway)
            {
                if (auto s = routes4_.add({{}, 0, *v4.gateway, 0, 100, RouteOrigin::configured}); !s)
                {
                    return s;
                }
                if (v4.gateway_mac)
                {
                    if (auto s = arp_.add_permanent(*v4.gateway, *v4.gateway_mac, now_); !s)
                    {
                        return s;
                    }
                }
            }
        }
        if (config.ipv6)
        {
            if (auto s = routes6_.add({{0xfe, 0x80}, 64, {}, 0, 256, RouteOrigin::connected}); !s)
            {
                return s;
            }
            add_address(wire::link_local_from_mac(config.mac), 64, ~u64{0}, ~u64{0});
        }
        config_ = config;
        if (config.ipv4)
        {
            addresses4_[count4_++] = {config.ipv4->address, config.ipv4->prefix};
        }
        use_tempaddr_ = config.temporary_iid ? 2 : 0;
        mtu6_ = config.mtu < 1280 ? 0 : config.mtu;
        configured_ = up_ = true;
        return Status::success();
    }

    enum class LeaseState : u8
    {
        idle,
        probing,
        available,
        conflict
    };

    // DHCP may check an offer before publishing the address through the usual ioctl.
    LeaseState probe_lease(wire::Ipv4 candidate)
    {
        if (!up() || !unicast(candidate) || candidate[0] == 127)
        {
            return LeaseState::idle;
        }
        if (local(candidate))
        {
            return LeaseState::available;
        }
        if (lease_.candidate != candidate || lease_.state == LeaseState::idle
            || (lease_.state != LeaseState::probing && lease_.due <= now_))
        {
            lease_ = {candidate, LeaseState::probing, now_};
        }
        return lease_.state;
    }

    [[nodiscard]] std::span<const Ipv4AddressSnapshot> addresses4() const
    {
        return std::span{addresses4_}.first(count4_);
    }

    [[nodiscard]] u64 valid4() const
    {
        return count4_ ? addresses4_[0].valid_until : ~u64{0};
    }

    [[nodiscard]] u64 preferred4() const
    {
        return count4_ ? addresses4_[0].preferred_until : ~u64{0};
    }

    static bool valid_label(std::string_view label)
    {
        return label == name
               || (label.starts_with("eth0:") && label.size() > 5 && label.size() < 16
                   && label.find(char{}) == std::string_view::npos);
    }

    Status add_ipv4(wire::Ipv4 address, u8 prefix, ManualAddressOptions options = {}, std::string_view label = {})
    {
        for (usize i = 0; i < count4_; ++i)
        {
            if (addresses4_[i].address == address)
            {
                if (!options.replace || addresses4_[i].prefix != prefix)
                {
                    return Status::already_exists("IPv4 address exists");
                }
                return assign_ipv4(i, address, prefix, options, label);
            }
        }
        return assign_ipv4(count4_, address, prefix, options, label);
    }

    // The traditional address and netmask ioctls select by label.
    Status set_ipv4(
        wire::Ipv4 address,
        u8 prefix,
        u32 valid = ~u32{0},
        u32 preferred = ~u32{0},
        std::string_view label = name
    )
    {
        usize i = 0;
        if (label != name)
        {
            while (i < count4_ && label_of(addresses4_[i]) != label)
            {
                ++i;
            }
        }
        return assign_ipv4(i, address, prefix, {valid, preferred}, label);
    }

    static std::string_view label_of(const Ipv4AddressSnapshot& a)
    {
        return {reinterpret_cast<const char*>(a.label.data())};
    }

    Status remove_ipv4(wire::Ipv4 address, u8 prefix)
    {
        for (usize i = 0; i < count4_; ++i)
        {
            if (addresses4_[i].address == address && addresses4_[i].prefix == prefix)
            {
                std::move(addresses4_.begin() + i + 1, addresses4_.begin() + count4_, addresses4_.begin() + i);
                --count4_;
                retire_ipv4(address, prefix);
                return {};
            }
        }
        return Status::not_found("IPv4 address is unknown");
    }

    Status clear_ipv4()
    {
        if (!configured_)
        {
            return Status::not_initialized("network interface is not configured");
        }
        if (!count4_)
        {
            return {};
        }
        return remove_ipv4(addresses4_[0].address, addresses4_[0].prefix);
    }

    // A configured IPv4 route. A gateway must be an on-link unicast neighbour
    // other than the interface's own address (not_found when no connected
    // route covers it); an identical prefix and gateway is already_exists.
    Status add_route4(
        const wire::Ipv4& prefix,
        u8 length,
        std::optional<wire::Ipv4> gateway,
        u32 metric,
        std::optional<RouteChange> change = {}
    )
    {
        if (!configured_)
        {
            return Status::not_initialized("network interface is not configured");
        }
        if (!up_)
        {
            return Status::not_initialized("network interface is down");
        }
        if (length > 32)
        {
            return Status::invalid_argument("route prefix length exceeds 32");
        }
        if (gateway)
        {
            if (!unicast(*gateway) || local(*gateway))
            {
                return Status::invalid_argument("IPv4 gateway is not a unicast neighbour");
            }
            auto next = routes4_.lookup(*gateway, now_);
            if (!next || next.value().gateway)
            {
                return Status::not_found("IPv4 gateway is not on link");
            }
        }
        const auto masked = mask_prefix(prefix, length);
        if (change)
        {
            auto status = routes4_.install({masked, length, gateway, 0, metric}, *change);
            if (status)
            {
                refresh_gateway();
            }
            return status;
        }
        bool exists = false;
        routes4_.each([&](const Route<wire::Ipv4>& r)
                      { exists = exists || (r.length == length && r.prefix == masked && r.gateway == gateway); });
        if (exists)
        {
            return Status::already_exists("IPv4 route exists");
        }
        if (auto s = routes4_.add({masked, length, gateway, 0, metric, RouteOrigin::configured}); !s)
        {
            return s;
        }
        refresh_gateway();
        return Status::success();
    }

    // Removes the first IPv4 route for the prefix, matching the gateway and
    // metric when given (Linux fib_table_delete); not_found when none does.
    Status remove_route4(
        const wire::Ipv4& prefix,
        u8 length,
        std::optional<wire::Ipv4> gateway,
        std::optional<u32> metric,
        u8 protocol = 0
    )
    {
        if (!configured_)
        {
            return Status::not_initialized("network interface is not configured");
        }
        if (length > 32)
        {
            return Status::invalid_argument("route prefix length exceeds 32");
        }
        const auto masked = mask_prefix(prefix, length);
        std::optional<Route<wire::Ipv4>> found;
        routes4_.each(
            [&](const Route<wire::Ipv4>& r)
            {
                if (!found && (!protocol || (r.origin == RouteOrigin::configured && r.protocol == protocol))
                    && r.length == length && r.prefix == masked && (!gateway || r.gateway == gateway)
                    && (!metric || r.metric == *metric))
                {
                    found = r;
                }
            }
        );
        if (!found)
        {
            return Status::not_found("no such IPv4 route");
        }
        routes4_.remove_if(
            [&](const auto& r)
            {
                return r.prefix == found->prefix && r.length == found->length && r.metric == found->metric
                       && r.gateway == found->gateway && r.origin == found->origin;
            }
        );
        refresh_gateway();
        return Status::success();
    }

    using TemporaryIid = std::optional<u64> (*)(void*);

    Result<i32> ipv6_setting(
        std::string_view key,
        std::optional<i32> value,
        bool admin,
        TemporaryIid provider = nullptr,
        void* context = nullptr
    )
    {
        if (value && !admin)
        {
            return Status::permission("IPv6 configuration needs network administration");
        }
        if (!configured_)
        {
            return Status::no_device("interface is not configured");
        }
        if (key == "disable_ipv6")
        {
            if (!value)
            {
                return i32{!config_.ipv6};
            }
            if (*value != 0 && *value != 1)
            {
                return Status::invalid_argument("invalid IPv6 switch");
            }
            const bool disabled = !config_.ipv6;
            if (disabled != (*value != 0))
            {
                if (*value)
                {
                    suspend_ipv6();
                }
                else if (auto status = resume_ipv6(); !status)
                {
                    return status;
                }
            }
            return *value;
        }
        if (key == "accept_ra")
        {
            if (!value)
            {
                return accept_ra_;
            }
            if (*value < 0 || *value > 2)
            {
                return Status::invalid_argument("invalid router advertisement setting");
            }
            if (!accept_ra_ && *value)
            {
                restart_solicitations();
            }
            accept_ra_ = *value;
            if (!accept_ra_)
            {
                discard_ipv6_control(true);
            }
            return *value;
        }
        if (key != "use_tempaddr")
        {
            return Status::not_found("unknown IPv6 setting");
        }
        if (!value)
        {
            return use_tempaddr_;
        }
        if (*value < -1 || *value > 2)
        {
            return Status::invalid_argument("invalid temporary address setting");
        }
        if (*value > 0 && !config_.temporary_iid && !iid_provider_)
        {
            if (!provider)
            {
                return Status::unsupported("temporary addresses need an entropy source");
            }
            iid_provider_ = provider;
            iid_context_ = context;
        }
        use_tempaddr_ = *value;
        for (auto& a : addresses_)
        {
            if (!a.used || a.manual || wire::link_local(a.address))
            {
                continue;
            }
            if (a.temporary)
            {
                if (*value <= 0)
                {
                    remove_address(a);
                }
            }
            else
            {
                a.rotate = *value > 0 ? now_ : ~u64{0};
            }
        }
        return *value;
    }

    Status add_ipv6(const wire::Ipv6& ip, u8 prefix, ManualAddressOptions options = {})
    {
        if (prefix > 128 || wire::multicast(ip) || wire::unspecified(ip) || wire::loopback(ip) || wire::ipv4_mapped(ip))
        {
            return Status::invalid_argument("invalid IPv6 address");
        }
        if (!configured_ || !config_.ipv6 || !mtu6_)
        {
            return Status::not_initialized("IPv6 disabled");
        }
        if (!options.valid || options.preferred > options.valid)
        {
            return Status::invalid_argument("invalid IPv6 lifetimes");
        }
        auto* existing = find_address(ip);
        if (existing && (!options.replace || !existing->manual || existing->prefix != prefix))
        {
            return Status::already_exists("IPv6 address exists");
        }
        if (!existing && address_count_ == addresses_.size())
        {
            return Status::no_memory("IPv6 address table full");
        }
        if (prefix < 128 && !options.no_prefix_route)
        {
            const auto valid = std::max(lifetime(options.valid), shared_lifetime(ip, prefix));
            if (auto s = routes6_.add({ip, prefix, {}, 0, 256, RouteOrigin::manual_prefix, valid}); !s)
            {
                return s;
            }
        }
        if (!existing)
        {
            add_address(ip, prefix, lifetime(options.valid), lifetime(options.preferred));
            existing = find_address(ip);
        }
        auto& a = *existing;
        if (options.no_prefix_route)
        {
            release_prefix(a);
        }
        a.valid_until = lifetime(options.valid);
        a.preferred_until = lifetime(options.preferred);
        a.manual = true;
        a.nodad = options.nodad;
        a.no_prefix_route = options.no_prefix_route;
        if (a.nodad)
        {
            cancel_probe(a);
        }
        if (a.nodad || a.state == Ipv6AddressState::preferred || a.state == Ipv6AddressState::deprecated)
        {
            a.state = options.preferred ? Ipv6AddressState::preferred : Ipv6AddressState::deprecated;
        }
        a.rotate = ~u64{0};
        return Status::success();
    }

    Status remove_ipv6(const wire::Ipv6& ip, u8 prefix)
    {
        auto* a = find_address(ip);
        if (!a || a->prefix != prefix)
        {
            return Status::not_found("no such IPv6 address");
        }
        remove_address(*a);
        return Status::success();
    }

    Status add_route6(
        const wire::Ipv6& prefix,
        u8 length,
        std::optional<wire::Ipv6> gateway,
        u32 metric,
        std::optional<RouteChange> change = {}
    )
    {
        if (!up() || !config_.ipv6 || !mtu6_)
        {
            return Status::not_initialized("IPv6 interface down");
        }
        if (length > 128)
        {
            return Status::invalid_argument("invalid IPv6 route length");
        }
        if (gateway)
        {
            if (wire::multicast(*gateway) || wire::unspecified(*gateway) || wire::loopback(*gateway)
                || wire::ipv4_mapped(*gateway) || find_address(*gateway))
            {
                return Status::invalid_argument("invalid IPv6 gateway");
            }
            const auto next = routes6_.lookup(*gateway, now_);
            if (!next || next.value().gateway)
            {
                return Status::not_found("IPv6 gateway is not on link");
            }
        }
        const auto masked = mask_prefix(prefix, length);
        if (change)
        {
            return routes6_.install({masked, length, gateway, 0, metric}, *change);
        }
        bool exists = false;
        routes6_.each(
            [&](const auto& r)
            {
                exists |= r.origin == RouteOrigin::configured && r.prefix == masked && r.length == length
                          && r.gateway == gateway;
            }
        );
        if (exists)
        {
            return Status::already_exists("IPv6 route exists");
        }
        return routes6_.add({masked, length, gateway, 0, metric, RouteOrigin::configured});
    }

    Status remove_route6(
        const wire::Ipv6& prefix,
        u8 length,
        std::optional<wire::Ipv6> gateway,
        std::optional<u32> metric,
        u8 protocol = 0
    )
    {
        const auto masked = mask_prefix(prefix, length);
        bool removed = false;
        routes6_.remove_if(
            [&](const auto& r)
            {
                if (removed || (protocol && r.protocol != protocol) || r.origin != RouteOrigin::configured
                    || r.prefix != masked || r.length != length || (gateway && r.gateway != gateway)
                    || (metric && r.metric != *metric))
                {
                    return false;
                }
                removed = true;
                return true;
            }
        );
        return removed ? Status::success() : Status::not_found("no such IPv6 route");
    }

    // Administrative state (Linux IFF_UP).
    Status set_up(bool up)
    {
        if (!configured_)
        {
            return Status::not_initialized("network interface is not configured");
        }
        if (up == up_)
        {
            return Status::success();
        }
        up_ = up;
        if (!up)
        {
            routes4_.remove_if([](const auto& r) { return !r.retain_on_down; });
            refresh_gateway();
            fragments_.clear();
            lease_ = {};
            arp_.discard_pending();
            nd_.discard_pending();
            // A conflict could go unheard during the administrative outage.
            control_head_ = control_count_ = 0;
            dad_needs_rx_ = false;
            for (auto& a : std::span{addresses_}.first(address_end_))
            {
                a.dad_slot = control_capacity;
                if (a.used && a.state == Ipv6AddressState::tentative)
                {
                    a.dad_sent = a.dad_clock_pending = false;
                    a.dad_deadline = now_;
                }
            }
            return Status::success();
        }
        auto connected = connect_ipv4();
        if (!connected)
        {
            routes4_.remove_if([](const auto& r) { return r.origin == RouteOrigin::connected; });
            up_ = false;
        }
        return connected;
    }

    // Loss keeps addresses and routes, as on Linux. A returning link may lead to
    // another network: neighbours are resolved again, and what a router once
    // advertised expires soon unless a router here repeats it.
    void set_carrier(bool carrier, u64 now)
    {
        if (carrier == carrier_)
        {
            return;
        }
        carrier_ = carrier;
        if (!carrier || !configured_)
        {
            return;
        }
        advance(now);
        arp_.forget();
        nd_.forget();
        const u64 until = deadline(now_, carrier_confirm_ms);
        for (auto& a : std::span{addresses_}.first(address_end_))
        {
            // Open connections keep a deprecated address; new ones avoid it.
            // An address the user gave does not depend on a router.
            if (a.used && !a.manual && a.preferred_until != ~u64{0})
            {
                a.preferred_until = std::min(a.preferred_until, until);
            }
        }
        routes6_.expire_by(RouteOrigin::router_advertisement, until);
        for (auto& s : servers_)
        {
            s.expires = std::min(s.expires, until);
        }
        router_seen_ = false;
        solicitations_ = 0;
        solicit_deadline_ = now_;
    }

    // The limited broadcast or the directed broadcast of the IPv4 subnet.
    [[nodiscard]] bool broadcast(const wire::Ipv4& destination) const
    {
        return up() && (wire::broadcast(destination) || subnet_broadcast(destination));
    }

    [[nodiscard]] bool local(const wire::Ipv4& address) const
    {
        for (const auto& a : addresses4())
        {
            if (a.address == address)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool local(const wire::Ipv6& address) const
    {
        const auto* slot = find_address(address);
        return config_.ipv6 && slot && slot->state != Ipv6AddressState::tentative
               && slot->state != Ipv6AddressState::duplicated;
    }

    [[nodiscard]] bool routable(const wire::Ipv4& destination) const
    {
        return up() && unicast(destination) && !local(destination) && !subnet_broadcast(destination)
               && routes4_.lookup(destination, now_);
    }

    [[nodiscard]] bool routable(const wire::Ipv6& destination) const
    {
        return up() && config_.ipv6 && !wire::multicast(destination) && !wire::unspecified(destination)
               && !wire::loopback(destination) && !local(destination) && routes6_.lookup(destination, now_);
    }

    [[nodiscard]] Result<wire::Ipv4> source(const wire::Ipv4& destination) const
    {
        if (!config_.ipv4)
        {
            return Status::not_found("interface has no IPv4 address");
        }
        if (count4_ == 1)
        {
            return addresses4_[0].address;
        }
        const auto route = routes4_.lookup(destination, now_);
        const auto target = route ? route.value().next_hop : destination;
        // Prefer the longest matching next-hop subnet, then a preferred
        // address and finally the primary within that subnet.
        const Ipv4AddressSnapshot* best = &addresses4_[0];
        int rank = -1;
        for (const auto& a : addresses4())
        {
            const int match = wire::prefix_match(a.address, target, a.prefix) ? a.prefix + 1 : 0;
            const int score = 4 * match + (a.preferred_until > now_ ? 2 : 0) + !a.secondary;
            if (score > rank)
            {
                best = &a;
                rank = score;
            }
        }
        return best->address;
    }

    // RFC 6724 reduced to scope: link-local destinations use the link-local
    // address, others a preferred global, then a deprecated one.
    [[nodiscard]] Result<wire::Ipv6> source(const wire::Ipv6& destination) const
    {
        if (!config_.ipv6)
        {
            return Status::not_initialized("IPv6 disabled");
        }
        const bool link =
            wire::link_local(destination) || (wire::multicast(destination) && (destination[1] & 15u) <= 2);
        const Address* best = nullptr;
        for (const auto& a : std::span{addresses_}.first(address_end_))
        {
            if (!a.used || a.state == Ipv6AddressState::tentative || a.state == Ipv6AddressState::duplicated)
            {
                continue;
            }
            if (wire::link_local(a.address) != link)
            {
                continue;
            }
            if (!best || better_source(a, *best, destination))
            {
                best = &a;
            }
        }
        if (!best && !link)
        {
            return source(wire::Ipv6{0xfe, 0x80});
        }
        if (!best)
        {
            return Status::not_found("interface has no usable IPv6 address");
        }
        return best->address;
    }

    // Classifies one received frame. Link control (ARP, neighbour discovery,
    // echo) is answered here; transport packets are returned for delivery.
    Received receive(wire::Bytes frame, u64 now)
    {
        advance(now);
        add(stats_.received);
        if (!up())
        {
            return filtered();
        }
        auto ethernet = wire::ethernet(frame);
        if (!ethernet)
        {
            return dropped();
        }
        const auto& eth = ethernet.value();
        if (wire::multicast(eth.source) || eth.source == config_.mac)
        {
            return dropped();
        }
        const bool group = wire::multicast(eth.destination);
        if (eth.destination != config_.mac && !accept_group(eth.destination))
        {
            return filtered();
        }
        if (eth.type == wire::ethertype_arp)
        {
            receive_arp(eth);
            return consumed();
        }
        if (eth.type == wire::ethertype_ipv4)
        {
            if (group && eth.destination != wire::broadcast_mac
                && (eth.payload.size() < 20
                    || eth.destination
                           != wire::
                               Mac{1,
                                   0,
                                   0x5e,
                                   static_cast<u8>(wire::byte(eth.payload, 17) & 127),
                                   wire::byte(eth.payload, 18),
                                   wire::byte(eth.payload, 19)}
                    || (wire::byte(eth.payload, 16) & 240) != 224))
            {
                return filtered();
            }
            return receive_ipv4(eth.payload, group);
        }
        if (eth.type == wire::ethertype_ipv6)
        {
            if (group
                && (eth.payload.size() < 40 || wire::byte(eth.payload, 24) != 255
                    || eth.destination
                           != wire::Mac{
                               0x33,
                               0x33,
                               wire::byte(eth.payload, 36),
                               wire::byte(eth.payload, 37),
                               wire::byte(eth.payload, 38),
                               wire::byte(eth.payload, 39)
                           }))
            {
                return filtered();
            }
            return receive_ipv6(eth.payload, group);
        }
        return filtered();
    }

    // An upper layer found no receiver for a delivered packet: answer with
    // port unreachable unless RFC 1122 / RFC 4443 section 2.4(e) forbid it.
    void unreachable(const Received& received)
    {
        if (received.multicast || (received.family != Delivery::ipv4 && received.family != Delivery::ipv6))
        {
            return;
        }
        if (received.family == Delivery::ipv4)
        {
            auto ip = wire::ipv4(received.packet);
            if (!ip)
            {
                return;
            }
            auto checked = received;
            checked.v4 = ip.value();
            return unreachable_checked(checked);
        }
        auto ip = wire::ipv6(received.packet);
        if (!ip)
        {
            return;
        }
        auto checked = received;
        checked.v6 = ip.value();
        unreachable_checked(checked);
    }

private:
    friend class NativeTcpEthernetExecutor;

    void unreachable_checked(const Received& received)
    {
        if (received.multicast)
        {
            return;
        }
        if (received.family == Delivery::ipv4)
        {
            if (received.v4.protocol == wire::protocol_icmp || !unicast(received.v4.source)
                || !local(received.v4.destination))
            {
                return;
            }
            send_error<wire::Ipv4Family>(
                received.v4.destination,
                received.v4.source,
                wire::icmpv4::unreachable,
                wire::icmpv4::port_unreachable,
                received.packet
            );
            return;
        }
        if (received.v6.protocol == wire::protocol_icmpv6 || wire::unspecified(received.v6.source))
        {
            return;
        }
        send_error<wire::Ipv6Family>(
            received.v6.destination,
            received.v6.source,
            wire::icmpv6::unreachable,
            wire::icmpv6::port_unreachable,
            received.packet
        );
    }

public:
    // `frame` holds a network-layer packet of `length` bytes at offset 14.
    // Returns the frame length ready to transmit, or 0 when the packet is
    // held for neighbour resolution (or dropped by it, which is counted).
    Result<usize> output(std::span<std::byte> frame, usize length, bool require_hold = false)
    {
        if (!configured_)
        {
            return Status::not_initialized("network interface is not configured");
        }
        if (!up_)
        {
            return Status::not_initialized("network interface is down");
        }
        if (frame.size() < minimum_frame || length > frame.size() - 14 || length > config_.mtu)
        {
            return Status::overflow("packet exceeds the interface frame");
        }
        const wire::Bytes packet{frame.data() + 14, length};
        const u8 version = wire::ip_version(packet);
        if (version == 4 && length >= 20)
        {
            wire::Ipv4 source{}, destination{};
            for (usize i = 0; i < 4; ++i)
            {
                source[i] = std::to_integer<u8>(packet[12 + i]);
                destination[i] = std::to_integer<u8>(packet[16 + i]);
            }
            // A source the interface no longer holds (an address replaced
            // under an open connection) never leaves; 0.0.0.0 does (DHCP).
            if (!wire::unspecified(source) && !local(source))
            {
                add(stats_.dropped);
                return Status::invalid_argument("IPv4 source is not local");
            }
            if (wire::broadcast(destination) || subnet_broadcast(destination))
            {
                return finish(frame, length, wire::broadcast_mac, wire::ethertype_ipv4);
            }
            if (wire::multicast(destination))
            {
                return finish(
                    frame,
                    length,
                    {0x01, 0x00, 0x5e, static_cast<u8>(destination[1] & 0x7fu), destination[2], destination[3]},
                    wire::ethertype_ipv4
                );
            }
            return routed<wire::Ipv4>(frame, length, destination, routes4_, arp_, wire::ethertype_ipv4, require_hold);
        }
        if (version == 6 && length >= 40)
        {
            if (!config_.ipv6)
            {
                return Status::not_initialized("IPv6 disabled");
            }
            wire::Ipv6 source{}, destination{};
            for (usize i = 0; i < 16; ++i)
            {
                source[i] = std::to_integer<u8>(packet[8 + i]);
                destination[i] = std::to_integer<u8>(packet[24 + i]);
            }
            if (!wire::unspecified(source) && !local(source))
            {
                return Status::invalid_argument("IPv6 source is not local");
            }
            if (wire::multicast(destination))
            {
                return finish(frame, length, wire::multicast_mac(destination), wire::ethertype_ipv6);
            }
            return routed<wire::Ipv6>(frame, length, destination, routes6_, nd_, wire::ethertype_ipv6, require_hold);
        }
        return Status::invalid_argument("packet is not IPv4 or IPv6");
    }

    Result<usize> fragment(wire::Bytes packet, u16 mtu)
    {
        if (mtu < 576 || mtu > config_.mtu || packet.size() > 4096 + 28 || packet.size() <= mtu
            || wire::byte(packet, 0) != 0x45 || wire::be16(packet, 6))
        {
            return Status::message_size("invalid IPv4 fragmentation request");
        }
        const auto body = packet.subspan(20);
        const usize stride = (mtu - 20) & ~usize{7};
        const usize pieces = (body.size() + stride - 1) / stride;
        if (pieces > Arp::per_neighbour_pending)
        {
            return Status::message_size("too many IPv4 fragments");
        }
        if (pieces > control_capacity - control_count_)
        {
            return Status::no_space("fragment queue full");
        }
        for (usize offset = 0; offset < body.size(); offset += stride)
        {
            auto ip = std::span{scratch_}.subspan(14);
            const usize n = std::min(stride, body.size() - offset);
            bulk::copy(ip.data(), packet.data(), 20);
            bulk::copy(ip.data() + 20, body.data() + offset, n);
            wire::be16(ip, 2, static_cast<u16>(n + 20));
            wire::be16(ip, 6, static_cast<u16>((offset / 8) | (offset + n < body.size() ? 0x2000 : 0)));
            wire::be16(ip, 10, 0);
            wire::be16(ip, 10, wire::checksum(ip.first(20)));
            auto result = output(scratch_, 20 + n, true);
            if (!result)
            {
                return result.status();
            }
            if (result.value())
            {
                push(result);
            }
        }
        return usize{0};
    }

    // Diagnostic echo request; the reply is recorded in last_echo_reply().
    template <wire::AddressFamily Family>
    Status ping(const typename Family::Address& destination, u16 identifier, u16 sequence, wire::Bytes payload)
    {
        auto from = source(destination);
        if (!from)
        {
            return from.status();
        }
        auto built = wire::build_icmp<Family>(
            std::span{scratch_}.subspan(14),
            from.value(),
            destination,
            default_hop_limit,
            next_identification(),
            Family::version == 6 ? wire::icmpv6::echo_request : wire::icmpv4::echo_request,
            0,
            (u32{identifier} << 16) | sequence,
            payload
        );
        if (!built)
        {
            return built.status();
        }
        return send(built.value());
    }

    // Timers: duplicate address detection, router solicitation, neighbour
    // probes and route/address lifetimes.
    Status tick(u64 now, bool receive_drained = true)
    {
        advance(now);
        if (!up())
        {
            return Status::success();
        }
        dad_needs_rx_ = false;
        if (config_.ipv6 && use_tempaddr_ > 0)
        {
            rotate_addresses();
        }
        if (config_.ipv6 && address_count_)
        {
            for (auto& a : std::span{addresses_}.first(address_end_))
            {
                if (!a.used)
                {
                    continue;
                }
                if (a.state != Ipv6AddressState::tentative || a.dad_slot != control_capacity || now_ < a.dad_deadline)
                {
                    continue;
                }
                if (a.dad_sent)
                {
                    if (a.dad_clock_pending)
                    {
                        a.dad_clock_pending = false;
                        a.dad_deadline = deadline(now_, dad_retransmit_ms);
                        continue;
                    }
                    dad_needs_rx_ = true;
                    continue;
                }
                auto built = wire::build_neighbor_solicitation(
                    std::span{scratch_}.subspan(14),
                    {},
                    wire::solicited_node(a.address),
                    a.address,
                    {}
                );
                const auto queued = control_count_;
                if (built && send(built.value()) && control_count_ > queued)
                {
                    a.dad_slot = (control_head_ + queued) % control_capacity;
                }
            }
        }

        if (lease_.state == LeaseState::probing && lease_.slot == control_capacity && now_ >= lease_.due
            && control_count_ < control_capacity)
        {
            if (lease_.sample)
            {
                lease_.sample = false;
                lease_.due = deadline(now_, lease_.sent == 3 ? 2000 : 1000);
            }
            else if (lease_.sent < 3)
            {
                auto built = wire::build_arp(std::span{scratch_}.subspan(14), 1, config_.mac, {}, {}, lease_.candidate);
                if (built)
                {
                    lease_.slot = (control_head_ + control_count_) % control_capacity;
                    push(finish(scratch_, built.value(), wire::broadcast_mac, wire::ethertype_arp));
                }
            }
        }
        if (lease_.state == LeaseState::probing && lease_.sent == 3 && !lease_.sample && now_ >= lease_.due)
        {
            dad_needs_rx_ = true;
        }
        if (receive_drained)
        {
            finish_receive();
        }
        solicit_router();
        if (control_count_ < control_capacity && multicast_.due(now_))
        {
            auto link = source(wire::all_nodes);
            multicast_.report(
                now_,
                std::span{scratch_}.subspan(14),
                config_.ipv4 ? config_.ipv4->address : wire::Ipv4{},
                link ? link.value() : wire::Ipv6{},
                [&](usize n) { return control_count_ < control_capacity && send(n); }
            );
        }
        std::array<Solicitation<wire::Ipv4>, control_capacity> arp{};
        auto due4 = arp_.tick(now_, std::span{arp}.first(control_capacity - control_count_));
        if (!due4)
        {
            return due4.status();
        }
        for (usize i = 0; i < due4.value(); ++i)
        {
            solicit(arp[i]);
        }
        if (!config_.ipv6)
        {
            return Status::success();
        }
        std::array<Solicitation<wire::Ipv6>, control_capacity> nd{};
        // A gateway without an entry has not failed. Its route may be as new as the advertisement.
        std::array<wire::Ipv6, decltype(routes6_)::capacity> known{};
        usize gateways = 0;
        const auto failed = nd_.stats().failed;
        routes6_.each(
            [&](const auto& r)
            {
                if (r.gateway && r.origin == RouteOrigin::router_advertisement && nd_.find(*r.gateway))
                {
                    known[gateways++] = *r.gateway;
                }
            }
        );
        auto due6 = nd_.tick(now_, std::span{nd}.first(control_capacity - control_count_));
        if (!due6)
        {
            return due6.status();
        }
        if (failed != nd_.stats().failed)
        {
            const auto lost = routes6_.remove_if(
                [&](const auto& r)
                {
                    return r.gateway && r.origin == RouteOrigin::router_advertisement && !nd_.find(*r.gateway)
                           && std::ranges::find(known.begin(), known.begin() + gateways, *r.gateway)
                                  != known.begin() + gateways;
                }
            );
            if (lost)
            {
                router_seen_ = false;
                solicitations_ = 0;
                solicit_deadline_ = now_;
            }
        }
        for (usize i = 0; i < due6.value(); ++i)
        {
            solicit(nd[i]);
        }
        return Status::success();
    }

    // Only promotion needs proof that no conflict is waiting in RX.
    void finish_receive()
    {
        if (!dad_needs_rx_)
        {
            return;
        }
        if (lease_.state == LeaseState::probing && lease_.sent == 3 && !lease_.sample && now_ >= lease_.due)
        {
            lease_.state = LeaseState::available;
            lease_.due = deadline(now_, 10000);
        }
        dad_needs_rx_ = false;
        for (auto& a : std::span{addresses_}.first(address_end_))
        {
            if (!config_.ipv6 || !a.used || a.state != Ipv6AddressState::tentative || !a.dad_sent || a.dad_clock_pending
                || now_ < a.dad_deadline)
            {
                continue;
            }
            a.state = now_ >= a.preferred_until ? Ipv6AddressState::deprecated : Ipv6AddressState::preferred;
            if (wire::link_local(a.address))
            {
                solicit_deadline_ = now_;
                solicit_router();
            }
        }
    }

    [[nodiscard]] std::optional<u64> next_deadline() const
    {
        std::optional<u64> next;
        const auto take = [&next](std::optional<u64> value)
        {
            if (value && (!next || *value < *next))
            {
                next = value;
            }
        };
        const bool space = control_count_ < control_capacity;
        if (up())
        {
            if (space && lease_.state == LeaseState::probing && lease_.slot == control_capacity)
            {
                take(lease_.due);
            }
            if (space)
            {
                take(multicast_.deadline());
            }
            take(arp_.next_deadline(space));
            if (config_.ipv6)
            {
                take(nd_.next_deadline(space));
            }
        }
        each_server([&](const auto& s) { take(s.expires); });
        for (const auto& a : addresses4())
        {
            if (a.valid_until != ~u64{0})
            {
                take(a.valid_until);
            }
            if (a.preferred_until > now_ && a.preferred_until != ~u64{0})
            {
                take(a.preferred_until);
            }
        }
        take(routes4_.next_expiry());
        take(routes6_.next_expiry());
        for (const auto& a : std::span{addresses_}.first(address_end_))
        {
            if (a.used)
            {
                if (config_.ipv6 && up() && (a.dad_sent || space) && a.state == Ipv6AddressState::tentative
                    && a.dad_slot == control_capacity)
                {
                    take(a.dad_deadline);
                }
                if (up() && a.rotate != ~u64{0})
                {
                    take(a.rotate);
                }
                if (a.valid_until != ~u64{0})
                {
                    take(a.valid_until);
                }
                if (a.state == Ipv6AddressState::preferred && a.preferred_until != ~u64{0})
                {
                    take(a.preferred_until);
                }
            }
        }
        if (up() && config_.ipv6 && accept_ra_ && solicitations_ < router_solicitations && !router_seen_ && space
            && solicit_deadline_ != ~u64{0} && source(wire::all_routers))
        {
            take(solicit_deadline_);
        }
        return next;
    }

    // Frames this interface originated, oldest first.
    [[nodiscard]] std::optional<wire::Bytes> control() const
    {
        if (!up() || !control_count_)
        {
            return {};
        }
        const auto& f = control_[control_head_];
        return wire::Bytes{f.bytes.data(), f.length};
    }

    [[nodiscard]] usize control_pending() const
    {
        return control_count_;
    }

    [[nodiscard]] bool dad_needs_rx() const
    {
        return dad_needs_rx_;
    }

    void pop_control(bool sample_next_tick = false)
    {
        if (!control_count_)
        {
            return;
        }
        if (lease_.slot == control_head_)
        {
            lease_.slot = control_capacity;
            ++lease_.sent;
            lease_.sample = sample_next_tick;
            lease_.due = sample_next_tick ? now_ : deadline(now_, lease_.sent == 3 ? 2000 : 1000);
        }
        // Only driver acceptance starts the conflict response interval.
        for (auto& a : std::span{addresses_}.first(address_end_))
        {
            if (a.dad_slot == control_head_)
            {
                a.dad_slot = control_capacity;
                a.dad_sent = true;
                // The executor sampled time before entering the driver.
                a.dad_clock_pending = sample_next_tick;
                a.dad_deadline = sample_next_tick ? now_ : deadline(now_, dad_retransmit_ms);
            }
        }
        control_head_ = (control_head_ + 1) % control_capacity;
        --control_count_;
        add(stats_.control_sent);
    }

    // Offers packets held for resolution as complete frames; the sink returns
    // false to keep one (no transmit credit) and stop.
    template <class Sink>
    requires requires(Sink& sink, wire::Bytes frame) {
        { sink(frame) } -> std::same_as<bool>;
    }
    usize flush(Sink&& sink)
    {
        const auto emit = [this, &sink](const wire::Mac& mac, wire::Bytes packet, u16 type)
        {
            bulk::copy(flush_.data() + 14, packet.data(), packet.size());
            auto length = finish(flush_, packet.size(), mac, type);
            return length && sink(wire::Bytes{flush_.data(), length.value()});
        };
        usize sent = arp_.flush([&](const wire::Mac& mac, const wire::Ipv4&, wire::Bytes p)
                                { return emit(mac, p, wire::ethertype_ipv4); });
        sent += nd_.flush([&](const wire::Mac& mac, const wire::Ipv6&, wire::Bytes p)
                          { return emit(mac, p, wire::ethertype_ipv6); });
        return sent;
    }

    // Upper-layer reachability confirmation (TCP forward progress).
    void confirm(const wire::Ipv4& neighbour)
    {
        arp_.confirm(neighbour, now_);
    }

    void confirm(const wire::Ipv6& neighbour)
    {
        nd_.confirm(neighbour, now_);
    }

private:
    struct Address
    {
        bool used{};
        wire::Ipv6 address{};
        u8 prefix{};
        Ipv6AddressState state{};
        u64 valid_until{}, preferred_until{}, dad_deadline{};
        u8 dad_slot{control_capacity};
        bool dad_sent{}, dad_clock_pending{}, temporary{}, manual{}, nodad{}, no_prefix_route{};
        u64 created{}, rotate{~u64{0}};
    };

    // RFC 6724 section 5: state, kind of address (rule 6), temporary, prefix.
    // Only the first 64 bits count, so that interface identifiers never decide.
    bool better_source(const Address& a, const Address& best, const wire::Ipv6& destination) const
    {
        if (a.state != best.state)
        {
            return a.state == Ipv6AddressState::preferred;
        }
        const auto local = [](const wire::Ipv6& address) { return (address[0] & 0xfeu) == 0xfcu; };
        const bool wanted = local(destination);
        if (local(a.address) != local(best.address))
        {
            return local(a.address) == wanted;
        }
        if (a.temporary != best.temporary)
        {
            return a.temporary == (use_tempaddr_ > 1);
        }
        for (usize i = 0; i < 8; ++i)
        {
            const u32 left = a.address[i] ^ u32 { destination[i] }, right = best.address[i] ^ u32 { destination[i] };
            if (left != right)
            {
                // More leading zeros, without a bit scan that may call libgcc.
                return left < right && left < (left ^ right);
            }
        }
        return false;
    }

    struct Frame
    {
        usize length{};
        std::array<std::byte, frame_capacity> bytes{};
    };

    static void add(u64& value)
    {
        if (value != ~u64{0})
        {
            ++value;
        }
    }

    static constexpr u64 deadline(u64 now, u64 delay)
    {
        return now > ~u64{0} - delay ? ~u64{0} : now + delay;
    }

    static bool unicast(const wire::Ipv4& a)
    {
        return !wire::unspecified(a) && !wire::multicast(a) && !wire::broadcast(a) && !wire::loopback(a) && a[0] < 240;
    }

    [[nodiscard]] u64 lifetime(u32 seconds) const
    {
        return seconds == ~u32{0} ? ~u64{0} : deadline(now_, u64{seconds} * 1000);
    }

    void advance(u64 now)
    {
        if (now <= now_)
        {
            return;
        }
        // Expire before delivery or renewal, even while the link is down.
        now_ = now;
        for (usize i = count4_; i; --i)
        {
            const auto& a = addresses4_[i - 1];
            if (a.valid_until != ~u64{0} && now_ >= a.valid_until)
            {
                static_cast<void>(remove_ipv4(a.address, a.prefix));
            }
        }
        routes4_.expire(now_);
        routes6_.expire(now_);
        if (address_count_)
        {
            for (auto& a : std::span{addresses_}.first(address_end_))
            {
                if (!a.used)
                {
                    continue;
                }
                if (now_ >= a.valid_until)
                {
                    remove_address(a);
                    continue;
                }
                if (a.state == Ipv6AddressState::preferred && now_ >= a.preferred_until)
                {
                    a.state = Ipv6AddressState::deprecated;
                }
            }
        }
    }

    Received filtered()
    {
        add(stats_.filtered);
        return {};
    }

    static Received consumed()
    {
        return {Delivery::control};
    }

    Received dropped()
    {
        add(stats_.dropped);
        return {};
    }

    u16 next_identification()
    {
        return ++identification_;
    }

    bool subnet_broadcast(const wire::Ipv4& a) const
    {
        for (const auto& v4 : addresses4())
        {
            if (!v4.prefix || v4.prefix >= 31 || !wire::prefix_match(a, v4.address, v4.prefix))
            {
                continue;
            }
            u8 bit = v4.prefix;
            while (bit < 32 && ((a[bit / 8] >> (7 - bit % 8)) & 1u))
            {
                ++bit;
            }
            if (bit == 32)
            {
                return true;
            }
        }
        return false;
    }

    bool accept_group(const wire::Mac& mac) const
    {
        if (mac == wire::broadcast_mac)
        {
            return true;
        }
        if (mac[0] == 1 && mac[1] == 0 && mac[2] == 0x5e && mac[3] < 128)
        {
            return true;
        }
        if (config_.ipv6 && mac[0] == 0x33 && mac[1] == 0x33)
        {
            return true;
        }
        return false;
    }

    const Address* find_address(const wire::Ipv6& address) const
    {
        for (const auto& a : std::span{addresses_}.first(address_end_))
        {
            if (a.used && a.address == address)
            {
                return &a;
            }
        }
        return nullptr;
    }

    Address* find_address(const wire::Ipv6& address)
    {
        for (auto& a : std::span{addresses_}.first(address_end_))
        {
            if (a.used && a.address == address)
            {
                return &a;
            }
        }
        return nullptr;
    }

    bool joined(const wire::Ipv6& group) const
    {
        if (group == wire::all_nodes || multicast_.joined(group))
        {
            return true;
        }
        for (const auto& a : std::span{addresses_}.first(address_end_))
        {
            if (a.used && a.state != Ipv6AddressState::duplicated && group == wire::solicited_node(a.address))
            {
                return true;
            }
        }
        return false;
    }

    void add_address(const wire::Ipv6& address, u8 prefix, u64 valid, u64 preferred, bool temporary = false)
    {
        if (auto* existing = find_address(address))
        {
            if (existing->manual)
            {
                return;
            }
            // Unauthenticated advertisements cannot cut a long lease below two hours.
            const u64 floor = deadline(now_, 7200000);
            if (valid > floor || valid > existing->valid_until)
            {
                existing->valid_until = valid;
            }
            else if (existing->valid_until > floor)
            {
                existing->valid_until = floor;
            }
            existing->preferred_until = preferred;
            if (existing->state == Ipv6AddressState::preferred || existing->state == Ipv6AddressState::deprecated)
            {
                existing->state = preferred > now_ ? Ipv6AddressState::preferred : Ipv6AddressState::deprecated;
            }
            if (use_tempaddr_ > 0 && !temporary && preferred > now_)
            {
                existing->rotate = now_;
            }
            return;
        }
        if (valid <= now_)
        {
            return;
        }
        for (auto& a : addresses_)
        {
            if (!a.used)
            {
                ++address_count_;
                address_end_ = std::max(address_end_, static_cast<usize>(&a - addresses_.data()) + 1);
                a = {true, address, prefix, Ipv6AddressState::tentative, valid, preferred, now_};
                a.temporary = temporary;
                a.created = now_;
                if (use_tempaddr_ > 0 && !temporary && !wire::link_local(address))
                {
                    a.rotate = now_;
                }
                return;
            }
        }
    }

    void rotate_addresses()
    {
        for (auto& a : std::span{addresses_}.first(address_end_))
        {
            if (!a.used || a.temporary || a.rotate > now_)
            {
                continue;
            }
            a.rotate = ~u64{0};
            if (a.preferred_until <= now_ || a.state == Ipv6AddressState::duplicated || wire::link_local(a.address))
            {
                continue;
            }
            for (const auto& t : std::span{addresses_}.first(address_end_))
            {
                if (t.used && t.temporary && wire::prefix_match(a.address, t.address, 64)
                    && t.state != Ipv6AddressState::duplicated && t.preferred_until > now_)
                {
                    a.rotate = t.preferred_until;
                }
            }
            if (a.rotate != ~u64{0})
            {
                continue;
            }
            a.rotate = deadline(now_, 60000);
            if (address_count_ == addresses_.size())
            {
                continue;
            }
            const auto iid = config_.temporary_iid ? config_.temporary_iid() : iid_provider_(iid_context_);
            if (!iid || !*iid)
            {
                continue;
            }
            auto next = a.address;
            for (usize i = 0; i < 8; ++i)
            {
                next[15 - i] = static_cast<u8>(*iid >> (8 * i));
            }
            next[8] &= 0xfd;
            if (find_address(next))
            {
                continue;
            }
            a.rotate = std::min(a.preferred_until, deadline(now_, 86400000));
            add_address(next, 64, std::min(a.valid_until, deadline(now_, 172800000)), a.rotate, true);
        }
    }

    void learn_server(const wire::RecursiveServer& s, const wire::Ipv6& router)
    {
        auto* oldest = &servers_[0];
        for (auto& slot : servers_)
        {
            if (slot.address == s.address && slot.router == router)
            {
                oldest = &slot;
                break;
            }
            if (slot.expires < oldest->expires)
            {
                oldest = &slot;
            }
        }
        if (s.lifetime || (oldest->address == s.address && oldest->router == router))
        {
            *oldest = {s.address, router, s.lifetime == ~u32{0} ? ~u64{0} : deadline(now_, u64{s.lifetime} * 1000)};
        }
    }

    u64 shared_lifetime(const wire::Ipv6& ip, u8 prefix) const
    {
        u64 valid{};
        for (const auto& other : addresses_)
        {
            if (other.used && other.address != ip && other.manual && !other.no_prefix_route && other.prefix == prefix
                && wire::prefix_match(other.address, ip, prefix))
            {
                valid = std::max(valid, other.valid_until);
            }
        }
        return valid;
    }

    void release_prefix(const Address& a)
    {
        if (a.manual && !a.no_prefix_route && a.prefix < 128)
        {
            const auto valid = shared_lifetime(a.address, a.prefix);
            if (valid > now_)
            {
                static_cast<void>(routes6_.add({a.address, a.prefix, {}, 0, 256, RouteOrigin::manual_prefix, valid}));
            }
            else
            {
                static_cast<void>(routes6_.remove(a.address, a.prefix, {}, 0, RouteOrigin::manual_prefix));
            }
        }
    }

    void restart_solicitations()
    {
        router_seen_ = false;
        solicitations_ = 0;
        solicit_deadline_ = now_;
    }

    void discard_ipv6_control(bool solicitations_only)
    {
        for (usize n = control_count_; n; --n)
        {
            const auto slot = (control_head_ + n - 1) % control_capacity;
            const auto& frame = control_[slot];
            if (frame.length >= 55 && wire::be16(frame.bytes, 12) == wire::ethertype_ipv6
                && (!solicitations_only
                    || (wire::byte(frame.bytes, 20) == wire::protocol_icmpv6
                        && wire::byte(frame.bytes, 54) == wire::icmpv6::router_solicitation)))
            {
                discard_control(slot);
            }
        }
    }

    void suspend_ipv6()
    {
        config_.ipv6 = false;
        nd_.discard_pending();
        servers_ = {};
        routes6_.remove_if([](const auto& r) { return r.origin == RouteOrigin::router_advertisement; });
        for (auto& a : addresses_)
        {
            if (!a.used)
            {
                continue;
            }
            if (!a.manual && !wire::link_local(a.address))
            {
                remove_address(a);
                continue;
            }
            cancel_probe(a);
            if (!a.nodad && a.state != Ipv6AddressState::duplicated)
            {
                a.state = Ipv6AddressState::tentative;
                a.dad_sent = a.dad_clock_pending = false;
                a.dad_deadline = now_;
            }
        }
        discard_ipv6_control(false);
    }

    Status resume_ipv6()
    {
        if (config_.mtu < 1280)
        {
            return Status::invalid_argument("IPv6 needs MTU 1280");
        }
        const auto link = wire::link_local_from_mac(config_.mac);
        if (!find_address(link) && address_count_ == addresses_.size())
        {
            return Status::no_space("IPv6 address table full");
        }
        if (auto status = routes6_.add({{0xfe, 0x80}, 64, {}, 0, 256, RouteOrigin::connected}); !status)
        {
            return Status::no_space("IPv6 route table full");
        }
        if (!find_address(link))
        {
            add_address(link, 64, ~u64{0}, ~u64{0});
        }
        mtu6_ = config_.mtu;
        config_.ipv6 = true;
        restart_solicitations();
        return Status::success();
    }

    // Move the queue tail together with the transmit completion owners.
    void discard_control(usize slot)
    {
        const usize last = (control_head_ + control_count_ - 1) % control_capacity;
        while (slot != last)
        {
            const usize next = (slot + 1) % control_capacity;
            control_[slot] = control_[next];
            if (lease_.slot == next)
            {
                lease_.slot = slot;
            }
            for (auto& address : addresses_)
            {
                if (address.dad_slot == next)
                {
                    address.dad_slot = slot;
                }
            }
            slot = next;
        }
        --control_count_;
    }

    void cancel_probe(Address& a)
    {
        if (a.dad_slot != control_capacity)
        {
            discard_control(a.dad_slot);
            a.dad_slot = control_capacity;
        }
    }

    void remove_address(Address& a)
    {
        cancel_probe(a);
        release_prefix(a);
        --address_count_;
        a = {};
        while (address_end_ && !addresses_[address_end_ - 1].used)
        {
            --address_end_;
        }
    }

    void classify_ipv4()
    {
        for (usize i = 0; i < count4_; ++i)
        {
            auto& a = addresses4_[i];
            a.secondary = false;
            for (const auto& earlier : addresses4().first(i))
            {
                if (earlier.covers(a.address, a.prefix))
                {
                    a.secondary = true;
                    break;
                }
            }
        }
        if (!count4_)
        {
            config_.ipv4.reset();
        }
        else
        {
            if (!config_.ipv4)
            {
                config_.ipv4.emplace();
            }
            config_.ipv4->address = addresses4_[0].address;
            config_.ipv4->prefix = addresses4_[0].prefix;
        }
        refresh_gateway();
    }

    void retire_ipv4(wire::Ipv4 old, u8 prefix)
    {
        fragments_.clear();
        const auto removed = [&](wire::Bytes packet)
        {
            auto ip = wire::ipv4(packet, true);
            return ip && ip.value().source == old;
        };
        // A queued reply must not continue to claim a removed address.
        for (usize n = control_count_; n; --n)
        {
            const auto slot = (control_head_ + n - 1) % control_capacity;
            const auto& frame = control_[slot];
            const auto type = wire::be16(frame.bytes, 12);
            auto packet = wire::Bytes{frame.bytes}.subspan(14, frame.length - 14);
            if (type == wire::ethertype_arp)
            {
                auto arp = wire::arp(packet);
                if (arp && arp.value().sender_ip == old)
                {
                    discard_control(slot);
                }
            }
            else if (type == wire::ethertype_ipv4 && removed(packet))
            {
                discard_control(slot);
            }
        }
        if (!count4_)
        {
            arp_.discard_pending();
        }
        else
        {
            arp_.discard_pending_if(removed);
        }
        routes4_.remove_if(
            [&](const auto& r)
            {
                if (!count4_)
                {
                    return true;
                }
                if (r.origin != RouteOrigin::connected && (!r.gateway || !wire::prefix_match(old, *r.gateway, prefix)))
                {
                    return false;
                }
                for (const auto& a : addresses4())
                {
                    if (r.gateway ? wire::prefix_match(a.address, *r.gateway, a.prefix) : a.covers(r.prefix, r.length))
                    {
                        return false;
                    }
                }
                return true;
            }
        );
        classify_ipv4();
    }

    Status assign_ipv4(usize slot, wire::Ipv4 address, u8 prefix, ManualAddressOptions options, std::string_view label)
    {
        if (!configured_)
        {
            return Status::not_initialized("network interface is not configured");
        }
        if (prefix > 32 || !unicast(address) || !options.valid || options.preferred > options.valid
            || (!label.empty() && !valid_label(label)))
        {
            return Status::invalid_argument("invalid IPv4 interface address");
        }
        if (slot == max_ipv4_addresses)
        {
            return Status::no_memory("IPv4 address table is full");
        }
        const bool adding = slot == count4_;
        auto& a = addresses4_[slot];
        const bool changed = adding || a.address != address || a.prefix != prefix;
        if (changed)
        {
            bool shared = false;
            usize primaries = 0;
            for (const auto& other : addresses4())
            {
                if (&other != &a && other.address == address)
                {
                    return Status::already_exists("IPv4 address exists");
                }
                shared |= other.covers(address, prefix);
                primaries += !other.secondary;
            }
            // Reserve before publishing. While down, retained routes must
            // leave room for every connected prefix on the next up.
            const bool replacing_last = !adding && count4_ == 1;
            if (replacing_last)
            {
                // Preserve the legacy ioctl flush on replacement of the
                // sole address. The empty route table guarantees room.
                routes4_.remove_if([](const auto&) { return true; });
                config_.ipv4.reset();
            }
            if (!shared || replacing_last)
            {
                if (up_)
                {
                    if (auto status = routes4_.add({address, prefix, {}, 0, 0, RouteOrigin::connected}); !status)
                    {
                        return status;
                    }
                }
                else if (routes4_.size() + primaries >= routes4_.capacity)
                {
                    return Status::no_memory("no room for connected route");
                }
            }
            if (adding)
            {
                ++count4_;
            }
            const auto old = a;
            a = {address, prefix};
            if (lease_.candidate == address)
            {
                if (lease_.slot != control_capacity)
                {
                    discard_control(lease_.slot);
                }
                lease_ = {};
            }
            if (!adding)
            {
                retire_ipv4(old.address, old.prefix);
            }
            else
            {
                classify_ipv4();
            }
        }
        a.valid_until = lifetime(options.valid);
        a.preferred_until = lifetime(options.preferred);
        if (!label.empty())
        {
            a.label = {};
            std::copy(label.begin(), label.end(), a.label.begin());
        }
        return {};
    }

    Status connect_ipv4()
    {
        for (const auto& a : addresses4())
        {
            if (!a.secondary)
            {
                if (auto s = routes4_.add({a.address, a.prefix, {}, 0, 0, RouteOrigin::connected}); !s)
                {
                    return s;
                }
            }
        }
        return {};
    }

    // The configuration view keeps the gateway of the preferred default route.
    void refresh_gateway()
    {
        if (!config_.ipv4)
        {
            return;
        }
        std::optional<wire::Ipv4> gateway;
        u32 metric{};
        routes4_.each(
            [&](const Route<wire::Ipv4>& r)
            {
                if (!r.length && r.gateway && (!gateway || r.metric < metric))
                {
                    gateway = r.gateway;
                    metric = r.metric;
                }
            }
        );
        config_.ipv4->gateway = gateway;
    }

    void receive_arp(const wire::Ethernet& eth)
    {
        auto parsed = wire::arp(eth.payload);
        if (!parsed)
        {
            add(stats_.dropped);
            return;
        }
        const auto& arp = parsed.value();
        if (arp.sender_mac != eth.source || wire::multicast(arp.sender_mac))
        {
            add(stats_.dropped);
            return;
        }
        if ((lease_.state == LeaseState::probing || lease_.state == LeaseState::available)
            && (arp.sender_ip == lease_.candidate
                || (arp.operation == 1 && wire::unspecified(arp.sender_ip) && arp.target_ip == lease_.candidate)))
        {
            lease_.state = LeaseState::conflict;
            lease_.slot = control_capacity;
            lease_.due = deadline(now_, 10000);
            add(stats_.arp_conflicts);
        }
        if (!config_.ipv4)
        {
            return;
        }
        const auto& self = arp.target_ip;
        if (local(arp.sender_ip))
        {
            add(stats_.arp_conflicts);
            return;
        }
        const bool target = local(self);
        if (arp.operation == 1)
        {
            add(stats_.arp_requests);
        }
        else
        {
            add(stats_.arp_replies);
        }
        // RFC 826: merge into a known entry; create one only when addressed to us.
        if (unicast(arp.sender_ip) && (target || arp_.find(arp.sender_ip)))
        {
            const bool reply = arp.operation == 2;
            static_cast<void>(arp_.update(
                arp.sender_ip,
                arp.sender_mac,
                reply ? NeighbourUpdate::advertisement : NeighbourUpdate::announcement,
                {reply && target && eth.destination == config_.mac, true, false},
                now_
            ));
        }
        if (arp.operation != 1 || !target)
        {
            return;
        }
        auto built =
            wire::build_arp(std::span{scratch_}.subspan(14), 2, config_.mac, self, arp.sender_mac, arp.sender_ip);
        if (built)
        {
            push(finish(scratch_, built.value(), arp.sender_mac, wire::ethertype_arp));
        }
    }

    // Without an IPv4 address only limited broadcasts are delivered (a DHCP
    // client's offers and acknowledgements): as on Linux, unicast to an
    // address the interface does not hold is filtered, so a client that has
    // no address yet asks for broadcast replies (RFC 2131 BROADCAST flag).
    Received receive_ipv4(wire::Bytes payload, bool group)
    {
        auto parsed = wire::ipv4(payload, true);
        if (!parsed)
        {
            return dropped();
        }
        const auto& ip = parsed.value();
        const bool broadcast = wire::broadcast(ip.destination) || subnet_broadcast(ip.destination);
        if (!local(ip.destination) && !broadcast
            && !(
                wire::multicast(ip.destination)
                && (multicast_.joined(ip.destination)
                    || (ip.protocol == 2 && ip.destination == wire::Ipv4{224, 0, 0, 1}))
            ))
        {
            return filtered();
        }
        // A snooping switch may query from the unspecified address (RFC 4541 section 2.1.1).
        const bool query = ip.protocol == 2 && wire::unspecified(ip.source);
        if ((!unicast(ip.source) && !query) || local(ip.source) || subnet_broadcast(ip.source))
        {
            return dropped();
        }
        if (wire::be16(payload, 6) & 0x3fff)
        {
            auto assembled = fragments_.insert(payload, ip, now_);
            if (!assembled)
            {
                return dropped();
            }
            if (assembled.value().empty())
            {
                return consumed();
            }
            return receive_ipv4(assembled.value(), group);
        }
        const wire::Bytes packet = payload.first(wire::be16(payload, 2));
        if (ip.protocol == 2)
        {
            if (ip.ttl != 1 || wire::byte(payload, 0) != 0x46 || ip.payload.size() < 12
                || wire::byte(ip.payload, 0) != 0x11 || wire::checksum(ip.payload)
                || !multicast_.query(ip.payload, false, ip.destination, now_))
            {
                return dropped();
            }
            return consumed();
        }
        if (wire::multicast(ip.destination) && ip.protocol != wire::protocol_udp)
        {
            return filtered();
        }
        Received received{Delivery::ipv4, ip.protocol, packet, group || broadcast || wire::multicast(ip.destination)};
        received.v4 = ip;
        if (ip.protocol == wire::protocol_icmp)
        {
            auto message = wire::icmp<wire::Ipv4Family>(ip);
            if (!message)
            {
                return dropped();
            }
            received.message = message.value();
            const auto& m = message.value();
            if (m.type == wire::icmpv4::echo_request)
            {
                // Echo to a broadcast address is ignored, as Linux does by default.
                if (broadcast || group)
                {
                    return filtered();
                }
                add(stats_.echo_requests);
                echo<wire::Ipv4Family>(ip.destination, ip.source, wire::icmpv4::echo_reply, m);
                return consumed();
            }
            if (m.type == wire::icmpv4::echo_reply)
            {
                record_echo(4, ip.source, m);
                return consumed();
            }
        }
        add(stats_.delivered);
        return received;
    }

    Received receive_ipv6(wire::Bytes payload, bool group)
    {
        if (!config_.ipv6)
        {
            return filtered();
        }
        auto parsed = wire::ipv6(payload);
        if (!parsed)
        {
            return dropped();
        }
        const auto& ip = parsed.value();
        const auto* own = find_address(ip.destination);
        const bool multicast = wire::multicast(ip.destination);
        if (multicast ? !joined(ip.destination) : (!own || own->state == Ipv6AddressState::duplicated))
        {
            return filtered();
        }
        // Our own source is a loop, except that a node defending an address
        // we hold as tentative sends from it.
        const auto* from = find_address(ip.source);
        if (from && from->state != Ipv6AddressState::tentative)
        {
            return dropped();
        }
        const wire::Bytes packet = payload.first(40 + wire::be16(payload, 4));
        Received received{Delivery::ipv6, ip.protocol, packet, multicast || group};
        received.v6 = ip;
        if (ip.protocol == wire::protocol_icmpv6)
        {
            auto message = wire::icmp<wire::Ipv6Family>(ip);
            if (!message)
            {
                return dropped();
            }
            received.message = message.value();
            const auto& m = message.value();
            if (m.type == 130)
            {
                if (ip.hop_limit != 1 || m.code || !wire::link_local(ip.source) || packet.size() < 48
                    || wire::byte(packet, 6) != 0 || wire::be16(packet, 42) != 0x0502 || wire::be16(packet, 44)
                    || !multicast_.query(m.message, true, ip.destination, now_))
                {
                    return dropped();
                }
                return consumed();
            }
            if (m.type >= wire::icmpv6::router_solicitation && m.type <= wire::icmpv6::neighbor_advertisement)
            {
                auto nd = wire::neighbor_discovery(ip, m);
                if (!nd)
                {
                    return dropped();
                }
                receive_nd(ip, nd.value());
                return consumed();
            }
            if (own && own->state == Ipv6AddressState::tentative)
            {
                return filtered();
            }
            if (m.type == wire::icmpv6::echo_request)
            {
                if (multicast || group)
                {
                    return filtered();
                }
                add(stats_.echo_requests);
                echo<wire::Ipv6Family>(ip.destination, ip.source, wire::icmpv6::echo_reply, m);
                return consumed();
            }
            if (m.type == wire::icmpv6::echo_reply)
            {
                record_echo(6, ip.source, m);
                return consumed();
            }
        }
        if (multicast && ip.protocol != wire::protocol_udp)
        {
            return filtered();
        }
        if (wire::unspecified(ip.source) || (own && own->state == Ipv6AddressState::tentative))
        {
            return dropped();
        }
        add(stats_.delivered);
        return received;
    }

    void receive_nd(const wire::Ipv6Packet& ip, const wire::NdMessage& nd)
    {
        using wire::NdKind;
        if (nd.kind == NdKind::neighbor_solicitation)
        {
            add(stats_.solicitations);
            auto* own = find_address(nd.target);
            if (!own || own->state == Ipv6AddressState::duplicated)
            {
                return;
            }
            if (own->state == Ipv6AddressState::tentative)
            {
                // Another node probes the same tentative address (RFC 4862 5.4.3).
                if (wire::unspecified(ip.source))
                {
                    duplicate(*own);
                }
                return;
            }
            if (nd.source_link)
            {
                static_cast<void>(nd_.update(ip.source, nd.source_link, NeighbourUpdate::announcement, {}, now_));
            }
            const bool probe = wire::unspecified(ip.source);
            const auto destination = probe ? wire::all_nodes : ip.source;
            auto built = wire::build_neighbor_advertisement(
                std::span{scratch_}.subspan(14),
                nd.target,
                destination,
                nd.target,
                false,
                !probe,
                true,
                config_.mac
            );
            if (built)
            {
                static_cast<void>(send(built.value()));
            }
            return;
        }
        if (nd.kind == NdKind::neighbor_advertisement)
        {
            add(stats_.advertisements);
            if (auto* own = find_address(nd.target))
            {
                if (own->state == Ipv6AddressState::tentative)
                {
                    duplicate(*own);
                }
                else
                {
                    add(stats_.dad_conflicts);
                }
                return;
            }
            const auto before = nd_.find(nd.target);
            static_cast<void>(nd_.update(
                nd.target,
                nd.target_link,
                NeighbourUpdate::advertisement,
                {nd.solicited, nd.override_flag, nd.router},
                now_
            ));
            // A router that stops advertising itself loses its default routes.
            if (before && before->router && !nd.router && nd_.find(nd.target) && !nd_.find(nd.target)->router)
            {
                routes6_.remove_if([&](const Route<wire::Ipv6>& r)
                                   { return r.origin == RouteOrigin::router_advertisement && r.gateway == nd.target; });
            }
            return;
        }
        if (nd.kind == NdKind::router_advertisement)
        {
            if (!accept_ra_)
            {
                return;
            }
            add(stats_.router_advertisements);
            router_seen_ = true;
            if (nd.source_link)
            {
                static_cast<void>(
                    nd_.update(ip.source, nd.source_link, NeighbourUpdate::announcement, {false, true, true}, now_)
                );
            }
            auto learn_route = [&](const wire::RouteInformation& route)
            {
                if (!route.lifetime)
                {
                    static_cast<void>(
                        routes6_.remove(route.prefix, route.length, ip.source, 0, RouteOrigin::router_advertisement)
                    );
                    return;
                }
                const u32 metric = route.preference == 1 ? 512 : route.preference == 3 ? 2048 : 1024;
                const u64 expires = route.lifetime == ~u32{0} ? ~u64{0} : deadline(now_, u64{route.lifetime} * 1000);
                static_cast<void>(routes6_.add(
                    {route.prefix, route.length, ip.source, 0, metric, RouteOrigin::router_advertisement, expires}
                ));
            };
            learn_route({{}, 0, nd.preference, nd.router_lifetime});
            for (usize i = 0; i < nd.route_count; ++i)
            {
                learn_route(nd.routes[i]);
            }
            for (usize i = 0; i < nd.server_count; ++i)
            {
                learn_server(nd.servers[i], ip.source);
            }
            if (nd.reachable_time)
            {
                nd_.set_reachable_time(nd.reachable_time);
            }
            if (nd.retransmit_timer)
            {
                nd_.set_retransmit_time(nd.retransmit_timer);
            }
            if (nd.mtu && *nd.mtu >= 1280 && *nd.mtu <= config_.mtu)
            {
                mtu6_ = static_cast<u16>(*nd.mtu);
            }
            for (usize i = 0; i < nd.prefix_count; ++i)
            {
                const auto& p = nd.prefixes[i];
                const u64 valid = p.valid_lifetime == ~u32{0} ? ~u64{0} : deadline(now_, u64{p.valid_lifetime} * 1000);
                const u64 preferred =
                    p.preferred_lifetime == ~u32{0} ? ~u64{0} : deadline(now_, u64{p.preferred_lifetime} * 1000);
                if (p.on_link)
                {
                    if (p.valid_lifetime)
                    {
                        static_cast<void>(
                            routes6_.add({p.prefix, p.length, {}, 0, 256, RouteOrigin::router_advertisement, valid})
                        );
                    }
                    else
                    {
                        static_cast<void>(
                            routes6_.remove(p.prefix, p.length, {}, 0, RouteOrigin::router_advertisement)
                        );
                    }
                }
                if (p.autonomous && p.length == 64 && !wire::unspecified(mask_prefix(p.prefix, 64)))
                {
                    for (auto& a : std::span{addresses_}.first(address_end_))
                    {
                        if (a.used && a.temporary && wire::prefix_match(a.address, p.prefix, 64))
                        {
                            add_address(
                                a.address,
                                64,
                                std::min(valid, deadline(a.created, 172800000)),
                                std::min(preferred, deadline(a.created, 86400000)),
                                true
                            );
                        }
                    }
                    add_address(wire::with_interface_id(mask_prefix(p.prefix, 64), config_.mac), 64, valid, preferred);
                }
            }
        }
        // Router solicitations are for routers; a host ignores them.
    }

    void duplicate(Address& a)
    {
        add(stats_.dad_conflicts);
        cancel_probe(a);
        a.state = Ipv6AddressState::duplicated;
    }

    template <wire::AddressFamily Family>
    void echo(
        const typename Family::Address& self,
        const typename Family::Address& peer,
        u8 type,
        const wire::Icmp& request
    )
    {
        auto built = wire::build_icmp<Family>(
            std::span{scratch_}.subspan(14),
            self,
            peer,
            default_hop_limit,
            next_identification(),
            type,
            0,
            request.rest,
            request.body
        );
        if (built)
        {
            add(stats_.echo_replies);
            static_cast<void>(send(built.value()));
        }
    }

    template <class Source>
    void record_echo(u8 version, const Source& source, const wire::Icmp& m)
    {
        EchoReply reply{version, {}, m.identifier(), m.sequence(), m.body.size(), now_};
        for (usize i = 0; i < source.size(); ++i)
        {
            reply.source[i] = source[i];
        }
        last_echo_ = reply;
    }

    template <wire::AddressFamily Family>
    void send_error(
        const typename Family::Address& self,
        const typename Family::Address& peer,
        u8 type,
        u8 code,
        wire::Bytes quote
    )
    {
        // Token bucket: icmp_burst errors, one more every icmp_token_ms.
        const u64 refill = (now_ - icmp_refilled_) / icmp_token_ms;
        if (refill)
        {
            icmp_tokens_ = static_cast<u8>(refill + icmp_tokens_ > icmp_burst ? icmp_burst : refill + icmp_tokens_);
            icmp_refilled_ = now_;
        }
        if (!icmp_tokens_)
        {
            add(stats_.icmp_rate_limited);
            return;
        }
        --icmp_tokens_;
        auto built = wire::build_icmp_error<
            Family>(std::span{scratch_}.subspan(14), self, peer, next_identification(), type, code, 0, quote);
        if (built)
        {
            add(stats_.icmp_errors);
            static_cast<void>(send(built.value()));
        }
    }

    void solicit_router()
    {
        if (config_.ipv6 && accept_ra_ && solicitations_ < router_solicitations && now_ >= solicit_deadline_
            && !router_seen_)
        {
            auto from = source(wire::all_routers);
            if (from)
            {
                auto built =
                    wire::build_router_solicitation(std::span{scratch_}.subspan(14), from.value(), config_.mac);
                if (built && control_count_ < control_capacity)
                {
                    static_cast<void>(send(built.value()));
                    ++solicitations_;
                    solicit_deadline_ = deadline(now_, router_solicitation_interval_ms);
                }
            }
        }
    }

    void solicit(const Solicitation<wire::Ipv4>& s)
    {
        auto from = source(s.target);
        if (!from)
        {
            return;
        }
        auto built = wire::build_arp(std::span{scratch_}.subspan(14), 1, config_.mac, from.value(), {}, s.target);
        if (built)
        {
            push(finish(scratch_, built.value(), s.unicast ? *s.unicast : wire::broadcast_mac, wire::ethertype_arp));
        }
    }

    void solicit(const Solicitation<wire::Ipv6>& s)
    {
        auto from = source(s.target);
        if (!from)
        {
            return;
        }
        const auto destination = s.unicast ? s.target : wire::solicited_node(s.target);
        auto built = wire::build_neighbor_solicitation(
            std::span{scratch_}.subspan(14),
            from.value(),
            destination,
            s.target,
            config_.mac
        );
        if (!built)
        {
            return;
        }
        push(finish(
            scratch_,
            built.value(),
            s.unicast ? *s.unicast : wire::multicast_mac(destination),
            wire::ethertype_ipv6
        ));
    }

    // Routes a packet built in scratch_ and queues the resulting frame.
    Status send(usize length)
    {
        auto framed = output(scratch_, length);
        if (!framed)
        {
            return framed.status();
        }
        if (framed.value())
        {
            push(framed);
        }
        return Status::success();
    }

    void push(Result<usize> length)
    {
        if (!length || !up_)
        {
            return;
        }
        if (control_count_ == control_capacity)
        {
            add(stats_.control_dropped);
            return;
        }
        auto& f = control_[(control_head_ + control_count_) % control_capacity];
        f.length = length.value();
        bulk::copy(f.bytes.data(), scratch_.data(), f.length);
        ++control_count_;
    }

    Result<usize> finish(std::span<std::byte> frame, usize length, const wire::Mac& destination, u16 type)
    {
        auto header = wire::build_ethernet(frame, destination, config_.mac, type, length);
        if (!header)
        {
            return header.status();
        }
        usize total = header.value();
        for (; total < minimum_frame; ++total)
        {
            frame[total] = std::byte{};
        }
        return total;
    }

    template <class Address, class Routes, class Cache>
    Result<usize> routed(
        std::span<std::byte> frame,
        usize length,
        const Address& destination,
        Routes& routes,
        Cache& cache,
        u16 type,
        bool require_hold
    )
    {
        auto route = routes.lookup(destination, now_);
        if (!route)
        {
            add(stats_.no_route);
            return route.status();
        }
        auto mac = cache.resolve(route.value().next_hop, now_);
        if (mac)
        {
            return finish(frame, length, mac.value(), type);
        }
        if (mac.status().code() != StatusCode::would_block)
        {
            add(stats_.dropped);
            if (require_hold)
            {
                return mac.status();
            }
            return usize{0};
        }
        if (auto held = cache.hold(route.value().next_hop, wire::Bytes{frame.data() + 14, length}); !held)
        {
            add(stats_.dropped);
            if (require_hold)
            {
                return held;
            }
            return usize{0};
        }
        add(stats_.held);
        return usize{0};
    }

    struct Lease
    {
        wire::Ipv4 candidate{};
        LeaseState state{};
        u64 due{};
        usize slot{control_capacity};
        u8 sent{};
        bool sample{};
    } lease_{};

    Multicast multicast_{};
    Ipv4Fragments fragments_{};
    InterfaceConfig config_{};
    i32 use_tempaddr_{}, accept_ra_{1};
    TemporaryIid iid_provider_{};
    void* iid_context_{};
    bool configured_{}, up_{}, carrier_{true}, router_seen_{}, dad_needs_rx_{};
    u16 mtu6_{}, identification_{};
    std::array<Ipv4AddressSnapshot, max_ipv4_addresses> addresses4_{};
    usize count4_{};
    u64 now_{}, solicit_deadline_{~u64{0}}, icmp_refilled_{};
    u8 solicitations_{}, icmp_tokens_{icmp_burst};
    Arp arp_{};
    Nd nd_{};
    RouteTable<wire::Ipv4> routes4_{};
    RouteTable<wire::Ipv6> routes6_{};
    std::array<AdvertisedServer, 4> servers_{};
    usize address_count_{}, address_end_{};
    std::array<Address, max_ipv6_addresses> addresses_{};
    std::array<Frame, control_capacity> control_{};
    usize control_head_{}, control_count_{};
    std::optional<EchoReply> last_echo_{};
    InterfaceStats stats_{};
    std::array<std::byte, frame_capacity> scratch_{}, flush_{};
};
} // namespace ok::net
