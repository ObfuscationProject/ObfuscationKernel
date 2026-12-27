#pragma once

#include <cassert>
#include <csignal>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

// A timeout or a bad memory access is not an invariant trap.
template <typename Operation>
void expect_trap(Operation operation)
{
    const auto child = fork();
    assert(child >= 0);
    if (child == 0)
    {
        const rlimit limit{};
        setrlimit(RLIMIT_CORE, &limit);
        alarm(3);
        operation();
        _exit(0);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGILL);
}
