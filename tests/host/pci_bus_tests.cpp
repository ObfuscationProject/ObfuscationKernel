// PCI topology, ownership and interrupt programming over model registers.
#include "driver/pci_service.hpp"
#include "fdt_tree.hpp"

#include <cstdio>
#include <cstdlib>

using namespace ok;
using namespace ok::pci;
#define CHECK(expr)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(expr))                                                                                                   \
        {                                                                                                              \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #expr);                                                         \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{
struct Function
{
    Address address{};
    std::array<u32, 1024> words{};
    std::array<u32, 6> masks{};
    bool gone{};
};

interrupt::ModelIrqChip chip;
interrupt::IrqRouter router(chip);

struct Model
{
    static inline std::array<Function, 16> functions{};
    static inline usize count{}, writes{}, maps{}, delays{};
    static inline bool messages = true;
    static inline usize dma{};

    static Result<memory::DmaCoherentBuffer> allocate(const NativeModuleContext&, usize size, u64 mask)
    {
        CHECK(mask == 0xffffffff);
        ++dma;
        return memory::DmaCoherentBuffer{table, 0x1000, {}, size};
    }

    static Status free(const memory::DmaCoherentBuffer&)
    {
        CHECK(dma && !maps && !router.bound(17));
        --dma;
        return {};
    }

    static inline u32 table[1024]{};
    static inline u32 generation{};

    static Status reserve(Address)
    {
        return {};
    }

    static void release(Address)
    {
    }

    static Function& add(Address a, bool bridge = false)
    {
        auto& f = functions[count++];
        f.address = a;
        f.words[0] = 0xabcd1234;
        f.words[1] = 0x100007;
        f.words[2] = bridge ? 0x06040001 : 0x01080201;
        f.words[3] = bridge ? 0x10000 : 0;
        f.words[15] = 0x10a;
        if (bridge)
        {
            f.words[9] = 0x10001;
        }
        if (!bridge)
        {
            f.words[13] = 0x40;
            f.words[16] = 0x00005005;
            f.words[20] = 0x00016011;
            f.words[21] = 0x80;
            f.words[24] = 0x10;
            f.words[25] = 0x10000000;
            f.masks[0] = 0xfffff000;
        }
        return f;
    }

    static Function* lookup(Address a)
    {
        for (usize i = 0; i < count; ++i)
        {
            if (functions[i].address == a && !functions[i].gone)
            {
                return &functions[i];
            }
        }
        return nullptr;
    }

    static u32 read(Address a, u16 off)
    {
        auto* f = lookup(a);
        return f ? f->words[off / 4] : ~0u;
    }

    static void write(Address a, u16 off, u32 value)
    {
        auto* f = lookup(a);
        CHECK(f);
        ++writes;
        if (off == 4)
        {
            CHECK(!(value >> 16));
            value |= 0x100000;
        }
        if (!(f->words[3] & 0x7f0000) && off >= 16 && off < 40)
        {
            CHECK(!(f->words[1] & 7));
            if (value == ~0u)
            {
                value = f->masks[off / 4 - 4];
            }
        }
        f->words[off / 4] = value;
    }

    static Result<Mapping> map(const NativeModuleContext& c, u64 physical, usize size, Attribute attr)
    {
        CHECK(c.generation == 7 && physical >= 0x80000000);
        ++maps;
        return Mapping{reinterpret_cast<uptr>(table), size, attr, memory::MappingKind::device, 1, ++generation};
    }

    static Status unmap(const NativeModuleContext&, const Mapping&)
    {
        CHECK(maps);
        --maps;
        return {};
    }

    static Result<interrupt::PlatformLine> legacy(u8, u8, u8 line)
    {
        return interrupt::PlatformLine{line, interrupt::IrqTrigger::level};
    }

    static Result<interrupt::Message> message(const boot::PciHost&, usize index)
    {
        if (!messages || index >= 2)
        {
            return Status::unsupported();
        }
        return interrupt::Message{static_cast<u16>(16 + index), 0xfee00000, static_cast<u32>(64 + index)};
    }

    static bool bound(Line line)
    {
        return router.bound(line);
    }

    static Status bind(
        interrupt::PlatformLine source,
        smp::CpuId cpu,
        interrupt::IrqHandler h,
        void* data,
        interrupt::MessageTarget* t,
        u32 owner_generation
    )
    {
        return router.bind(source.line, source.trigger, h, data, cpu, 0, t, t != nullptr, owner_generation);
    }

    static Status unbind(Line line, interrupt::IrqHandler h, void* data, interrupt::MessageTarget* t)
    {
        return router.unbind(line, h, data, t);
    }

    static Status route(Line l, smp::CpuId cpu)
    {
        return router.retarget(l, cpu);
    }

    static Status delay(unsigned ms)
    {
        delays += ms;
        return {};
    }
};

Service<Model> service;
auto& bus = service.bus;
constexpr NativeModuleContext owner{3, 7}, peer{4, 7};

void handler(void* p, Line)
{
    ++*static_cast<unsigned*>(p);
}

void topology()
{
    auto& host = boot::pci_hosts.hosts[0];
    boot::pci_hosts.count = 1;
    host.segment = 2;
    host.ranges[0] = {0x40000000, 0x80000000, 0x1000000};
    host.ranges[1] = {0x200000000, 0x300000000, 0x1000000, true};
    host.count = 2;
    auto& first = Model::add({1, 0, 0, 2}, true);
    auto& second = Model::add({2, 0, 0, 2}, true);
    second.words[6] = 0x00050500;
    auto& down = Model::add({3, 0, 1, 2}, true);
    down.words[6] = 0x00010101;
    auto& nvme = Model::add({6, 0, 2, 2});
    nvme.words[5] = 12;
    nvme.masks[1] = 0xffffc00c;
    nvme.masks[2] = ~0u;
    auto& nic = Model::add({0, 0, 5, 2});
    nic.words[4] = 0x40000000;
    auto& invalid = Model::add({0, 0, 0, 2});
    invalid.masks[0] = 0xfff0f000;
    auto& truncated = Model::add({4, 0, 0, 2});
    truncated.words[9] = 4;
    auto& multi = Model::add({5, 0, 0, 2});
    multi.words[3] = 0x800000;
    Model::add({5, 7, 0, 2});
    Model::add({7, 0, 254, 2});
    CHECK(bus.scan(host));
    CHECK(bus.count == 10 && bus.find({7, 0, 254, 2}) && bus.find({5, 7, 0, 2}) && !bus.find({5, 7}));
    CHECK(first.words[6] == 0x20100 && down.words[6] == 0x20201 && second.words[6] == 0x50500);
    CHECK(!(nvme.words[1] & 4) && !(nic.words[1] & 4));
    auto& disk = *bus.find(nvme.address);
    auto& net = *bus.find(nic.address);
    CHECK(disk.bars[0].bar.bus >= 0x40100000 && disk.bars[0].bar.size == 4096);
    CHECK(net.bars[0].bar.bus == 0x40000000 && net.bars[0].bar.physical == 0x80000000);
    CHECK(disk.bars[1].bar.bus == 0x200000000 && disk.bars[1].bar.physical == 0x300000000);
    CHECK(disk.bars[1].bar.size == 16384 && !disk.bars[2].placed);
    CHECK((first.words[8] & 0xfff0) == ((disk.bars[0].bar.bus >> 16) & 0xfff0));
    CHECK(first.words[10] == 2 && first.words[11] == 2 && (first.words[1] & 6) == 6);
    CHECK(bus.find(invalid.address)->bad && bus.find(truncated.address)->bad);
    CHECK(!bus.claim(*bus.find(invalid.address), owner));
    auto pin = bus.pin(disk);
    CHECK(pin && pin.value().root == first.address && pin.value().pin == 2);
    CHECK(!service.owned(owner, nvme.address));
    CHECK(bus.claim(disk, owner) && !bus.claim(disk, peer));
    CHECK(service.owned(owner, nvme.address) && !service.owned(peer, nvme.address));
    CHECK(disk.owns(owner) && !disk.owns(peer) && !disk.owns({3, 8}));
    CHECK(nvme.words[6] == 2 && nvme.words[5] == 12);
    CHECK(!service.map(disk, 0, 4095, 2, Attribute::uncached));
    CHECK(!service.map(disk, 2, 0, 1, Attribute::uncached));
    auto mapped = service.map(disk, 1, 0, 16384, Attribute::uncached);
    CHECK(mapped && !service.unmap(net, mapped.value()));
    CHECK(bus.reserved(0x300000fff, 2) && !bus.reserved(0x2000, 1));
    CHECK(service.master(disk, true) && (nvme.words[1] & 4));
    CHECK(service.reset(disk) && Model::delays == 100 && !(nvme.words[1] & 4) && (nvme.words[26] & 0x8000));
    nvme.words[26] = 1u << 21;
    CHECK(service.reset(disk).code() == StatusCode::busy && Model::delays == 200);
    nvme.words[26] = 0;
    CHECK(bus.capability(disk, 0x11).value() == 0x50);
    nvme.words[24] = 0x4010;
    CHECK(bus.capability(disk, 0x09).status().code() == StatusCode::invalid_argument);
    nvme.words[24] = 0x10;
    nvme.words[64] = 0x10000001;
    CHECK(bus.capability(disk, 1, true).value() == 256);
    CHECK(bus.capability(disk, 4, true).status().code() == StatusCode::invalid_argument);
    CHECK(bus.claim(net, peer));
}

void interrupts()
{
    CHECK(chip.initialize());
    auto& n = *bus.find({6, 0, 2, 2});
    auto& net = *bus.find({0, 0, 5, 2});
    auto& disk = *Model::lookup(n.device.address);
    unsigned a{}, b{};
    Model::messages = false;
    CHECK(service.irq(n, Kind::msi, 0, 0, handler, &a).status().code() == StatusCode::unsupported);
    CHECK(service.irq(n, Kind::intx, 0, 0, handler, &a) && service.irq(net, Kind::intx, 0, 0, handler, &b));
    CHECK(router.top_half(10) && !a && !b && router.drain() == 1 && a == 1 && b == 1);
    CHECK(service.mask(n, 0, true) && (disk.words[1] & 0x400));
    CHECK(service.free_irq(n, 0) && router.top_half(10) && router.drain() == 1 && a == 1 && b == 2);
    CHECK(service.cleanup(peer) && !router.bound(10));
    Model::messages = true;
    CHECK(service.irq(n, Kind::msi, 0, 0, handler, &a));
    CHECK(disk.words[17] == 0xfee00000 && disk.words[18] == 64 && (disk.words[16] & 65536));
    CHECK(!router.bind(16, interrupt::IrqTrigger::edge, handler, &b));
    CHECK(service.mask(n, 0, true) && !(disk.words[16] & 65536));
    CHECK(service.mask(n, 0, false) && service.route(n, 0, 1) && chip.routed(16) == 1);
    CHECK(router.top_half(16) && a == 1 && router.drain() == 1 && a == 2 && router.serviced(16) == 1);
    CHECK(service.free_irq(n, 0) && !(disk.words[16] & 65536) && !router.bound(16));
    disk.words[21] = 4096;
    CHECK(!service.irq(n, Kind::msix, 0, 0, handler, &a) && Model::maps == 1);
    disk.words[21] = 0x80;
    CHECK(service.irq(n, Kind::msix, 1, 0, handler, &a));
    CHECK(Model::table[3] == 1 && Model::table[4] == 0xfee00000 && Model::table[6] == 64 && !Model::table[7]);
    CHECK(!service.irq(n, Kind::msix, 1, 0, handler, &b));
    CHECK(service.irq(n, Kind::msix, 0, 0, handler, &b) && Model::table[2] == 65 && Model::maps == 2);
    CHECK(service.mask(n, 1, true) && Model::table[7] && !Model::table[3]);
    CHECK(service.free_irq(n, 1) && Model::maps == 2 && router.bound(17));
    auto buffer = service.allocate(n, 4096, 0xffffffff);
    CHECK(buffer && !service.free(net, buffer.value()));
    CHECK(service.master(n, true));
    disk.words[26] = 1u << 21;
    CHECK(service.cleanup(owner).code() == StatusCode::busy && !(disk.words[1] & 4) && Model::maps == 2 && Model::dma);
    disk.words[26] = 0;
    CHECK(service.cleanup(owner) && !router.bound(17) && Model::maps == 0 && !(disk.words[1] & 4));
    CHECK(!Model::dma);
    CHECK(!disk.words[4] && !(disk.words[20] & 0x80000000));
    CHECK(bus.claim(n, owner) && service.irq(n, Kind::msi, 0, 0, handler, &a));
    CHECK(service.map(n, 0, 0, 4096, Attribute::uncached));
    const auto before = Model::writes;
    disk.gone = true;
    CHECK(service.master(n, true).code() == StatusCode::no_device);
    CHECK(!service.bar(n, 0) && !service.mask(n, 0, false));
    CHECK(service.cleanup(owner) && !Model::maps && !router.bound(16) && Model::writes == before);
    disk.gone = false;
    CHECK(!bus.claim(n, owner));
}

void firmware(bool arm, bool map)
{
    using namespace fdt_test;
    Tree tree;
    tree.root();
    tree.begin("pcie");
    tree.prop("compatible", string("pci-host-ecam-generic"));
    tree.prop("#address-cells", cells({3}));
    tree.prop("#size-cells", cells({2}));
    tree.prop("#interrupt-cells", cells({1}));
    tree.prop("bus-range", cells({0, 15}));
    tree.prop("reg", cells({0x40, 0x10000000, 0, 0x1000000}));
    tree.prop("ranges", cells({0x02000000, 0, 0x40000000, 0, 0x80000000, 0, 0x4000000, 0x03000000, 4, 0, 8, 0, 1, 0}));
    tree.prop("interrupt-map-mask", cells({0x1800, 0, 0, 7}));
    tree.prop("interrupt-map", arm ? cells({0x800, 0, 0, 2, 4, 0, 0, 0, 3, 4}) : cells({0x800, 0, 0, 2, 4, 33}));
    if (map)
    {
        tree.prop("msi-map", cells({0, 5, 0, 0x10000}));
    }
    else
    {
        tree.prop("msi-parent", cells({5}));
    }
    tree.end();
    tree.begin("controller");
    tree.prop("phandle", cells({4}));
    tree.prop("#address-cells", cells({arm ? 2u : 0u}));
    tree.prop("#interrupt-cells", cells({arm ? 3u : 1u}));
    tree.end();
    tree.begin("v2m");
    tree.prop("compatible", string("arm,gic-v2m-frame"));
    tree.prop("phandle", cells({5}));
    tree.prop("reg", cells({0, 0x8020000, 0, 4096}));
    tree.end();
    tree.end();
    boot::PciHost host{};
    CHECK(boot::parse_fdt_pci(tree.blob(), host));
    CHECK(host.ecam == 0x4010000000 && host.last_bus == 15 && host.count == 2 && host.v2m == 0x8020000);
    CHECK(host.ranges[1].wide && host.ranges[1].bus == 0x400000000 && host.ranges[1].physical == 0x800000000);
    CHECK(host.route(0, 5, 7, 2) && host.route(0, 5, 7, 2)->line == (arm ? 35 : 33) && !host.route(0, 1, 0, 3));
    tree.structure.pop_back();
    CHECK(!boot::parse_fdt_pci(tree.blob(), host) && host.ecam == 0x4010000000);
}
} // namespace

int main()
{
    firmware(true, false);
    firmware(true, true);
    firmware(false, false);
    topology();
    interrupts();
    std::puts("PCI_BUS_PASS scope=model");
}
