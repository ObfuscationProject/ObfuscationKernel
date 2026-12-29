#include "ok/boot/acpi.hpp"
#include "ok/boot/cpu_topology.hpp"
#include "ok/time/rtc.hpp"
#include "pci.hpp"

#include <string_view>

namespace ok::boot
{
namespace
{

constexpr usize sdt_header_bytes = 36;
constexpr usize madt_header_bytes = 44;
constexpr u64 ebda_segment_pointer = 0x40e;
constexpr usize ebda_scan_bytes = 1024;
constexpr u64 bios_area = 0xe0000;
constexpr usize bios_area_bytes = 0x20000;

u16 le16(const std::byte* p)
{
    return static_cast<u16>(std::to_integer<u16>(p[0]) | (std::to_integer<u16>(p[1]) << 8));
}

u32 le32(const std::byte* p)
{
    return u32{le16(p)} | (u32{le16(p + 2)} << 16);
}

u64 le64(const std::byte* p)
{
    return u64{le32(p)} | (u64{le32(p + 4)} << 32);
}

// Both ranges are nonempty and were read, so their last bytes do not wrap.
bool overlaps(u64 a, u64 an, u64 b, u64 bn)
{
    return a <= b + (bn - 1) && b <= a + (an - 1);
}

bool signature(std::span<const std::byte> bytes, std::string_view expected)
{
    for (usize i = 0; i < expected.size(); ++i)
    {
        if (bytes[i] != std::byte(expected[i]))
        {
            return false;
        }
    }
    return true;
}

bool checksum(std::span<const std::byte> bytes)
{
    u8 sum = 0;
    for (auto byte : bytes)
    {
        sum = static_cast<u8>(sum + std::to_integer<u8>(byte));
    }
    return sum == 0;
}

Status unreadable()
{
    return Status::fault("ACPI structure is outside the readable physical window");
}

Status invalid(std::string_view message)
{
    return Status::invalid_argument(message);
}

// An empty result means the range wraps or the reader cannot supply all of it.
std::span<const std::byte> read(PhysicalReader reader, u64 physical, usize size)
{
    if (!reader.window || !size || size - 1 > ~u64{0} - physical)
    {
        return {};
    }
    const auto window = reader.window(reader.context, physical, size);
    if (!window.data() || window.size() != size)
    {
        return {};
    }
    return window;
}

struct Rsdp
{
    u8 revision{};
    u32 length{20};
    u32 rsdt{};
    u64 xsdt{};
};

Status read_rsdp(PhysicalReader reader, u64 address, Rsdp& output)
{
    const auto head = read(reader, address, 20);
    if (head.empty())
    {
        return unreadable();
    }
    if (!signature(head, "RSD PTR ") || !checksum(head))
    {
        return invalid("ACPI RSDP signature or checksum is invalid");
    }
    Rsdp rsdp{std::to_integer<u8>(head[15]), 20, le32(head.data() + 16), 0};
    if (rsdp.revision >= 2)
    {
        const auto extended = read(reader, address, 36);
        if (extended.empty())
        {
            return unreadable();
        }
        rsdp.length = le32(extended.data() + 20);
        if (rsdp.length < 36 || rsdp.length > 4096)
        {
            return invalid("ACPI RSDP length is invalid");
        }
        const auto full = read(reader, address, rsdp.length);
        if (full.empty())
        {
            return unreadable();
        }
        if (!checksum(full))
        {
            return invalid("ACPI RSDP extended checksum is invalid");
        }
        rsdp.xsdt = le64(extended.data() + 24);
    }
    output = rsdp;
    return Status::success();
}

bool scan(PhysicalReader reader, u64 start, usize size, u64& rsdp)
{
    const auto area = read(reader, start, size);
    for (usize offset = 0; offset + 20 <= area.size(); offset += 16)
    {
        Rsdp candidate;
        if (signature(area.subspan(offset), "RSD PTR ") && read_rsdp(reader, start + offset, candidate).ok())
        {
            rsdp = start + offset;
            return true;
        }
    }
    return false;
}

// Read a whole system description table after validating its header.
Status read_table(PhysicalReader reader, u64 address, std::span<const std::byte>& table)
{
    const auto header = read(reader, address, sdt_header_bytes);
    if (header.empty())
    {
        return unreadable();
    }
    const usize length = le32(header.data() + 4);
    if (length < sdt_header_bytes)
    {
        return invalid("ACPI table length is shorter than its header");
    }
    if (length > max_acpi_table_bytes)
    {
        return Status::overflow("ACPI table capacity exceeded");
    }
    const auto full = read(reader, address, length);
    if (full.empty())
    {
        return unreadable();
    }
    if (!checksum(full))
    {
        return invalid("ACPI table checksum is invalid");
    }
    table = full;
    return Status::success();
}

class MadtParser final
{
public:
    Status run(std::span<const std::byte> madt)
    {
        if (madt.size() < madt_header_bytes)
        {
            return invalid("ACPI MADT is truncated");
        }
        map_.local_apic_address = le32(madt.data() + 36);
        interrupts_.pcat_compat = (le32(madt.data() + 40) & 1) != 0;
        bool override_seen = false;
        for (usize offset = madt_header_bytes; offset < madt.size();)
        {
            if (madt.size() - offset < 2)
            {
                return invalid("ACPI MADT entry is truncated");
            }
            const auto type = std::to_integer<u8>(madt[offset]);
            const usize length = std::to_integer<u8>(madt[offset + 1]);
            if (length < 2 || length > madt.size() - offset)
            {
                return invalid("ACPI MADT entry length is invalid");
            }
            const auto* entry = madt.data() + offset;
            if (type == 0) // Processor Local APIC
            {
                if (length < 8)
                {
                    return invalid("ACPI MADT local APIC entry is truncated");
                }
                const auto id = std::to_integer<u8>(entry[3]);
                if (id != 0xff)
                {
                    if (auto status = add(id, le32(entry + 4)); !status.ok())
                    {
                        return status;
                    }
                }
            }
            else if (type == 1) // I/O APIC
            {
                // A malformed interrupt entry spoils only the interrupt
                // description; the CPU map still parses.
                if (length < 12 || !add_io_apic({std::to_integer<u8>(entry[2]), le32(entry + 4), le32(entry + 8)}))
                {
                    interrupts_.rejected = true;
                }
            }
            else if (type == 2) // Interrupt Source Override
            {
                if (length < 10
                    || !add_override(
                        std::to_integer<u8>(entry[2]),
                        std::to_integer<u8>(entry[3]),
                        le32(entry + 4),
                        le16(entry + 8)
                    ))
                {
                    interrupts_.rejected = true;
                }
            }
            else if (type == 5) // Local APIC Address Override
            {
                if (length < 12)
                {
                    return invalid("ACPI MADT local APIC override is truncated");
                }
                if (override_seen)
                {
                    return invalid("ACPI MADT overrides the local APIC address twice");
                }
                override_seen = true;
                map_.local_apic_address = le64(entry + 4);
            }
            else if (type == 9) // Processor Local x2APIC
            {
                if (length < 16)
                {
                    return invalid("ACPI MADT x2APIC entry is truncated");
                }
                const auto id = le32(entry + 4);
                if (id != 0xffffffff)
                {
                    if (auto status = add(id, le32(entry + 8), true); !status.ok())
                    {
                        return status;
                    }
                }
            }
            offset += length;
        }
        if (!map_.local_apic_address)
        {
            return invalid("ACPI MADT names no local APIC address");
        }
        if (!map_.count)
        {
            return Status::not_found("ACPI MADT describes no usable processors");
        }
        if (interrupts_.rejected)
        {
            interrupts_ = {.pcat_compat = interrupts_.pcat_compat, .rejected = true};
        }
        if (map_.enabled_count() > 1)
        {
            map_.method = CpuStartMethod::x86_sipi;
        }
        else
        {
            map_.up_reason = "single-cpu";
        }
        return Status::success();
    }

    [[nodiscard]] const CpuTopologyMap& map() const
    {
        return map_;
    }

    [[nodiscard]] const MadtInterrupts& interrupts() const
    {
        return interrupts_;
    }

private:
    // Flags bit 0 is Enabled; bit 1 (ACPI 6.3) is Online Capable. A processor
    // with neither flag is unusable and is not recorded.
    // Some firmware lists a CPU below the xAPIC limit both as a Local APIC and
    // as an x2APIC entry; like Linux, the x2APIC duplicate only adds its flag.
    Status add(u64 id, u32 flags, bool x2apic = false)
    {
        const bool enabled = flags & 1;
        if (!enabled && !(flags & 2))
        {
            return Status::success();
        }
        for (usize i = 0; i < map_.count; ++i)
        {
            if (map_.cpus[i].hardware_id == id)
            {
                if (!x2apic || id >= 0xff || recorded_x2apic_[i])
                {
                    return invalid("ACPI MADT describes an APIC id twice");
                }
                map_.cpus[i].enabled = map_.cpus[i].enabled || enabled;
                recorded_x2apic_[i] = true;
                return Status::success();
            }
        }
        if (map_.count == map_.cpus.size())
        {
            map_.truncated = true;
            return Status::success();
        }
        recorded_x2apic_[map_.count] = x2apic;
        map_.cpus[map_.count++] = {id, enabled, false};
        return Status::success();
    }

    // False for an I/O APIC without an address or described twice.
    bool add_io_apic(IoApicDescription io_apic)
    {
        if (io_apic.address == 0)
        {
            return false;
        }
        for (usize i = 0; i < interrupts_.io_apic_count; ++i)
        {
            if (interrupts_.io_apics[i].id == io_apic.id || interrupts_.io_apics[i].address == io_apic.address)
            {
                return false;
            }
        }
        if (interrupts_.io_apic_count == interrupts_.io_apics.size())
        {
            interrupts_.truncated = true;
        }
        else
        {
            interrupts_.io_apics[interrupts_.io_apic_count++] = io_apic;
        }
        return true;
    }

    // MPS INTI flags: polarity in bits 1:0 and trigger mode in bits 3:2, each
    // 0 (conforms to the bus), 1 (active high, edge) or 3 (active low,
    // level); 2 is reserved. The ISA bus is edge-triggered and active high.
    // False for a bus other than ISA, no ISA IRQ, reserved flags, an IRQ
    // overridden twice or two IRQs onto one GSI.
    bool add_override(u8 bus, u8 source, u32 gsi, u16 flags)
    {
        const unsigned polarity = flags & 3, trigger = (flags >> 2) & 3;
        if (bus != 0 || source >= MadtInterrupts::isa_irqs || polarity == 2 || trigger == 2
            || interrupts_.overridden[source])
        {
            return false;
        }
        for (u8 irq = 0; irq < MadtInterrupts::isa_irqs; ++irq)
        {
            if (interrupts_.overridden[irq] && interrupts_.isa[irq].gsi == gsi)
            {
                return false;
            }
        }
        interrupts_.overridden[source] = true;
        interrupts_.isa[source] = {gsi, trigger == 3, polarity == 3};
        return true;
    }

    CpuTopologyMap map_{};
    MadtInterrupts interrupts_{};
    std::array<bool, smp::max_cpus> recorded_x2apic_{};
};

// The one table with this signature listed by the root table, or empty.
Status find_table(PhysicalReader reader, u64 rsdp_address, std::string_view wanted, std::span<const std::byte>& table)
{
    Rsdp rsdp;
    if (auto status = read_rsdp(reader, rsdp_address, rsdp); !status.ok())
    {
        return status;
    }
    const bool extended = rsdp.revision >= 2 && rsdp.xsdt;
    const u64 root_address = extended ? rsdp.xsdt : rsdp.rsdt;
    if (!root_address)
    {
        return invalid("ACPI RSDP names no root table");
    }
    std::span<const std::byte> root;
    if (auto status = read_table(reader, root_address, root); !status.ok())
    {
        return status;
    }
    if (!signature(root, extended ? "XSDT" : "RSDT"))
    {
        return invalid("ACPI root table signature is invalid");
    }
    const usize entry_bytes = extended ? 8 : 4;
    if ((root.size() - sdt_header_bytes) % entry_bytes)
    {
        return invalid("ACPI root table length is not a whole number of entries");
    }
    std::span<const std::byte> found;
    for (usize offset = sdt_header_bytes; offset < root.size(); offset += entry_bytes)
    {
        const u64 address = extended ? le64(root.data() + offset) : le32(root.data() + offset);
        if (!address)
        {
            continue;
        }
        const auto header = read(reader, address, sdt_header_bytes);
        if (header.empty())
        {
            return unreadable();
        }
        if (!signature(header, wanted))
        {
            continue;
        }
        if (!found.empty())
        {
            return invalid("ACPI root table lists a table twice");
        }
        if (auto status = read_table(reader, address, found); !status.ok())
        {
            return status;
        }
    }
    if (found.empty())
    {
        return Status::not_found("ACPI root table lacks the table");
    }
    table = found;
    return Status::success();
}

// A Generic Address Structure at offset (12 bytes), if usable.
AcpiRegister generic_address(std::span<const std::byte> table, usize offset)
{
    AcpiRegister result{};
    if (table.size() < offset + 12)
    {
        return result;
    }
    const auto space = std::to_integer<u8>(table[offset]);
    const auto bits = std::to_integer<u8>(table[offset + 1]);
    const auto access = std::to_integer<u8>(table[offset + 3]);
    const u64 address = le64(table.data() + offset + 4);
    if (!address || (space != 0 && space != 1))
    {
        return result;
    }
    // The access size field (1..3 = byte, word, dword), else the register width.
    const u8 width = access >= 1 && access <= 3 ? static_cast<u8>(1u << (access - 1))
                     : bits == 8                ? 1
                     : bits == 16               ? 2
                     : bits == 32               ? 4
                                                : 0;
    if (!width || (space == 1 && address > 0xffff))
    {
        return result;
    }
    result = {true, space == 1 ? AcpiSpace::io : AcpiSpace::memory, address, width};
    return result;
}

// AML: NameOp "_S5_" PackageOp PkgLength NumElements, then SLP_TYPa and
// SLP_TYPb as ZeroOp, OneOp, BytePrefix byte or a small constant.
bool sleep_type_s5(std::span<const std::byte> dsdt, u8& a, u8& b)
{
    const auto byte = [&](usize at) { return std::to_integer<u8>(dsdt[at]); };
    for (usize at = sdt_header_bytes; at + 8 <= dsdt.size(); ++at)
    {
        if (byte(at) != '_' || byte(at + 1) != 'S' || byte(at + 2) != '5' || byte(at + 3) != '_')
        {
            continue;
        }
        // NameOp directly before, or a root/parent prefix before that.
        if (at < 1
            || (byte(at - 1) != 0x08
                && !(at >= 2 && byte(at - 2) == 0x08 && (byte(at - 1) == '\\' || byte(at - 1) == '^'))))
        {
            continue;
        }
        usize p = at + 4;
        if (byte(p++) != 0x12) // PackageOp
        {
            continue;
        }
        const usize length_bytes = byte(p) >> 6;
        p += 1 + length_bytes;
        if (p >= dsdt.size())
        {
            return false;
        }
        ++p; // NumElements
        u8 values[2]{};
        for (u8& value : values)
        {
            if (p >= dsdt.size())
            {
                return false;
            }
            const u8 op = byte(p++);
            if (op == 0x0a) // BytePrefix
            {
                if (p >= dsdt.size())
                {
                    return false;
                }
                value = byte(p++);
            }
            else if (op == 0x00 || op == 0x01)
            {
                value = op;
            }
            else
            {
                return false;
            }
        }
        a = values[0];
        b = values[1];
        return true;
    }
    return false;
}

} // namespace

Status parse_acpi_mcfg(PhysicalReader reader, u64 rsdp, PciHosts& output)
{
    std::span<const std::byte> table;
    if (auto status = find_table(reader, rsdp, "MCFG", table); !status)
    {
        return status;
    }
    if (table.size() < 60 || (table.size() - 44) % 16 || (table.size() - 44) / 16 > output.hosts.size())
    {
        return invalid("invalid MCFG length");
    }
    // Validate every allocation before publishing any of them.
    for (usize i = 44; i < table.size(); i += 16)
    {
        const auto* p = table.data() + i;
        const u64 base = le64(p);
        const u8 start = static_cast<u8>(p[10]), end = static_cast<u8>(p[11]);
        if (!base || (base & 0xfffff) || start > end || base > ~u64{0} - (((u64{end} + 1) << 20) - 1))
        {
            return invalid("invalid MCFG aperture");
        }
        for (usize j = 44; j < i; j += 16)
        {
            const auto* prev = table.data() + j;
            if (le16(prev + 8) == le16(p + 8) && start <= static_cast<u8>(prev[11]) && end >= static_cast<u8>(prev[10]))
            {
                return invalid("overlapping MCFG buses");
            }
        }
    }
    output.count = 0;
    for (usize i = 44; i < table.size(); i += 16)
    {
        const auto* p = table.data() + i;
        auto& h = output.hosts[output.count++];
        h = {};
        h.segment = le16(p + 8);
        h.first_bus = static_cast<u8>(p[10]);
        h.last_bus = static_cast<u8>(p[11]);
        h.ecam = le64(p) + (u64{h.first_bus} << 20);
    }
    return {};
}

Status parse_acpi_power(PhysicalReader reader, u64 rsdp_address, AcpiPowerControl& output)
{
    std::span<const std::byte> fadt;
    if (auto status = find_table(reader, rsdp_address, "FACP", fadt); !status.ok())
    {
        return status;
    }
    if (fadt.size() < 116)
    {
        return invalid("ACPI FADT is too short for its PM1 control blocks");
    }
    AcpiPowerControl control{};
    const u32 flags = le32(fadt.data() + 112);
    control.hardware_reduced = (flags & (1u << 20)) != 0;
    // PM1 control blocks: the 64-bit X_ fields when present, else the 32-bit ports.
    control.pm1a_control = generic_address(fadt, 172);
    control.pm1b_control = generic_address(fadt, 184);
    if (!control.pm1a_control.present && le32(fadt.data() + 64) && le32(fadt.data() + 64) <= 0xffff)
    {
        control.pm1a_control = {true, AcpiSpace::io, le32(fadt.data() + 64), 2};
    }
    if (!control.pm1b_control.present && le32(fadt.data() + 68) && le32(fadt.data() + 68) <= 0xffff)
    {
        control.pm1b_control = {true, AcpiSpace::io, le32(fadt.data() + 68), 2};
    }
    control.sleep_control = generic_address(fadt, 244);
    if ((flags & (1u << 10)) && fadt.size() >= 129)
    {
        control.reset = generic_address(fadt, 116);
        control.reset_value = std::to_integer<u8>(fadt[128]);
    }
    const u64 dsdt_address =
        fadt.size() >= 148 && le64(fadt.data() + 140) ? le64(fadt.data() + 140) : le32(fadt.data() + 40);
    if (dsdt_address)
    {
        std::span<const std::byte> dsdt;
        if (auto status = read_table(reader, dsdt_address, dsdt); !status.ok())
        {
            return status;
        }
        if (!signature(dsdt, "DSDT"))
        {
            return invalid("ACPI FADT DSDT signature is invalid");
        }
        control.s5 = sleep_type_s5(dsdt, control.s5_a, control.s5_b);
    }
    output = control;
    return Status::success();
}

Status parse_acpi_cmos_clock(PhysicalReader reader, u64 rsdp_address, AcpiCmosClock& output)
{
    std::span<const std::byte> fadt;
    if (auto status = find_table(reader, rsdp_address, "FACP", fadt); !status.ok())
    {
        return status;
    }
    if (fadt.size() < 116)
    {
        return invalid("ACPI FADT is too short for its CMOS clock fields");
    }
    const auto century = std::to_integer<u8>(fadt[108]);
    output = {
        .absent = (le16(fadt.data() + 109) & (1u << 5)) != 0,
        .century_index = time::mc146818_century_index(century) ? century : u8{0}
    };
    return Status::success();
}

Status find_acpi_rsdp(PhysicalReader reader, u64& rsdp)
{
    if (const auto pointer = read(reader, ebda_segment_pointer, 2); !pointer.empty())
    {
        const u64 ebda = u64{le16(pointer.data())} << 4;
        if (ebda >= 0x400 && scan(reader, ebda, ebda_scan_bytes, rsdp))
        {
            return Status::success();
        }
    }
    if (scan(reader, bios_area, bios_area_bytes, rsdp))
    {
        return Status::success();
    }
    return Status::not_found("ACPI RSDP not found");
}

Status parse_acpi_madt(PhysicalReader reader, u64 rsdp_address, CpuTopologyMap& output, MadtInterrupts* interrupts)
{
    Rsdp rsdp;
    if (auto status = read_rsdp(reader, rsdp_address, rsdp); !status.ok())
    {
        return status;
    }
    const bool extended = rsdp.revision >= 2 && rsdp.xsdt;
    const u64 root_address = extended ? rsdp.xsdt : rsdp.rsdt;
    if (!root_address)
    {
        return invalid("ACPI RSDP names no root table");
    }
    std::span<const std::byte> root;
    if (auto status = read_table(reader, root_address, root); !status.ok())
    {
        return status;
    }
    if (!signature(root, extended ? "XSDT" : "RSDT"))
    {
        return invalid("ACPI root table signature is invalid");
    }
    const usize entry_bytes = extended ? 8 : 4;
    if ((root.size() - sdt_header_bytes) % entry_bytes)
    {
        return invalid("ACPI root table length is not a whole number of entries");
    }
    std::span<const std::byte> madt;
    for (usize offset = sdt_header_bytes; offset < root.size(); offset += entry_bytes)
    {
        const u64 address = extended ? le64(root.data() + offset) : le32(root.data() + offset);
        if (!address)
        {
            continue;
        }
        const auto header = read(reader, address, sdt_header_bytes);
        if (header.empty())
        {
            return unreadable();
        }
        if (!signature(header, "APIC"))
        {
            continue;
        }
        if (!madt.empty())
        {
            return invalid("ACPI describes more than one MADT");
        }
        if (auto status = read_table(reader, address, madt); !status.ok())
        {
            return status;
        }
        if (overlaps(address, madt.size(), root_address, root.size())
            || overlaps(address, madt.size(), rsdp_address, rsdp.length))
        {
            return invalid("ACPI MADT overlaps the root table or RSDP");
        }
    }
    if (madt.empty())
    {
        return Status::not_found("ACPI root table lists no MADT");
    }
    MadtParser parser;
    if (auto status = parser.run(madt); !status.ok())
    {
        return status;
    }
    output = parser.map();
    if (interrupts != nullptr)
    {
        *interrupts = parser.interrupts();
    }
    return Status::success();
}

} // namespace ok::boot
