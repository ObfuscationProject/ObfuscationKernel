// Force code generation even when the profile cannot start a remote CPU.
#include "ok/sched/idle_window.hpp"
#include "user/runtime/private.hpp"

bool notify_idle(ok::sched::IdleWindow& window, bool remote)
{
    return window.earlier(remote);
}
