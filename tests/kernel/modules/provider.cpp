// Fixture module "ok-fixture-provider": data and code relocations of every
// class the compiler emits for ordinary driver code (absolute data pointers,
// vtables, jump tables, cross-section calls, calls into the kernel), a global
// constructor, exports for another module and the kernel check, one published
// device, and a reference to kernel state that header-inline code shares.

#include <ok/core/module_abi.hpp>
#include <ok/smp/lock.hpp>
#include "fixture_interface.hpp"

namespace ok::test
{
u32 module_fixture_kernel_mix(u32 value);
} // namespace ok::test

namespace
{
using namespace ok;
using namespace ok::test::module_fixture;

u32 table_data[16];
const u32 primes[8] = {2, 3, 5, 7, 11, 13, 17, 19};
u32 counter = 7;
u32 constructed_value = 0;

struct Constructor
{
    Constructor()
    {
        constructed_value = constructed_marker;
    }
};

Constructor constructor_instance;

using Operation = u32 (*)(u32);

[[gnu::noinline]] u32 operation_double(u32 x)
{
    return x * 2;
}

[[gnu::noinline]] u32 operation_square(u32 x)
{
    return x * x;
}

[[gnu::noinline]] u32 operation_prime(u32 x)
{
    return primes[x % 8];
}

Operation operations[3] = {operation_double, operation_square, operation_prime};

[[gnu::noinline]] u32 select(u32 x)
{
    switch (x % 7)
    {
        case 0:
            return 11;
        case 1:
            return 23;
        case 2:
            return 37;
        case 3:
            return 41;
        case 4:
            return 59;
        case 5:
            return 61;
        default:
            return 73;
    }
}

[[gnu::cold, gnu::noinline]] u32 cold_path(u32 x)
{
    return table_data[x % 16];
}

class Device final : public FixtureDevice
{
public:
    u32 compute(u32 x) override
    {
        return operations[x % 3](x) + select(x) + cold_path(x) + counter + test::module_fixture_kernel_mix(x);
    }

    std::string_view describe() const override
    {
        return "provider";
    }

    u32 constructed() const override
    {
        return constructed_value;
    }
};

Device device;

Status init(NativeModuleContext& context)
{
    native_module_log(context, "init provider");
    for (u32 i = 0; i < 16; ++i)
    {
        table_data[i] = i * 3;
    }
    return native_module_publish_device(
        context,
        ModuleDeviceClass::generic,
        provider_device,
        interface_name,
        static_cast<FixtureDevice*>(&device)
    );
}

Status exit(NativeModuleContext& context)
{
    native_module_log(context, "exit provider");
    return native_module_withdraw_device(context, provider_device);
}
} // namespace

extern "C" u32 module_fixture_provider_add(u32 a, u32 b)
{
    return a + b + counter;
}

// The module's view of kernel state that header-inline code shares
// (ok/core/kernel_state.hpp): a module build imports the kernel's definition,
// so this is the kernel's address, not a private copy.
extern "C" const void* module_fixture_provider_shared_state()
{
    return &ok::smp::spin_service;
}

namespace ok::test::module_fixture
{
u32 provider_scale(u32 value)
{
    return value * 5 + 1;
}
} // namespace ok::test::module_fixture

OK_MODULE_EXPORTS()
{
    OK_MODULE_EXPORT(module_fixture_provider_add);
    OK_MODULE_EXPORT(module_fixture_provider_shared_state);
    OK_MODULE_EXPORT(ok::test::module_fixture::provider_scale);
}

OK_NATIVE_MODULE("ok-fixture-provider", "1", init, exit);
