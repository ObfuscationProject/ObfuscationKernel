#include "ok/audio/node.hpp"
#include "ok/audio/service.hpp"
#include "ok/core/module_loader.hpp"

namespace ok::audio
{
namespace
{
constinit Service output{};
constinit ModuleDeviceRef reference{};
} // namespace

Service& playback()
{
    return output;
}

Status attach_module_playback(std::string_view device)
{
    auto& loader = native_module_loader();
    auto acquired = loader.acquire_device(ModuleDeviceClass::audio, device, playback_interface);
    if (!acquired)
    {
        return acquired.status();
    }
    auto status = attach_playback(*static_cast<PlaybackDevice*>(acquired.value().object), device);
    if (!status)
    {
        if (auto released = loader.release_device(acquired.value()); !released)
        {
            return released;
        }
        return status;
    }
    reference = acquired.value();
    return {};
}
} // namespace ok::audio
