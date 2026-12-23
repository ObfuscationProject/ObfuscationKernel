// Hosted model of the load_module credential gate (src/core/module_control.hpp).
// No module is loaded here; the debug kernel's module-loader test point
// dispatches the actual system-call handler with these credentials.
#include "../../src/core/module_control.hpp"

#include <cstdio>
#include <cstdlib>

namespace
{
int failures = 0;

void check(bool condition, const char* what)
{
    if (!condition)
    {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}
} // namespace

int main()
{
    using ok::user::Credentials;
    const auto admitted = [](Credentials credentials) { return ok::core::check_module_control(credentials).ok(); };
    const auto permission = [](Credentials credentials)
    { return ok::core::check_module_control(credentials).code() == ok::StatusCode::permission; };
    check(admitted(ok::user::root_credentials()), "root");
    check(admitted(ok::user::kernel_credentials()), "kernel");
    check(permission(ok::user::default_user_credentials()), "ordinary user refused");
    auto real_root = ok::user::default_user_credentials();
    real_root.uid = ok::user::root_uid; // real 0, effective 1000
    real_root.suid = ok::user::root_uid;
    check(permission(real_root), "real-only root refused (the effective identity decides)");
    auto setuid_root = ok::user::default_user_credentials();
    setuid_root.euid = ok::user::root_uid; // real 1000, effective 0
    check(admitted(setuid_root), "effective root admitted");
    auto group_root = ok::user::default_user_credentials();
    group_root.gid = group_root.egid = ok::user::root_gid; // group 0 is no authority
    check(permission(group_root), "root group refused");
    auto saved_root = ok::user::default_user_credentials();
    saved_root.suid = ok::user::root_uid; // a saved 0 is no authority until it is effective again
    check(permission(saved_root), "saved-only root refused");
    if (failures)
    {
        return EXIT_FAILURE;
    }
    std::puts("PASS module control credential model: effective root or kernel only; no module executes");
    return EXIT_SUCCESS;
}
