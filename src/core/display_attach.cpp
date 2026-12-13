// Attaching the display and input devices distribution driver modules publish
// to seat0 (docs/modules/display-input.md). The kernel holds the counted
// module reference for as long as the device is attached, so the loader
// refuses to unload its module.

#include "ok/core/module_loader.hpp"
#include "ok/display/seat.hpp"

namespace ok::display
{
namespace
{
constinit std::array<ModuleDeviceRef, max_scanouts> scanout_references{};
constinit std::array<ModuleDeviceRef, max_inputs> input_references{};

template <typename Interface, usize Count, typename Add>
Result<u32> attach(ModuleDeviceClass device_class, std::string_view device, std::string_view interface,
                   std::array<ModuleDeviceRef, Count> &references, Add &&add)
{
    auto &loader = native_module_loader();
    auto reference = loader.acquire_device(device_class, device, interface);
    if (!reference) return reference.status();
    auto added = add(*static_cast<Interface *>(reference.value().object), device);
    if (!added || added.value() >= Count)
    {
        static_cast<void>(loader.release_device(reference.value()));
        return added ? Result<u32>(Status::overflow("device slot outside the reference table")) : added;
    }
    references[added.value()] = reference.value();
    return added;
}
} // namespace

Result<u32> attach_module_scanout(std::string_view device)
{
    return attach<ScanoutDevice>(ModuleDeviceClass::display, device, scanout_interface, scanout_references,
                                 [](ScanoutDevice &object, std::string_view name) {
                                     return seat().add_scanout(object, name);
                                 });
}

Result<u32> attach_module_input(std::string_view device)
{
    return attach<InputDevice>(ModuleDeviceClass::input, device, input_interface, input_references,
                               [](InputDevice &object, std::string_view name) {
                                   return seat().add_input(object, name);
                               });
}

} // namespace ok::display
