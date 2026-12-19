#pragma once

// Shared by the in-guest module tasks check
// (tests/kernel/points/module_tasks_checks.hpp) and the fixture module
// tasks.cpp, which exercises the blocking-context exports (GPU plan K1 rows
// 8 to 11). Not part of the SDK contract.

#include "ok/core/module_services.hpp"

#include <string_view>

namespace ok::test::tasks_fixture
{

inline constexpr std::string_view module_name{"ok-fixture-tasks"};
inline constexpr std::string_view interface_name{"ok.test.module-tasks.v1"};
inline constexpr std::string_view device_name{"module-tasks-0"};

inline constexpr u64 ms = 1'000'000;
inline constexpr u64 sleep_ms = 20;       // msleep in a task.
inline constexpr u64 timed_wait_ms = 15;  // A timed wait that times out.
inline constexpr u64 delayed_ms = 30;     // Delayed work.
inline constexpr u64 timer_ms = 10;       // A one-shot timer.
inline constexpr u32 mutex_rounds = 50;   // Per contending task.
inline constexpr u32 ordered_items = 5;

struct TasksReport
{
    // Row 8: tasks.
    int exit_code{0};          // A task's entry result through stop.
    int unstarted_code{0};     // stop on a task that never ran (-4).
    bool interrupted{false};   // An interruptible wait ended by stop.
    u32 tasks_created{0};
    // Row 8: work queues.
    u32 ordered_in_order{0};   // Items of the ordered queue that ran in queueing order.
    bool unbound_overlap{false}; // Two unbound items ran at once.
    u64 delayed_ns{0};         // Queueing to running of delayed work.
    bool cancelled_work_ran{true};
    // Row 9: timers and sleeps.
    u64 sleep_ns{0};
    u64 timer_ns{0};           // Arming to the callback.
    bool cancelled_timer_ran{true};
    bool callback_wait_denied{false};
    // Row 10: waits, mutexes, completions.
    u64 timed_wait_ns{0};
    bool timed_out{false};
    u32 mutex_counter{0};
    u32 contentions{0};
    u32 completion_woken{0};
    // Row 11: RCU.
    u32 rcu_callbacks{0};
    bool synchronized_in_task{false};
    bool read_side_wait_denied{false};
    u32 refusals{0};
};

class TasksFixtureDevice
{
  public:
    virtual Status exercise(TasksReport &report) = 0;

  protected:
    ~TasksFixtureDevice() = default;
};

} // namespace ok::test::tasks_fixture
