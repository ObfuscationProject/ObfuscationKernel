#pragma once

#include "ok/boot/fdt.hpp"

#include <string_view>
#include <vector>

namespace fdt_test
{
using namespace ok;
using Bytes = std::vector<std::byte>;

inline void word(Bytes& out, u32 value)
{
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        out.push_back(std::byte(value >> shift));
    }
}

inline void write32(Bytes& out, usize position, u32 value)
{
    for (unsigned i = 0; i < 4; ++i)
    {
        out[position + i] = std::byte(value >> (24 - i * 8));
    }
}

inline void align(Bytes& out, usize boundary)
{
    while (out.size() % boundary)
    {
        out.push_back(std::byte{0});
    }
}

inline Bytes cells(std::initializer_list<u32> values)
{
    Bytes result;
    for (auto value : values)
    {
        word(result, value);
    }
    return result;
}

inline Bytes string(std::string_view text)
{
    Bytes result;
    for (auto character : text)
    {
        result.push_back(std::byte(character));
    }
    result.push_back(std::byte{0});
    return result;
}

struct Tree
{
    Bytes structure, strings;
    std::vector<boot::PhysicalRange> reservations;

    void begin(std::string_view name)
    {
        word(structure, 1);
        const auto value = string(name);
        structure.insert(structure.end(), value.begin(), value.end());
        align(structure, 4);
    }

    void end()
    {
        word(structure, 2);
    }

    void prop(std::string_view name, const Bytes& value)
    {
        word(structure, 3);
        word(structure, static_cast<u32>(value.size()));
        word(structure, static_cast<u32>(strings.size()));
        const auto label = string(name);
        strings.insert(strings.end(), label.begin(), label.end());
        structure.insert(structure.end(), value.begin(), value.end());
        align(structure, 4);
    }

    void root(u32 addresses = 2, u32 sizes = 2)
    {
        begin("");
        prop("#address-cells", cells({addresses}));
        prop("#size-cells", cells({sizes}));
    }

    void memory(const Bytes& reg, std::string_view name = "memory@40000000")
    {
        begin(name);
        prop("device_type", string("memory"));
        prop("reg", reg);
        end();
    }

    Bytes blob() const
    {
        Bytes out(40);
        for (auto range : reservations)
        {
            word(out, static_cast<u32>(range.address >> 32));
            word(out, static_cast<u32>(range.address));
            word(out, static_cast<u32>(range.size >> 32));
            word(out, static_cast<u32>(range.size));
        }
        for (unsigned i = 0; i < 4; ++i)
        {
            word(out, 0);
        }
        const auto structure_offset = out.size();
        out.insert(out.end(), structure.begin(), structure.end());
        word(out, 9);
        const auto strings_offset = out.size();
        out.insert(out.end(), strings.begin(), strings.end());
        write32(out, 0, 0xd00dfeed);
        write32(out, 4, static_cast<u32>(out.size()));
        write32(out, 8, static_cast<u32>(structure_offset));
        write32(out, 12, static_cast<u32>(strings_offset));
        write32(out, 16, 40);
        write32(out, 20, 17);
        write32(out, 24, 16);
        write32(out, 28, 7);
        write32(out, 32, static_cast<u32>(strings.size()));
        write32(out, 36, static_cast<u32>(structure.size() + 4));
        return out;
    }
};

} // namespace fdt_test
