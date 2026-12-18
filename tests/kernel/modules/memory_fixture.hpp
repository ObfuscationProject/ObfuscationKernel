#pragma once

// Shared by the in-guest module services check
// (tests/kernel/points/module_services_checks.hpp) and the fixture module
// memory.cpp, which exercises the kernel's module memory exports (GPU plan K1
// rows 1, 2 and 6). Not part of the SDK contract.

#include "ok/core/module_services.hpp"

#include <string_view>

namespace ok::test::memory_fixture
{

inline constexpr std::string_view module_name{"ok-fixture-memory"};
inline constexpr std::string_view interface_name{"ok.test.module-memory.v1"};
inline constexpr std::string_view device_name{"module-memory-0"};

// The heap object, page run and coherent buffer the module keeps until
// release_held, so the kernel can check what is charged to it.
inline constexpr usize held_object_bytes = 100;
inline constexpr usize held_object_charge = 128; // Its slab class.
inline constexpr usize held_page_order = 3;
inline constexpr usize coherent_bytes = 5000;    // Two pages: an order-1 run.
inline constexpr usize coherent_order = 1;
inline constexpr usize heap_sizes_tested = 9;

[[nodiscard]] constexpr u8 pattern(usize index, usize seed)
{
    return static_cast<u8>((index * 7 + seed * 13 + 1) & 0xff);
}

struct HeapReport
{
    u32 allocated{0};  // Objects allocated and verified.
    u32 refusals{0};   // Refused calls that left the heap unchanged.
    uptr held{0};      // The kept object.
};

struct PageReport
{
    u32 runs{0};            // Runs allocated, written, referenced and dropped.
    u32 refusals{0};
    memory::PhysicalFrame held{};
    u64 held_physical{0};   // As native_module_physical_address reported it.
};

struct DmaReport
{
    u32 maps{0};            // Map, sync and unmap sequences that passed.
    u32 refusals{0};
    u64 mapped_bus{0};      // Bus address of the mapped run, and its kernel address.
    uptr mapped_address{0};
    bool coherent_profile{false};
    DmaCoherentBuffer coherent{};
};

// The kernel check calls into the module only through this interface.
class MemoryFixtureDevice
{
  public:
    virtual Status exercise_heap(HeapReport &report) = 0;
    virtual Status exercise_pages(PageReport &report) = 0;
    virtual Status exercise_dma(DmaReport &report) = 0;
    // Drops the module's own references to what it kept.
    virtual Status release_held() = 0;

  protected:
    ~MemoryFixtureDevice() = default;
};

} // namespace ok::test::memory_fixture
