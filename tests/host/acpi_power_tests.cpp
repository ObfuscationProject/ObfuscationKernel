// Hosted model of boot::parse_acpi_power over synthetic physical memory:
// FADT PM1 control blocks (32-bit ports and 64-bit X_ fields), the reset
// register gated by RESET_REG_SUP, the hardware-reduced sleep control
// register, the DSDT \_S5_ package forms and refusals. No port is touched.
#include "../../src/boot/pci.hpp"
#include "ok/boot/acpi.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

using namespace ok;
using Bytes = std::vector<std::byte>;

namespace
{
int failures = 0;
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #condition);                                            \
            ++failures;                                                                                                \
        }                                                                                                              \
    while (0)

struct Memory
{
    Bytes bytes = Bytes(0x20000);

    static std::span<const std::byte> window(void* context, u64 physical, usize size)
    {
        auto& memory = *static_cast<Memory*>(context);
        if (physical > memory.bytes.size() || size > memory.bytes.size() - physical)
        {
            return {};
        }
        return {memory.bytes.data() + physical, size};
    }

    void put(u64 address, const Bytes& data)
    {
        std::memcpy(bytes.data() + address, data.data(), data.size());
    }

    boot::PhysicalReader reader()
    {
        return {&Memory::window, this};
    }
};

void le(Bytes& out, u64 value, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
    {
        out.push_back(std::byte(value >> (8 * i)));
    }
}

void text(Bytes& out, std::string_view value)
{
    for (char c : value)
    {
        out.push_back(std::byte(c));
    }
}

void checksum(Bytes& out, usize position, usize begin = 0, usize end = 0)
{
    end = end ? end : out.size();
    u8 sum = 0;
    out[position] = std::byte{0};
    for (usize i = begin; i < end; ++i)
    {
        sum = static_cast<u8>(sum + std::to_integer<u8>(out[i]));
    }
    out[position] = std::byte(static_cast<u8>(-sum));
}

Bytes rsdp(u32 rsdt)
{
    Bytes out;
    text(out, "RSD PTR ");
    le(out, 0, 1);
    text(out, "OKTEST");
    le(out, 0, 1);
    le(out, rsdt, 4);
    checksum(out, 8);
    return out;
}

Bytes sdt(std::string_view signature, const Bytes& body, u8 revision = 1)
{
    Bytes out;
    text(out, signature);
    le(out, 36 + body.size(), 4);
    le(out, revision, 1);
    le(out, 0, 1);
    text(out, "OKTESTOKTABLE ");
    le(out, 1, 4);
    text(out, "OKTS");
    le(out, 1, 4);
    out.insert(out.end(), body.begin(), body.end());
    checksum(out, 9);
    return out;
}

// A FADT body (everything after the 36-byte header) of `size` bytes.
Bytes fadt_body(usize size, u32 dsdt, u32 pm1a, u32 flags)
{
    Bytes body(size - 36);
    auto put32 = [&](usize offset, u32 value)
    {
        for (int i = 0; i < 4; ++i)
        {
            body[offset - 36 + i] = std::byte(value >> (8 * i));
        }
    };
    put32(40, dsdt);
    put32(64, pm1a);
    if (size >= 116)
    {
        put32(112, flags);
    }
    return body;
}

void gas(Bytes& body, usize offset, u8 space, u8 bits, u8 access, u64 address)
{
    body[offset - 36] = std::byte(space);
    body[offset - 36 + 1] = std::byte(bits);
    body[offset - 36 + 3] = std::byte(access);
    for (int i = 0; i < 8; ++i)
    {
        body[offset - 36 + 4 + i] = std::byte(address >> (8 * i));
    }
}

// DefinitionBlock with Name (_S5, Package (4) { a, b, 0, 0 }) in the given encodings.
Bytes dsdt(const Bytes& a, const Bytes& b, bool root_prefix = false)
{
    Bytes body;
    text(body, "\x10\x05_SB_"); // unrelated scope noise
    body.push_back(std::byte{0x08});
    if (root_prefix)
    {
        body.push_back(std::byte{'\\'});
    }
    text(body, "_S5_");
    body.push_back(std::byte{0x12});
    body.push_back(std::byte(static_cast<u8>(2 + a.size() + b.size() + 2)));
    body.push_back(std::byte{4});
    body.insert(body.end(), a.begin(), a.end());
    body.insert(body.end(), b.begin(), b.end());
    body.push_back(std::byte{0});
    body.push_back(std::byte{0});
    return sdt("DSDT", body);
}

struct Layout
{
    Memory memory;
    u64 rsdp_address = 0x100, rsdt = 0x200, fadt = 0x1000, dsdt_address = 0x2000;

    void install(const Bytes& fadt_table, const Bytes& dsdt_table)
    {
        Bytes root_body;
        le(root_body, fadt, 4);
        memory.put(rsdp_address, rsdp(static_cast<u32>(rsdt)));
        memory.put(rsdt, sdt("RSDT", root_body));
        memory.put(fadt, fadt_table);
        memory.put(dsdt_address, dsdt_table);
    }
};
} // namespace

int main()
{
    const Bytes zero{std::byte{0}}, five{std::byte{0x0a}, std::byte{5}}, one{std::byte{1}};
    { // ACPI 1.0 FADT: 32-bit PM1a port, no reset register, \_S5_ { Zero, Zero }.
        Layout l;
        l.install(sdt("FACP", fadt_body(116, 0x2000, 0x604, 0)), dsdt(zero, zero));
        boot::AcpiPowerControl c{};
        CHECK(boot::parse_acpi_power(l.memory.reader(), l.rsdp_address, c).ok());
        CHECK(
            c.pm1a_control.present && c.pm1a_control.space == boot::AcpiSpace::io && c.pm1a_control.address == 0x604
            && c.pm1a_control.width == 2
        );
        CHECK(!c.pm1b_control.present && !c.reset.present && c.s5 && c.s5_a == 0 && c.s5_b == 0);
    }
    { // FADT 3+: X_PM1a GAS wins, RESET_REG with RESET_REG_SUP, BytePrefix and OneOp S5 values, \ prefix.
        Layout l;
        auto body = fadt_body(244, 0x2000, 0x604, 1u << 10);
        gas(body, 116, 1, 8, 1, 0xcf9);
        body[128 - 36] = std::byte{0x06};
        gas(body, 172, 1, 16, 2, 0xb004);
        l.install(sdt("FACP", body, 3), dsdt(five, one, true));
        boot::AcpiPowerControl c{};
        CHECK(boot::parse_acpi_power(l.memory.reader(), l.rsdp_address, c).ok());
        CHECK(c.pm1a_control.address == 0xb004 && c.pm1a_control.width == 2);
        CHECK(c.reset.present && c.reset.address == 0xcf9 && c.reset.width == 1 && c.reset_value == 6);
        CHECK(c.s5 && c.s5_a == 5 && c.s5_b == 1);
    }
    { // A reset register without RESET_REG_SUP is not a reset control.
        Layout l;
        auto body = fadt_body(244, 0x2000, 0x604, 0);
        gas(body, 116, 1, 8, 1, 0xcf9);
        l.install(sdt("FACP", body, 3), dsdt(zero, zero));
        boot::AcpiPowerControl c{};
        CHECK(boot::parse_acpi_power(l.memory.reader(), l.rsdp_address, c).ok() && !c.reset.present);
    }
    { // Hardware-reduced: sleep control register in memory space; no PM1.
        Layout l;
        auto body = fadt_body(268, 0x2000, 0, 1u << 20);
        gas(body, 244, 0, 8, 1, 0x100e001c);
        l.install(sdt("FACP", body, 6), dsdt(five, five));
        boot::AcpiPowerControl c{};
        CHECK(boot::parse_acpi_power(l.memory.reader(), l.rsdp_address, c).ok());
        CHECK(
            c.hardware_reduced && !c.pm1a_control.present && c.sleep_control.present
            && c.sleep_control.space == boot::AcpiSpace::memory && c.sleep_control.address == 0x100e001c
            && c.sleep_control.width == 1 && c.s5_a == 5
        );
    }
    { // Unusable spaces and an I/O address above 64 KiB stay absent.
        Layout l;
        auto body = fadt_body(244, 0x2000, 0, 1u << 10);
        gas(body, 116, 2, 8, 1, 0xcf9);    // PCI configuration space
        gas(body, 172, 1, 16, 2, 0x10000); // I/O beyond the port space
        l.install(sdt("FACP", body, 3), dsdt(zero, zero));
        boot::AcpiPowerControl c{};
        CHECK(boot::parse_acpi_power(l.memory.reader(), l.rsdp_address, c).ok());
        CHECK(!c.reset.present && !c.pm1a_control.present);
    }
    { // No \_S5_ object: parsed, but no soft-off type.
        Layout l;
        l.install(sdt("FACP", fadt_body(116, 0x2000, 0x604, 0)), sdt("DSDT", Bytes(16)));
        boot::AcpiPowerControl c{};
        CHECK(boot::parse_acpi_power(l.memory.reader(), l.rsdp_address, c).ok() && !c.s5);
    }
    { // A corrupted FADT checksum and a missing FADT refuse and leave the output alone.
        Layout l;
        auto table = sdt("FACP", fadt_body(116, 0x2000, 0x604, 0));
        table[20] = std::byte{0x55};
        l.install(table, dsdt(zero, zero));
        boot::AcpiPowerControl c{};
        c.s5_a = 9;
        CHECK(!boot::parse_acpi_power(l.memory.reader(), l.rsdp_address, c).ok() && c.s5_a == 9);
        Layout m;
        m.install(sdt("APIC", Bytes(8)), dsdt(zero, zero));
        CHECK(boot::parse_acpi_power(m.memory.reader(), m.rsdp_address, c).code() == StatusCode::not_found);
    }
    { // The CMOS clock: CENTURY (108) inside CMOS RAM only, the NO_CMOS_RTC flag (IAPC_BOOT_ARCH bit 5), refusals.
        const auto parse = [&](u8 century, u16 boot_flags, usize size, boot::AcpiCmosClock& clock)
        {
            Layout l;
            auto body = fadt_body(size, 0x2000, 0x604, 0);
            body[108 - 36] = std::byte(century);
            body[109 - 36] = std::byte(boot_flags);
            body[110 - 36] = std::byte(boot_flags >> 8);
            l.install(sdt("FACP", body), dsdt(zero, zero));
            return boot::parse_acpi_cmos_clock(l.memory.reader(), l.rsdp_address, clock);
        };
        boot::AcpiCmosClock clock{};
        CHECK(parse(0x32, 0, 116, clock).ok() && !clock.absent && clock.century_index == 0x32);
        CHECK(parse(0, 0xffdf, 116, clock).ok() && !clock.absent && clock.century_index == 0);
        CHECK(parse(0x7f, 0x20, 244, clock).ok() && clock.absent && clock.century_index == 0x7f);
        for (u8 outside : {u8{0x09}, u8{0x0d}, u8{0x80}, u8{0xff}})
        {
            CHECK(parse(outside, 0, 116, clock).ok() && clock.century_index == 0);
        }
        clock = {.absent = true, .century_index = 0x37};
        CHECK(!parse(0x32, 0, 112, clock).ok() && clock.absent && clock.century_index == 0x37);
        Layout missing;
        missing.install(sdt("APIC", Bytes(8)), dsdt(zero, zero));
        CHECK(
            boot::parse_acpi_cmos_clock(missing.memory.reader(), missing.rsdp_address, clock).code()
            == StatusCode::not_found
        );
    }
    {
        Layout l;
        Bytes body(8);
        le(body, 0x400000000, 8);
        le(body, 2, 2);
        le(body, 0x0703, 2);
        le(body, 0, 4);
        l.install(sdt("MCFG", body), {});
        boot::PciHosts hosts{};
        CHECK(boot::parse_acpi_mcfg(l.memory.reader(), l.rsdp_address, hosts));
        CHECK(hosts.count == 1 && hosts.find(2, 3) && hosts.find(2, 7) && !hosts.find(2, 8) && !hosts.find(0, 3));
        CHECK(hosts.hosts[0].ecam == 0x400300000);
        auto twice = body;
        twice.insert(twice.end(), body.begin() + 8, body.end());
        l.install(sdt("MCFG", twice), {});
        CHECK(!boot::parse_acpi_mcfg(l.memory.reader(), l.rsdp_address, hosts) && hosts.count == 1);
        body.pop_back();
        l.install(sdt("MCFG", body), {});
        CHECK(!boot::parse_acpi_mcfg(l.memory.reader(), l.rsdp_address, hosts));
    }
    if (failures)
    {
        return 1;
    }
    std::puts(
        "PASS hosted ACPI power controls: PM1 blocks, reset register, sleep control, \\_S5_ forms, the CMOS clock, "
        "refusals"
    );
    return 0;
}
