// The Linux interface and routing ioctls (ok/user/linux_interface_ioctl.hpp)
// on all ten profiles: request numbers, flags and the ifreq, ifconf and
// rtentry layouts against the musl 1.2.5 values (sys/ioctl.h, net/if.h,
// net/if_arp.h, net/route.h; the same on every profile except the word size
// and byte order), and the requests against a model interface through a
// synthetic user memory. Model only: no system call or guest executes here.
#include <ok/user/linux_interface_ioctl.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace ok;
namespace lu = ok::abi::linux_user;
namespace wire = ok::net::wire;
using Op = lu::InterfaceIoctl;

namespace
{
usize checks{};
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(__VA_ARGS__))                                                                           \
        {                                                                                                              \
            std::fprintf(                                                                                              \
                stderr,                                                                                                \
                "LINUX_INTERFACE_IOCTL_FAIL line=%d check=%zu: %s\n",                                                  \
                __LINE__,                                                                                              \
                checks,                                                                                                \
                #__VA_ARGS__                                                                                           \
            );                                                                                                         \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

constexpr i64 eperm = -1, esrch = -3, efault = -14, eexist = -17, enodev = -19, einval = -22, eopnotsupp = -95,
              eafnosupport = -97, eaddrnotavail = -99, enetunreach = -101;
const wire::Mac mac{0x02, 0x11, 0x22, 0x33, 0x44, 0x55};

// User memory: addresses 0x1000..0x2000; anything else faults.
struct Memory
{
    static constexpr u64 base = 0x1000;
    std::array<u8, 0x1000> bytes{};
    usize reads{}, writes{};

    Status read(u64 address, std::span<u8> out)
    {
        ++reads;
        if (address < base || address - base > bytes.size() || out.size() > bytes.size() - (address - base))
        {
            return Status::fault();
        }
        std::memcpy(out.data(), bytes.data() + (address - base), out.size());
        return {};
    }

    Status write(u64 address, std::span<const u8> in)
    {
        ++writes;
        if (address < base || address - base > bytes.size() || in.size() > bytes.size() - (address - base))
        {
            return Status::fault();
        }
        std::memcpy(bytes.data() + (address - base), in.data(), in.size());
        return {};
    }

    std::span<u8> at(u64 address, usize size)
    {
        return {bytes.data() + (address - base), size};
    }
};

template <lu::Profile P>
struct Harness
{
    using L = lu::InterfaceIoctlLayout<P>;
    static constexpr u64 request = Memory::base + 0x100, list = Memory::base + 0x400, device = Memory::base + 0x800;
    net::EthernetInterface nic{};
    Memory memory{};

    i64 call(Op op, u64 argument = request, bool privileged = true, bool ipv6 = false)
    {
        return user::native::linux_interface_ioctl<P>(
            nic,
            privileged,
            op,
            argument,
            [&](u64 address, std::span<u8> out) { return memory.read(address, out); },
            [&](u64 address, std::span<const u8> in) { return memory.write(address, in); },
            ipv6
        );
    }

    // An ifreq naming `name`, its union cleared.
    std::span<u8> ifreq(const char* name = "eth0")
    {
        auto bytes = memory.at(request, L::ifreq_size);
        for (auto& byte : bytes)
        {
            byte = 0xa5;
        }
        std::memset(bytes.data(), 0, lu::interface_name_size);
        std::memcpy(bytes.data(), name, std::strlen(name));
        std::memset(bytes.data() + L::ifreq_union, 0, L::ifreq_size - L::ifreq_union);
        return bytes;
    }

    std::span<u8> address_request(const wire::Ipv4& address, u16 family = 2)
    {
        auto bytes = ifreq();
        L::put_ipv4(bytes, L::ifreq_union, address);
        L::store16(bytes, L::ifreq_union, family);
        return bytes;
    }

    wire::Ipv4 reply_ipv4()
    {
        auto bytes = memory.at(request, L::ifreq_size);
        CHECK(L::family(bytes, L::ifreq_union) == 2);
        return L::ipv4(bytes, L::ifreq_union);
    }

    std::span<u8> route(
        wire::Ipv4 destination,
        wire::Ipv4 mask,
        std::optional<wire::Ipv4> gateway,
        u16 flags,
        i16 metric = 0,
        const char* dev = nullptr
    )
    {
        auto bytes = memory.at(request, L::rtentry_size);
        for (auto& byte : bytes)
        {
            byte = 0;
        }
        L::put_ipv4(bytes, L::rt_dst, destination);
        L::put_ipv4(bytes, L::rt_genmask, mask);
        if (gateway)
        {
            L::put_ipv4(bytes, L::rt_gateway, *gateway);
        }
        L::store16(bytes, L::rt_flags, flags);
        L::store16(bytes, L::rt_metric, static_cast<u16>(metric));
        if (dev)
        {
            auto name = memory.at(device, lu::interface_name_size);
            std::memset(name.data(), 0, name.size());
            std::memcpy(name.data(), dev, std::strlen(dev));
            L::store(bytes, L::rt_dev, L::word, device);
        }
        return bytes;
    }
};

template <lu::Profile P>
void layout()
{
    using L = lu::InterfaceIoctlLayout<P>;
    constexpr usize w = lu::Codec<P>::profile.word_bytes;
    static_assert(L::ifreq_size == (w == 8 ? 40 : 32) && L::ifreq_union == 16);
    static_assert(L::ifconf_size == 2 * w && L::ifconf_buffer == w);
    static_assert(L::rtentry_size == (w == 8 ? 120 : 84));
    static_assert(L::rt_dst == w && L::rt_gateway == w + 16 && L::rt_genmask == w + 32 && L::rt_flags == w + 48);
    static_assert(L::rt_metric == (w == 8 ? 80 : 64) && L::rt_dev == (w == 8 ? 88 : 68));
    // Byte order of the host-order fields.
    std::array<u8, 4> bytes{};
    L::store16(bytes, 0, 0x1234);
    CHECK(bytes[0] == (L::big_endian ? 0x12 : 0x34) && L::load16(bytes, 0) == 0x1234);
    L::store_int(bytes, 0, -2);
    CHECK(L::load_int(bytes, 0) == -2);
}

template <lu::Profile P>
void requests()
{
    using L = lu::InterfaceIoctlLayout<P>;
    Harness<P> h;
    // No device until the link is configured.
    h.ifreq();
    CHECK(h.call(Op::get_flags) == enodev);
    CHECK(h.nic.configure(net::InterfaceConfig{mac, 1500, {}, true}));
    CHECK(lu::interface_ioctl(0x8936) == Op::delete_address);
    const auto six = [&](Op op, bool admin = true) { return h.call(op, h.request, admin, true); };
    CHECK(L::in6_ifreq_size == 24 && L::in6_rtmsg_size == (L::word == 8 ? 80 : 72));
    auto ip = h.memory.at(h.request, 24);
    ip[0] = 0x20;
    ip[1] = 1;
    ip[15] = 9;
    L::store_int(ip, 16, 64);
    L::store_int(ip, 20, 1);
    CHECK(h.call(Op::set_address, 0x2000 - 23, true, true) == efault);
    CHECK(six(Op::set_address, false) == eperm);
    CHECK(h.call(Op::delete_address) == eopnotsupp);
    CHECK(six(Op::set_address) == 0 && h.nic.routes6().size() == 2);
    CHECK(six(Op::set_address) == eexist);
    CHECK(six(Op::delete_address, false) == eperm);
    L::store_int(ip, 16, 0x10040);
    CHECK(six(Op::set_address) == einval);
    L::store_int(ip, 16, 128);
    CHECK(six(Op::delete_address) == eaddrnotavail);
    L::store_int(ip, 16, 64);
    CHECK(six(Op::delete_address) == 0 && h.nic.routes6().size() == 1);
    CHECK(six(Op::delete_address) == eaddrnotavail);
    ip[0] = 255;
    CHECK(six(Op::set_address) == einval);
    L::store_int(ip, 20, 9);
    CHECK(six(Op::set_address) == enodev);
    auto rt6 = h.memory.at(h.request, L::in6_rtmsg_size);
    std::memset(rt6.data(), 0, rt6.size());
    const usize flags6 = L::word == 8 ? 72 : 64;
    rt6[32] = 0xfe;
    rt6[33] = 0x80;
    rt6[47] = 1;
    L::store_int(rt6, 56, 321);
    L::store_int(rt6, flags6, 3);
    L::store_int(rt6, flags6 + 4, 1);
    CHECK(h.call(Op::add_route, 0x2001 - rt6.size(), true, true) == efault);
    CHECK(six(Op::add_route, false) == eperm);
    CHECK(six(Op::add_route) == 0);
    CHECK(six(Op::add_route) == eexist);
    CHECK(h.nic.routes6().lookup({}, 0).value().metric == 321);
    CHECK(six(Op::delete_route, false) == eperm);
    CHECK(six(Op::delete_route) == 0);
    CHECK(six(Op::delete_route) == esrch);
    rt6[32] = 0x20;
    CHECK(six(Op::add_route) == enetunreach);
    L::store16(rt6, 52, 129);
    CHECK(six(Op::add_route) == einval);
    L::store16(rt6, 52, 128);
    L::store_int(rt6, flags6, lu::rtf_reject);
    CHECK(six(Op::add_route) == eopnotsupp);
    L::store16(rt6, 54, 64);
    L::store_int(rt6, flags6, 1);
    CHECK(six(Op::add_route) == eopnotsupp);
    L::store16(rt6, 54, 0);
    L::store_int(rt6, flags6 + 4, 3);
    CHECK(six(Op::add_route) == enodev);
    L::store_int(rt6, flags6 + 4, 1);
    L::store_int(rt6, flags6, 5);
    CHECK(six(Op::add_route) == 0 && six(Op::delete_route) == 0);
    CHECK(lu::interface_ioctl(0x89f0) == Op::probe_lease);
    h.address_request({192, 0, 2, 4});
    CHECK(h.call(Op::probe_lease, h.request, false) == eperm);
    CHECK(h.call(Op::probe_lease) == -11);
    // Without an address: no listing, no address queries.
    auto conf = h.memory.at(h.request, L::ifconf_size);
    L::store_int(conf, 0, 1000);
    L::store(conf, L::ifconf_buffer, L::word, 0);
    CHECK(h.call(Op::get_config) == 0 && L::load_int(conf, 0) == 0);
    h.ifreq();
    CHECK(h.call(Op::get_address) == eaddrnotavail);
    h.address_request({255, 255, 255, 0});
    CHECK(h.call(Op::set_netmask) == eaddrnotavail);
    // Flags, index, MTU, hardware address and name.
    auto flags = h.ifreq();
    CHECK(h.call(Op::get_flags) == 0);
    CHECK(L::load16(flags, L::ifreq_union) == (lu::iff_up | lu::iff_broadcast | lu::iff_running | lu::iff_multicast));
    CHECK(flags[L::ifreq_union + 2] == 0 && flags[L::ifreq_size - 1] == 0); // the union is cleared
    h.ifreq("eth1");
    CHECK(h.call(Op::get_flags) == enodev);
    h.ifreq("eth0:1");
    CHECK(h.call(Op::get_flags) == enodev);
    h.ifreq("eth0abcdefghijkl");
    CHECK(h.call(Op::get_flags) == enodev); // 16 bytes: no terminator
    auto index = h.ifreq();
    CHECK(h.call(Op::get_index) == 0 && L::load_int(index, L::ifreq_union) == 1);
    auto mtu = h.ifreq();
    CHECK(h.call(Op::get_mtu) == 0 && L::load_int(mtu, L::ifreq_union) == 1500);
    auto hw = h.ifreq();
    CHECK(h.call(Op::get_hardware_address) == 0);
    CHECK(
        L::load16(hw, L::ifreq_union) == lu::arphrd_ether
        && std::memcmp(hw.data() + L::ifreq_union + 2, mac.data(), 6) == 0
    );
    auto named = h.ifreq("");
    L::store_int(named, L::ifreq_union, 1);
    CHECK(h.call(Op::get_name) == 0 && std::memcmp(named.data(), "eth0\0\0\0\0\0\0\0\0\0\0\0\0", 16) == 0);
    named = h.ifreq("");
    L::store_int(named, L::ifreq_union, 2);
    CHECK(h.call(Op::get_name) == 0 && std::memcmp(named.data(), "lo", 3) == 0);
    CHECK(h.call(Op::get_index) == 0 && L::load_int(named, L::ifreq_union) == 2);
    L::store_int(named, L::ifreq_union, 3);
    CHECK(h.call(Op::get_name) == enodev);
    // SIOCSIFADDR: EPERM after the copy, then the family, then the device.
    h.address_request({192, 0, 2, 50});
    const usize reads = h.memory.reads;
    CHECK(h.call(Op::set_address, h.request, false) == eperm && h.memory.reads == reads + 1);
    CHECK(h.call(Op::set_address, Memory::base + 0x2000, false) == efault);
    h.address_request({192, 0, 2, 50}, 10);
    CHECK(h.call(Op::set_address) == einval);
    h.address_request({224, 0, 0, 1});
    CHECK(h.call(Op::set_address) == einval);
    h.address_request({192, 0, 2, 50});
    std::memcpy(h.memory.at(h.request, 5).data(), "eth9", 4);
    CHECK(h.call(Op::set_address) == enodev && !h.nic.ipv4_address());
    // Classful prefixes: C, A, B.
    h.address_request({10, 1, 2, 3});
    CHECK(h.call(Op::set_address) == 0);
    h.ifreq();
    CHECK(h.call(Op::get_netmask) == 0 && h.reply_ipv4() == wire::Ipv4{255, 0, 0, 0});
    h.address_request({172, 16, 0, 1});
    CHECK(h.call(Op::set_address) == 0);
    h.ifreq();
    CHECK(h.call(Op::get_netmask) == 0 && h.reply_ipv4() == wire::Ipv4{255, 255, 0, 0});
    h.address_request({192, 0, 2, 50});
    CHECK(h.call(Op::set_address) == 0);
    h.ifreq();
    CHECK(h.call(Op::get_address) == 0 && h.reply_ipv4() == wire::Ipv4{192, 0, 2, 50});
    h.ifreq();
    CHECK(h.call(Op::get_netmask) == 0 && h.reply_ipv4() == wire::Ipv4{255, 255, 255, 0});
    h.ifreq();
    CHECK(h.call(Op::get_broadcast) == 0 && h.reply_ipv4() == wire::Ipv4{192, 0, 2, 255});
    CHECK(h.call(Op::get_address, Memory::base + 0xff0) == efault); // the request crosses the end of memory
    // SIOCSIFNETMASK: contiguous masks only.
    h.address_request({255, 0, 255, 0});
    CHECK(h.call(Op::set_netmask) == einval);
    h.address_request({255, 255, 255, 128});
    CHECK(h.call(Op::set_netmask) == 0);
    CHECK(h.nic.config().ipv4->prefix == 25 && h.nic.routes4().size() == 1);
    h.ifreq();
    CHECK(h.call(Op::get_broadcast) == 0 && h.reply_ipv4() == wire::Ipv4{192, 0, 2, 127});
    h.address_request({255, 255, 255, 255});
    CHECK(h.call(Op::set_netmask) == 0);
    h.ifreq();
    CHECK(h.call(Op::get_broadcast) == 0 && h.reply_ipv4() == wire::Ipv4{});
    h.address_request({255, 255, 255, 0});
    CHECK(h.call(Op::set_netmask) == 0);
    // SIOCGIFCONF: the size query, a short buffer, then the entry.
    conf = h.memory.at(h.request, L::ifconf_size);
    L::store_int(conf, 0, 0);
    L::store(conf, L::ifconf_buffer, L::word, 0);
    CHECK(h.call(Op::get_config) == 0 && L::load_int(conf, 0) == static_cast<i32>(L::ifreq_size));
    L::store_int(conf, 0, static_cast<i32>(L::ifreq_size - 1));
    L::store(conf, L::ifconf_buffer, L::word, h.list);
    CHECK(h.call(Op::get_config) == 0 && L::load_int(conf, 0) == 0);
    L::store_int(conf, 0, 256);
    CHECK(h.call(Op::get_config) == 0 && L::load_int(conf, 0) == static_cast<i32>(L::ifreq_size));
    CHECK(L::load_word(conf, L::ifconf_buffer) == h.list);
    auto entry = h.memory.at(h.list, L::ifreq_size);
    CHECK(
        std::memcmp(entry.data(), "eth0", 5) == 0 && L::family(entry, L::ifreq_union) == 2
        && L::ipv4(entry, L::ifreq_union) == wire::Ipv4{192, 0, 2, 50}
    );
    L::store(conf, L::ifconf_buffer, L::word, Memory::base + 0x2000);
    CHECK(h.call(Op::get_config) == efault);
    const wire::Ipv4 alias{192, 0, 2, 51};
    L::put_ipv4(h.ifreq("eth0:1"), L::ifreq_union, alias);
    CHECK(h.call(Op::set_address) == 0 && h.nic.addresses4().size() == 2);
    h.ifreq("eth0:1");
    CHECK(h.call(Op::get_address) == 0 && h.reply_ipv4() == alias);
    L::store(conf, L::ifconf_buffer, L::word, 0);
    CHECK(h.call(Op::get_config) == 0 && L::load_int(conf, 0) == 2 * L::ifreq_size);
    L::store(conf, L::ifconf_buffer, L::word, h.list);
    L::store_int(conf, 0, 2 * L::ifreq_size - 1);
    CHECK(h.call(Op::get_config) == 0 && L::load_int(conf, 0) == L::ifreq_size);
    L::store_int(conf, 0, 2 * L::ifreq_size);
    CHECK(h.call(Op::get_config) == 0 && L::load_int(conf, 0) == 2 * L::ifreq_size);
    auto second = h.memory.at(h.list + L::ifreq_size, L::ifreq_size);
    CHECK(!std::memcmp(second.data(), "eth0:1", 7) && L::ipv4(second, L::ifreq_union) == alias);
    L::put_ipv4(h.ifreq("eth0:1"), L::ifreq_union, {});
    CHECK(h.call(Op::set_address) == 0 && !h.nic.local(alias) && h.nic.routes4().size() == 1);
    // Routes: the copy, then EPERM, then the request.
    h.route({}, {}, wire::Ipv4{192, 0, 2, 1}, lu::rtf_up | lu::rtf_gateway);
    CHECK(h.call(Op::add_route, Memory::base + 0x2000, false) == efault);
    CHECK(h.call(Op::add_route, h.request, false) == eperm);
    CHECK(h.call(Op::add_route) == 0 && h.nic.config().ipv4->gateway == wire::Ipv4{192, 0, 2, 1});
    CHECK(h.call(Op::add_route) == eexist);
    h.route({}, {}, wire::Ipv4{10, 0, 0, 1}, lu::rtf_up | lu::rtf_gateway);
    CHECK(h.call(Op::add_route) == enetunreach);
    h.route({}, {}, std::nullopt, lu::rtf_up | lu::rtf_gateway);
    CHECK(h.call(Op::add_route) == einval);
    h.route({198, 51, 100, 0}, {255, 255, 255, 0}, std::nullopt, lu::rtf_up);
    CHECK(h.call(Op::add_route) == enodev);
    h.route({198, 51, 100, 0}, {255, 255, 255, 0}, std::nullopt, lu::rtf_up, 0, "eth9");
    CHECK(h.call(Op::add_route) == enodev);
    h.route({198, 51, 100, 0}, {255, 255, 255, 0}, std::nullopt, lu::rtf_up, 0, "eth0");
    CHECK(h.call(Op::add_route) == 0);
    CHECK(h.nic.routable(wire::Ipv4{198, 51, 100, 7}));
    h.route({198, 51, 100, 1}, {255, 255, 255, 0}, std::nullopt, lu::rtf_up, 0, "eth0");
    CHECK(h.call(Op::add_route) == einval);
    h.route({203, 0, 113, 0}, {255, 255, 255, 0}, wire::Ipv4{192, 0, 2, 9}, lu::rtf_up | lu::rtf_gateway, 5);
    CHECK(h.call(Op::add_route) == 0);
    {
        auto bad =
            h.route({203, 0, 113, 0}, {255, 255, 255, 0}, wire::Ipv4{192, 0, 2, 9}, lu::rtf_up | lu::rtf_gateway);
        L::store16(bad, L::rt_genmask, 0);
        CHECK(h.call(Op::add_route) == eafnosupport);
    }
    h.route({203, 0, 113, 7}, {}, wire::Ipv4{192, 0, 2, 9}, lu::rtf_up | lu::rtf_gateway | lu::rtf_host);
    CHECK(h.call(Op::add_route) == 0);
    h.route({203, 0, 113, 8}, {}, std::nullopt, lu::rtf_up | lu::rtf_host | lu::rtf_reject);
    CHECK(h.call(Op::add_route) == eopnotsupp);
    CHECK(h.nic.routes4().size() == 5);
    // SIOCDELRT: a metric selects; a missing route is ESRCH.
    h.route({203, 0, 113, 0}, {255, 255, 255, 0}, std::nullopt, lu::rtf_up, 6);
    CHECK(h.call(Op::delete_route) == esrch);
    h.route({203, 0, 113, 0}, {255, 255, 255, 0}, std::nullopt, lu::rtf_up, 5);
    CHECK(h.call(Op::delete_route) == 0);
    CHECK(h.call(Op::delete_route) == esrch);
    h.route({}, {}, std::nullopt, lu::rtf_up);
    CHECK(h.call(Op::delete_route, h.request, false) == eperm);
    CHECK(h.call(Op::delete_route) == 0 && !h.nic.config().ipv4->gateway && h.call(Op::delete_route) == esrch);
    // An unplugged cable leaves the interface up but not running.
    h.nic.set_carrier(false, 0);
    auto unplugged = h.ifreq();
    CHECK(
        h.call(Op::get_flags) == 0
        && L::load16(unplugged, L::ifreq_union) == (lu::iff_up | lu::iff_broadcast | lu::iff_multicast)
    );
    h.nic.set_carrier(true, 0);
    // SIOCSIFFLAGS: down flushes the IPv4 routes; up restores the connected one.
    auto down = h.ifreq();
    L::store16(down, L::ifreq_union, lu::iff_broadcast);
    CHECK(h.call(Op::set_flags, h.request, false) == eperm && h.nic.up());
    CHECK(h.call(Op::set_flags) == 0 && !h.nic.up() && h.nic.routes4().size() == 0);
    flags = h.ifreq();
    CHECK(h.call(Op::get_flags) == 0 && L::load16(flags, L::ifreq_union) == (lu::iff_broadcast | lu::iff_multicast));
    h.route({}, {}, wire::Ipv4{192, 0, 2, 1}, lu::rtf_up | lu::rtf_gateway);
    CHECK(h.call(Op::add_route) == -100);
    auto up = h.ifreq();
    L::store16(up, L::ifreq_union, lu::iff_up);
    CHECK(h.call(Op::set_flags) == 0 && h.nic.up() && h.nic.routes4().size() == 1);
    // SIOCSIFADDR 0.0.0.0 removes the address and its routes.
    h.address_request({});
    CHECK(h.call(Op::set_address) == 0 && !h.nic.ipv4_address() && h.nic.routes4().size() == 0);
    h.ifreq();
    CHECK(h.call(Op::get_broadcast) == eaddrnotavail);
    // Recognised requests the kernel does not implement.
    for (auto op :
         {Op::get_destination,
          Op::set_destination,
          Op::set_broadcast,
          Op::get_metric,
          Op::set_metric,
          Op::set_mtu,
          Op::set_hardware_address})
    {
        h.ifreq();
        CHECK(h.call(op) == eopnotsupp);
    }
}
} // namespace

int main()
{
    // Numbers: distinct, and the low 32 bits of the request select them.
    for (usize i = 0; i < lu::interface_ioctl_numbers.size(); ++i)
    {
        CHECK(lu::interface_ioctl(lu::interface_ioctl_numbers[i]) == static_cast<Op>(i));
        CHECK(lu::interface_ioctl(0xffffffff00000000ULL | lu::interface_ioctl_numbers[i]) == static_cast<Op>(i));
        for (usize j = i + 1; j < lu::interface_ioctl_numbers.size(); ++j)
        {
            CHECK(lu::interface_ioctl_numbers[i] != lu::interface_ioctl_numbers[j]);
        }
    }
    CHECK(lu::interface_ioctl(0x8912) == Op::get_config && lu::interface_ioctl(0x890b) == Op::add_route);
    CHECK(lu::interface_ioctl(0x8933) == Op::get_index && lu::interface_ioctl(0x8927) == Op::get_hardware_address);
    CHECK(!lu::interface_ioctl(0x5401) && !lu::interface_ioctl(0x8911) && !lu::interface_ioctl(0x8912ULL << 32));
    CHECK(lu::iff_up == 1 && lu::iff_broadcast == 2 && lu::iff_running == 0x40 && lu::iff_multicast == 0x1000);
    CHECK(lu::rtf_up == 1 && lu::rtf_gateway == 2 && lu::rtf_host == 4 && lu::rtf_reject == 0x200);
    CHECK(lu::arphrd_ether == 1 && lu::interface_name_size == 16);
    layout<lu::Profile::i386>();
    layout<lu::Profile::x86_64>();
    layout<lu::Profile::aarch64>();
    layout<lu::Profile::arm32>();
    layout<lu::Profile::rv64>();
    layout<lu::Profile::rv32>();
    layout<lu::Profile::loongarch64>();
    layout<lu::Profile::mips>();
    layout<lu::Profile::mips64>();
    layout<lu::Profile::ppc>();
    requests<lu::Profile::i386>();
    requests<lu::Profile::x86_64>();
    requests<lu::Profile::aarch64>();
    requests<lu::Profile::arm32>();
    requests<lu::Profile::rv64>();
    requests<lu::Profile::rv32>();
    requests<lu::Profile::loongarch64>();
    requests<lu::Profile::mips>();
    requests<lu::Profile::mips64>();
    requests<lu::Profile::ppc>();
    std::printf("PASS linux interface ioctls scope=model profiles=10 checks=%zu\n", checks);
}
