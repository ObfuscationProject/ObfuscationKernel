// SDK consumer syntax only. The hosted compiler still has its own word size.
#include "ok/arch/pci_config.hpp"
#include "ok/audio/device.hpp"
#include "ok/core/module_abi.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/uapi/audio.h"

using namespace ok;
using namespace ok::audio;
static_assert(static_cast<u8>(ModuleDeviceClass::audio) == 6);
static_assert(playback_interface == "ok.audio.playback.v1");
static_assert(Position{}.flags == 0 && position_uncertain == 1 && position_underrun == 2);
static_assert(Outcome::underrun != Outcome::missed_refill);
static_assert(
    sizeof(Format) == 20 && sizeof(Token) == 16 && sizeof(Completion) == 24 && offsetof(Position, flags) == 32
);
static_assert(
    playback_format
    == Format{OK_AUDIO_S16LE, OK_AUDIO_RATE, OK_AUDIO_CHANNELS, OK_AUDIO_PERIOD_FRAMES, OK_AUDIO_PERIODS}
);
static_assert(sizeof(ok_audio_info) == 104 && sizeof(ok_audio_status) == 104);
static_assert(
    arch::ArchOperations{}.endianness() == (OK_AUDIO_BIG_ENDIAN ? arch::Endianness::big : arch::Endianness::little)
);

Status publish_playback(NativeModuleContext& context, PlaybackDevice& device)
{
    return native_module_publish_device(context, ModuleDeviceClass::audio, "virtio-snd0", playback_interface, &device);
}

// Check the driver-facing declarations with the native module definitions.
Status playback_imports(
    NativeModuleContext& context,
    ModuleShutdown shutdown,
    interrupt::DeviceIrq<interrupt::DeviceWait::audio>& binding,
    interrupt::PlatformLine line,
    arch::PciFunction function
)
{
    if (auto status = native_module_register_shutdown(context, shutdown); !status)
    {
        return status;
    }
    const auto command = arch::pci_config_read(function, 4);
    arch::pci_config_update(function, 4, 0, 1U << 10);
    arch::pci_config_write(function, 4, command & 0xffff);
    if (auto status = interrupt::bind_device_irq(binding, line.line, line.trigger); !status)
    {
        return status;
    }
    return interrupt::unbind_device_irq(binding);
}
