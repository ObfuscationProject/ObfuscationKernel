// The PCI configuration facility over a model of a board's register pair.
#include "arch/pci_config_port.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace ok;

#define CHECK(value)                                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(value))                                                                                                  \
        {                                                                                                              \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #value);                                                        \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{
// One address register and one data register, as on the PC.
struct Pair
{
    static u32 read(u32 address)
    {
        select(address);
        return cell().load(std::memory_order_relaxed);
    }

    static void write(u32 address, u32 value)
    {
        select(address);
        cell().store(value, std::memory_order_relaxed);
    }

    static void select(u32 address)
    {
        ++accesses;
        selected.store(address, std::memory_order_relaxed);
        std::this_thread::yield();
    }

    static std::atomic<u32>& cell()
    {
        const u32 address = selected.load(std::memory_order_relaxed);
        return registers[(address >> 11) & 31][(address >> 8) & 7][(address & 0xff) / 4];
    }

    static inline std::atomic<u32> selected{};
    static inline std::atomic<usize> accesses{};
    static inline std::array<std::array<std::array<std::atomic<u32>, 64>, 8>, 32> registers{};
};

constinit arch::detail::PciConfigPort<Pair> port{};

// Raw words as seen by the CPU at the Malta register pair.
struct MaltaPair
{
    static inline u32 selector{}, data{};

    static u32 read(u32 address)
    {
        selector = address;
        return data;
    }

    static void write(u32 address, u32 value)
    {
        selector = address;
        data = value;
    }
};

void malta()
{
    arch::detail::PciConfigPort<arch::detail::MaltaPciPorts<MaltaPair, std::endian::big>> big;
    MaltaPair::data = 0xab112046;
    CHECK(big.read({0, 0}, 0) == 0x462011ab && MaltaPair::selector == 0x80);
    MaltaPair::data = 0x070400f9;
    big.update({0, 0}, 4, 0x400, 0x2);
    CHECK(MaltaPair::selector == 0x04000080 && MaltaPair::data == 0x07000000);
    big.write({0, 0}, 0x40, 0x11223344);
    CHECK(MaltaPair::data == 0x44332211);
    CHECK(big.read({0, 1}, 0x40) == 0x11223344 && MaltaPair::selector == 0x40010080);
    big.write({10, 3}, 0x40, 0x11223344);
    CHECK(MaltaPair::selector == 0x40530080 && MaltaPair::data == 0x11223344);
    CHECK(big.read({10, 3}, 0x40) == 0x11223344);

    arch::detail::PciConfigPort<arch::detail::MaltaPciPorts<MaltaPair, std::endian::little>> little;
    little.write({0, 0}, 0x40, 0x11223344);
    CHECK(MaltaPair::selector == 0x80000040 && MaltaPair::data == 0x11223344);
    CHECK(little.read({0, 0}, 0x40) == 0x11223344);
}

void bounds()
{
    port.write({31, 7}, 252, 0x12345678);
    CHECK(port.read({31, 7}, 252) == 0x12345678 && Pair::selected == 0x8000fffc);
    port.write({31, 7, 0x45}, 252, 0);
    CHECK(Pair::selected == 0x8045fffc);
    const usize before = Pair::accesses;
    CHECK(port.read({0, 0, 0, 1}, 0) == ~u32{0});
    CHECK(port.read({32, 0}, 0) == ~u32{0} && port.read({0, 8}, 0) == ~u32{0});
    CHECK(port.read({0, 0}, 256) == ~u32{0} && port.read({0, 0}, 2) == ~u32{0});
    port.write({32, 0}, 0, 0);
    port.update({0, 0}, 6, 0, 1);
    CHECK(Pair::accesses == before);
}

// Clearing the interrupt mask must not acknowledge latched status bits.
void command()
{
    port.write({4, 0}, 4, 0xf9000407);
    port.update({4, 0}, 4, 0x400, 0x2);
    CHECK(port.read({4, 0}, 4) == 0x7);
    CHECK(!port.reserve({4, 0}));
    port.write({4, 0}, 4, 0);
    CHECK(port.reserve({4, 0}));
    port.write({4, 0}, 4, 7);
    port.update({4, 0}, 4, 0, 4);
    CHECK(!port.read({4, 0}, 4));
    port.write({4, 0}, 4, 2, true);
    CHECK(port.read({4, 0}, 4) == 2);
    port.release({4, 0});
    port.write({4, 0}, 0x40, 0xf0000001);
    port.update({4, 0}, 0x40, 1, 0x10);
    CHECK(port.read({4, 0}, 0x40) == 0xf0000010);
}

// Two drivers on two CPUs: one brings its device up while the other looks for
// its interrupt line again.
void two_drivers()
{
    constexpr u32 rounds = 20000;
    port.write({3, 0}, 0x3c, 0x0000010b);
    port.write({5, 0}, 0x40, 0);
    std::atomic<usize> wrong{};
    std::thread retry(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (u32 n = 0; n < rounds; ++n)
            {
                wrong += port.read({3, 0}, 0x3c) != 0x0000010b;
                port.update({5, 0}, 0x40, 0, 0);
            }
        }
    );
    for (u32 n = 1; n <= rounds; ++n)
    {
        port.update({5, 0}, 0x40, ~u32{0}, n);
        wrong += port.read({5, 0}, 0x40) != n;
    }
    retry.join();
    CHECK(!wrong && port.read({3, 0}, 0x3c) == 0x0000010b);
}
} // namespace

int main()
{
    malta();
    bounds();
    command();
    two_drivers();
    // A hosted build reaches no bus.
    CHECK(arch::pci_config_read({0, 0}, 0) == ~u32{0});
    std::puts("PCI_CONFIG_PASS scope=model");
}
