// Fixture module "ok-fixture-consumer": imports the provider's exports (a C
// and a C++ linkage name), so loading it takes a dependency reference on the
// provider; publishes a device whose code calls into the provider.

#include "fixture_interface.hpp"

#include <ok/core/module_abi.hpp>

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

Status init(NativeModuleContext &context)
{
    native_module_log(context, "init consumer");
    return native_module_publish_device(context, ModuleDeviceClass::generic, consumer_device, interface_name,
                                        static_cast<FixtureDevice *>(&device));
}

Status exit(NativeModuleContext &context)
{
    return native_module_withdraw_device(context, consumer_device);
}
} // namespace

OK_NATIVE_MODULE("ok-fixture-consumer", "1", init, exit);
