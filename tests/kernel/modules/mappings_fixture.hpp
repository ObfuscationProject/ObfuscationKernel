#pragma once

// Shared by the in-guest module mappings check
// (tests/kernel/points/module_mappings_checks.hpp) and the fixture module
// mappings.cpp, which exercises the kernel mapping exports (GPU plan K1
// row 3). Not part of the SDK contract.

#include "ok/core/module_services.hpp"

#include <string_view>

namespace ok::test::mappings_fixture
{

inline constexpr std::string_view module_name{"ok-fixture-mappings"};
inline constexpr std::string_view interface_name{"ok.test.module-mappings.v1"};
inline constexpr std::string_view device_name{"module-mappings-0"};

[[nodiscard]] constexpr u8 pattern(usize index, usize seed)
{
    return static_cast<u8>((index * 11 + seed * 29 + 3) & 0xff);
}

// The page runs and mappings the module keeps until release(), so the kernel
// can inspect the window entries behind them.
struct VmapReport
{
    u32 maps{0};            // vmaps that mapped and whose bytes checked out.
    u32 refusals{0};
    bool discontiguous_mapped{false}; // Two separate pages at one range (window profiles).
    KernelMapping scattered{};        // [page C, page A], cached (window profiles only).
    u64 scattered_physical[2]{};
    KernelMapping contiguous{};       // An order-1 run, cached.
    KernelMapping write_combining{};  // The same run, write-combining.
    KernelMapping uncached{};         // The same run, uncached.
    uptr run_address{0};              // The run's direct-map address and physical address.
    u64 run_physical{0};
};

// A device register the kernel knows on this profile: read-only with a
// known value, or an 8-bit scratch register (16550 SCR) the module may write.
struct MmioProbe
{
    u64 physical{0};
    u32 width{4};
    bool scratch{false};
    u32 expected{0}; // The value a read-only register holds.
};

struct IoremapReport
{
    u32 maps{0};
    u32 refusals{0};
    KernelMapping uncached{};
    KernelMapping write_combining{};
    u32 uncached_value{0};
    u32 write_combining_value{0};
    u32 scratch_written{0}; // What the module left in a scratch register.
};

class MappingsFixtureDevice
{
  public:
    virtual Status exercise_vmap(VmapReport &report) = 0;
    virtual Status exercise_ioremap(const MmioProbe &probe, IoremapReport &report) = 0;
    // Unmaps everything kept and frees the page runs.
    virtual Status release() = 0;

  protected:
    ~MappingsFixtureDevice() = default;
};

} // namespace ok::test::mappings_fixture
