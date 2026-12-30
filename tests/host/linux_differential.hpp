#pragma once

#include <array>
#include <functional>

enum class Child
{
    inherit,
    exec,
    group,
    session
};

// x86_64 Linux ABI. Host headers stay out of the freestanding runtime TU.
struct LinuxModel
{
    unsigned long base;
    void* memory;
    std::function<long(long, std::array<unsigned long, 6>)> call;
    std::function<int(int, int, Child)> child;
    std::function<long(long, std::array<unsigned long, 6>)> fork_call;
    std::function<void(bool)> owner;
};

void linux_differential(const LinuxModel&, unsigned sequences);
int linux_child_status(int fd, int alias);
