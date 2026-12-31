#pragma once

#include "graphics.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/smp/lock.hpp"

namespace ok::domain
{
// What the graphics service needs of a running kernel (graphics.cpp).
class GraphicsHost final
{
public:
    using Lock = smp::FineLock<smp::LockRank::driver_domain>;
    using Guard = Lock::Guard;

    enum class Wait : u8
    {
        done,
        timeout,
        signal
    };

    static void wake_worker();
    static void wake_place(usize place);
    static void wake_file(ModuleFile* file);
    static bool alive(const ModuleCall& call);
    static void name(const ModuleCall& call, char (&out)[16]);
    static bool copy_in(const ModuleCall& call, void* to, uptr from, usize size);
    static bool copy_out(const ModuleCall& call, uptr to, const void* from, usize size);
    // A new file without a number, at a free descriptor of the caller. A negative Linux error without one.
    static i64 reserve(const ModuleCall& call, void* record, u32 flags, ModuleFile*& file);
    static void cancel(const ModuleCall& call, i32 fd);
    // The record behind a descriptor of the caller, or null for a file of others.
    static void* find(const ModuleCall& call, i32 fd);
    static void zap(const void* mapping);
    static void* allocate(usize size);
    static void release(void* object, usize size);

    template <class T>
    static T* make()
    {
        auto* object = allocate(sizeof(T));
        return object ? ::new (object) T{} : nullptr;
    }

    template <class T>
    static void drop(T* object)
    {
        release(object, sizeof(T));
    }

    template <class Ready>
    static Wait await(usize place, Ready ready, bool signals)
    {
        return wait(place, [](void* data) { return (*static_cast<Ready*>(data))(); }, &ready, signals);
    }

    template <class Ready>
    static void job(Ready ready)
    {
        look([](void* data) { return (*static_cast<Ready*>(data))(); }, &ready);
    }

private:
    static Wait wait(usize place, bool (*ready)(void*), void* data, bool signals);
    static void look(bool (*ready)(void*), void* data);
};

using GraphicsService = Graphics<GraphicsHost>;

// The one graphics service. Null without memory for it. It stays for the whole boot, like the files it serves.
[[nodiscard]] GraphicsService* graphics_service();
// Publishes the nodes that the driver asked for. Nodes that stay keep their files over a restart.
void publish_nodes(const ll_graphics& region, const PciDevice& device);
// Offers the picture to the native desktop, once. Under the kernel lock.
void offer_screen();
// Uses the driver as a program and the desktop would, at the kernel's own boot check.
[[nodiscard]] bool check_graphics();
} // namespace ok::domain
