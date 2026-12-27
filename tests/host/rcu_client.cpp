// Compile separately as boot, SDK and native module code.
#include "ok/core/module_services.hpp"
#include "ok/smp/rcu.hpp"

using namespace ok;
using namespace ok::smp;

#if defined(OK_NATIVE_MODULE_BUILD)
void module_reader(void (*inspect)(), const char* site)
{
    rcu_checkpoint(site);
    RcuReadGuard guard(site);
    native_module_rcu_read_lock();
    if (rcu_check(RcuCheck::block, site))
    {
        __builtin_trap();
    }
    native_module_rcu_read_unlock();
    inspect();
}
#elif defined(OK_TEST_BOOT_CLIENT)
bool boot_idle(void (*inspect)())
{
    if (!rcu_enter(RcuMode::idle))
    {
        return false;
    }
    inspect();
    rcu_resume();
    return true;
}
#else
int sdk_lookup(const std::atomic<int*>& root, void (*inspect)())
{
    RcuReadGuard reader;
    inspect();
    return *reader.load(root);
}
#endif
