// Fixture module "ok-fixture-consumer": requires the provider and imports its
// exports (a C and a C++ linkage name), so loading it takes a dependency
// reference on the provider; publishes a device whose code calls into the
// provider. Built a second time with OK_MODULE_FIXTURE_UNDECLARED as
// "ok-fixture-undeclared", which imports the same symbols without requiring
// the provider and must be refused.

#include <ok/core/module_abi.hpp>
#include "fixture_interface.hpp"

namespace
{
using namespace ok;
using namespace ok::test::module_fixture;

class Device final : public FixtureDevice
{
public:
    u32 compute(u32 x) override
    {
        return module_fixture_provider_add(x, 5) * 2 + provider_scale(x);
    }

    std::string_view describe() const override
    {
        return "consumer";
    }

    u32 constructed() const override
    {
        return constructed_marker;
    }
};

Device device;

Status init(NativeModuleContext& context)
{
    native_module_log(context, "init consumer");
    return native_module_publish_device(
        context,
        ModuleDeviceClass::generic,
        consumer_device,
        interface_name,
        static_cast<FixtureDevice*>(&device)
    );
}

Status exit(NativeModuleContext& context)
{
    return native_module_withdraw_device(context, consumer_device);
}
} // namespace

#if defined(OK_MODULE_FIXTURE_UNDECLARED)
OK_NATIVE_MODULE("ok-fixture-undeclared", "1", init, exit);
#else
OK_MODULE_REQUIRES("ok-fixture-provider");
OK_NATIVE_MODULE("ok-fixture-consumer", "1", init, exit);
#endif
