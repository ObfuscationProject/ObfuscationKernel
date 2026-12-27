// LoongArch rescue input discovery with a model PCI service and RAM-backed BARs.
#include "ok/driver/qemu_virt/virtio_pci_input.hpp"

#include <array>
#include <cassert>
#include <cstdio>

using namespace ok;

namespace
{
// A non-PIE host binary keeps the model registers within 32-bit BAR offsets.
alignas(8) std::byte common[64]{};
alignas(8) std::byte notify[4]{};
alignas(8) std::byte input[16]{};
std::array<u32, 64> config{};
usize writes{}, pin_reads{};
bool unsafe_write{};

void capability(u8 at, u8 next, u8 type, std::byte* registers)
{
    constexpr uptr bar = 0x10000; // Slot 1, BAR 1.
    const auto address = reinterpret_cast<uptr>(registers);
    assert(address >= bar && address - bar <= 0xffffffff);
    config[at / 4] = 9 | (u32{next} << 8) | (u32{type} << 24);
    config[at / 4 + 1] = 1;
    config[at / 4 + 2] = static_cast<u32>(address - bar);
}
} // namespace

namespace ok::arch
{
u32 pci_config_read(PciFunction function, u16 offset)
{
    assert(!function.function && offset < 256 && !(offset % 4));
    pin_reads += offset == 0x3c;
    return function.slot == 1 ? config[offset / 4] : ~u32{0};
}

void pci_config_write(PciFunction function, u16 offset, u32 value)
{
    assert(function.slot == 1 && !function.function && offset < 256 && !(offset % 4));
    ++writes;
    if (offset == 4)
    {
        assert(!(value & 0xffff0000));
        value |= config[1] & 0xffff0000;
    }
    else
    {
        unsafe_write |= (config[1] & 7) != 0;
    }
    config[offset / 4] = value;
}
} // namespace ok::arch

int main()
{
    using namespace driver::qemu_virt;
    config[0] = 0x10521af4;
    config[1] = 0xf9100147;
    config[4] = 0x1001;
    config[5] = 0x28000000;
    config[8] = 0x30000004;
    config[9] = 1;
    config[0x34 / 4] = 0x40;
    config[0x3c / 4] = 0x1234030b;
    capability(0x40, 0x50, 1, common);
    capability(0x50, 0x64, 2, notify);
    capability(0x64, 0, 4, input);
    common[4] = std::byte{1}; // VERSION_1 in the high feature word.
    common[0x18] = std::byte{16};
    input[2] = std::byte{4};
    input[11] = std::byte{0x40}; // KEY_A.

    const auto refused = [](VirtioInputKind kind)
    {
        const auto before = config;
        VirtioPciInputDevice<0> probe;
        assert(!probe.initialize(kind) && !probe.slot());
        assert(config == before);
        assert(!unsafe_write);
    };
    config[0x34 / 4] = 0;
    refused(VirtioInputKind::keyboard);
    config[0x34 / 4] = 0x40;
    refused(VirtioInputKind::mouse);
    common[0x18] = std::byte{8};
    refused(VirtioInputKind::keyboard);
    common[0x18] = std::byte{16};

    VirtioPciInputDevice<0> keyboard, mouse;
    assert(keyboard.initialize(VirtioInputKind::keyboard));
    assert(keyboard.slot() == 1 && keyboard.interrupt_pin() == 3 && pin_reads == 1);
    assert(config[0x14 / 4] == 0x10000 && config[0x20 / 4] == 0x18000 && config[1] == 0xf9100146);
    const auto claimed = writes;
    assert(!mouse.initialize(VirtioInputKind::mouse) && writes == claimed && !unsafe_write);
    std::puts("VIRTIO_PCI_INPUT_PASS scope=model");
}
