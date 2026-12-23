#pragma once

// Shared by the in-guest module loader check and the fixture modules built
// for it (provider.cpp, consumer.cpp). Not part of the SDK contract.

#include "ok/core/types.hpp"

#include <string_view>

namespace ok::test::module_fixture
{

inline constexpr std::string_view interface_name{"ok.test.module-fixture.v1"};
inline constexpr std::string_view provider_device{"module-fixture-0"};
inline constexpr std::string_view consumer_device{"module-fixture-1"};
inline constexpr u32 constructed_marker = 0x5eed1234u;

// The kernel calls into module code only through this interface.
class FixtureDevice
{
public:
    virtual u32 compute(u32 input) = 0;
    virtual std::string_view describe() const = 0;
    // Set by a module global constructor (.init_array) before init ran.
    virtual u32 constructed() const = 0;

protected:
    ~FixtureDevice() = default;
};

// Exported by the provider; imported by the consumer.
u32 provider_scale(u32 value);

// Reference formulas the kernel check recomputes.
inline constexpr u32 select_value(u32 x)
{
    constexpr u32 values[7] = {11, 23, 37, 41, 59, 61, 73};
    return values[x % 7];
}

inline constexpr u32 kernel_mix(u32 x)
{
    return (x * 2654435761u) ^ 0x9e3779b9u;
}

inline constexpr u32 provider_expected(u32 x)
{
    constexpr u32 primes[8] = {2, 3, 5, 7, 11, 13, 17, 19};
    const u32 operation = x % 3 == 0 ? x * 2 : x % 3 == 1 ? x * x : primes[x % 8];
    return operation + select_value(x) + (x % 16) * 3 + 7 + kernel_mix(x);
}

inline constexpr u32 provider_add_expected(u32 a, u32 b)
{
    return a + b + 7;
}

inline constexpr u32 provider_scale_expected(u32 value)
{
    return value * 5 + 1;
}

inline constexpr u32 consumer_expected(u32 x)
{
    return provider_add_expected(x, 5) * 2 + provider_scale_expected(x);
}

} // namespace ok::test::module_fixture

extern "C" ok::u32 module_fixture_provider_add(ok::u32 a, ok::u32 b);
