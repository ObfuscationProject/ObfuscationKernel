#pragma once

#include "../modules/fixture_interface.hpp"
#include "ok/arch/arch.hpp"
#include "ok/arch/code_publication.hpp"
#include "ok/core/kernel.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <span>

// Fixture module objects for this profile, built with the SDK module flags
// and embedded by tests/kernel/modules/fixtures.S (debug builds).
extern "C" const std::byte ok_module_fixture_provider_begin[], ok_module_fixture_provider_end[];
extern "C" const std::byte ok_module_fixture_consumer_begin[], ok_module_fixture_consumer_end[];
extern "C" const std::byte ok_module_fixture_undeclared_begin[], ok_module_fixture_undeclared_end[];
extern "C" void ok_platform_console_write_char(char) __attribute__((weak));

namespace ok::test
{

u32 module_fixture_kernel_mix(u32 value)
{
    return module_fixture::kernel_mix(value);
}

namespace module_loader_check
{
inline void emit(std::string_view text)
{
    if (ok_platform_console_write_char != nullptr)
    {
        for (const char c : text)
        {
            ok_platform_console_write_char(c);
        }
    }
}

inline void emit_number(usize value)
{
    std::array<char, 24> digits{};
    usize count = 0;
    do
    {
        digits[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count != 0)
    {
        const char digit = digits[--count];
        emit({&digit, 1});
    }
}

inline std::span<const std::byte> image(const std::byte* begin, const std::byte* end)
{
    return {begin, static_cast<usize>(end - begin)};
}

inline module_fixture::FixtureDevice* device(ModuleDeviceRef& reference)
{
    return static_cast<module_fixture::FixtureDevice*>(reference.object);
}

// Copies the image into scratch frames, finds the descriptor header (magic,
// ABI, size in the profile's byte order) and bumps its ABI field.
inline Status abi_refusal(Kernel& kernel, std::span<const std::byte> original)
{
    auto& frames = kernel.memory().frames();
    memory::ChargeAccount charges;
    const usize pages = (original.size() + frames.page_size() - 1) / frames.page_size();
    auto run = frames.allocate_contiguous(pages, charges);
    if (!run)
    {
        return run.status();
    }
    auto* copy = reinterpret_cast<std::byte*>(run.value().address);
    for (usize i = 0; i < original.size(); ++i)
    {
        copy[i] = original[i];
    }
    constexpr bool little = arch::ArchTraits<arch::configured_architecture()>::endianness == arch::Endianness::little;
    auto word = [&](usize at)
    {
        u32 value = 0;
        for (usize b = 0; b < 4; ++b)
        {
            value |= static_cast<u32>(std::to_integer<u8>(copy[at + (little ? b : 3 - b)])) << (8 * b);
        }
        return value;
    };
    usize patched = 0;
    for (usize at = 0; at + 12 <= original.size(); at += 4)
    {
        if (word(at) == native_module_magic && word(at + 4) == kernel_module_abi_version
            && word(at + 8) == sizeof(NativeModuleDescriptor))
        {
            copy[at + (little ? 4 : 7)] = static_cast<std::byte>(std::to_integer<u8>(copy[at + (little ? 4 : 7)]) ^ 1);
            ++patched;
        }
    }
    const auto refused = native_module_loader().load({copy, original.size()}).status().code();
    static_cast<void>(frames.release_contiguous(run.value(), pages, charges));
    if (patched != 1 || refused != StatusCode::unsupported)
    {
        return Status::fault("module built for another ABI generation was not refused");
    }
    return Status::success();
}
} // namespace module_loader_check

// Real module images, placed in kernel frames, relocated and executed on this
// guest CPU: the kernel calls their code through published devices and they
// call back into kernel exports and into each other. The marker is
// scope=hardware because the relocated instructions run; this is QEMU, not
// physical hardware.
// The load_module system call (src/core/kernel_syscalls.cpp) admits only an
// effective root caller (src/core/module_control.hpp): the actual table
// handler is dispatched with each credential set and the loader must not run
// for a refused caller.
inline Status check_module_control(Kernel& kernel, std::string_view file, std::span<const std::byte> image)
{
    auto& posix = kernel.posix();
    auto& loader = native_module_loader();
    const auto saved = posix.user_credentials();
    if (auto status = kernel.vfs().create_readonly_file(file, image, 0444u); !status)
    {
        return status;
    }
    const auto call = [&](user::Credentials credentials)
    {
        static_cast<void>(posix.set_credentials(credentials));
        syscall::Request request{};
        request.number = syscall::Number::load_module;
        request.args[0] = static_cast<u64>(reinterpret_cast<uptr>(file.data())); // a NUL-terminated literal
        return kernel.syscalls().dispatch(request);
    };
    const auto modules = loader.module_count();
    auto user = user::default_user_credentials();
    auto real_root = user; // real UID 0, effective UID 1000
    real_root.uid = user::root_uid;
    auto setuid_root = user; // real UID 1000, effective UID 0
    setuid_root.euid = user::root_uid;
    setuid_root.suid = user::root_uid;
    const auto refused_user = call(user);
    const auto refused_real_root = call(real_root);
    const bool refusals = refused_user.status.code() == StatusCode::permission
                          && refused_real_root.status.code() == StatusCode::permission
                          && loader.module_count() == modules;
    const auto admitted = call(setuid_root);
    static_cast<void>(posix.set_credentials(saved));
    static_cast<void>(kernel.vfs().unlink(file));
    if (!refusals)
    {
        return Status::fault("load_module admitted a caller without effective root");
    }
    if (!admitted.status)
    {
        return admitted.status;
    }
    if (loader.module_count() != modules + 1)
    {
        return Status::fault("load_module did not load for an effective root caller");
    }
    return loader.unload("ok-fixture-provider");
}

inline Status check_native_module_loader(Kernel& kernel)
{
    using namespace module_loader_check;
    namespace fixture = module_fixture;
    auto& loader = native_module_loader();
    if (!loader.bound())
    {
        return Status::not_initialized("native module loader is not bound to the frame allocator");
    }
    const auto provider_image = image(ok_module_fixture_provider_begin, ok_module_fixture_provider_end);
    const auto consumer_image = image(ok_module_fixture_consumer_begin, ok_module_fixture_consumer_end);
    const auto undeclared_image = image(ok_module_fixture_undeclared_begin, ok_module_fixture_undeclared_end);
    if (provider_image.size() < 64 || consumer_image.size() < 64 || undeclared_image.size() < 64)
    {
        return Status::not_found("module fixture images are not embedded");
    }
    const usize free_before = kernel.memory().frames().free_frames();
    const usize modules_before = loader.module_count();

    // The consumer requires the provider (OK_MODULE_REQUIRES): refused while
    // it is not loaded, before anything is allocated.
    if (auto orphan = loader.load(consumer_image); orphan || orphan.status().code() != StatusCode::not_found)
    {
        return Status::fault("module whose required module is not loaded was not refused");
    }
    // Without the provider nobody exports what it imports.
    if (auto unresolved = loader.load(undeclared_image);
        unresolved || unresolved.status().code() != StatusCode::not_found)
    {
        return Status::fault("module with an unresolved import was not refused");
    }
    if (kernel.memory().frames().free_frames() != free_before || loader.module_count() != modules_before)
    {
        return Status::fault("refused module load leaked frames or a table slot");
    }

    // Another ABI generation is refused from the descriptor, before relocation.
    if (auto status = abi_refusal(kernel, provider_image); !status)
    {
        return status;
    }
    if (kernel.memory().frames().free_frames() != free_before || loader.module_count() != modules_before)
    {
        return Status::fault("ABI refusal leaked frames or a table slot");
    }

    auto provider = loader.load(provider_image);
    if (!provider)
    {
        return provider.status();
    }
    // rv64 SMP: every other online hart fences the new code after the
    // publication IPI (ok/arch/code_publication.hpp); elsewhere nothing is pending.
    u32 code_pending = arch::published_code_pending();
    for (u32 spin = 0; code_pending != 0 && spin < 50'000'000u; ++spin)
    {
        arch::ArchOperations::spin_pause();
        code_pending = arch::published_code_pending();
    }
    // The same imports without the requirement: refused although the provider
    // is live, and nothing is left behind.
    const usize free_with_provider = kernel.memory().frames().free_frames();
    if (auto undeclared = loader.load(undeclared_image); undeclared || undeclared.status().code() != StatusCode::denied)
    {
        return Status::fault("module importing from a module it does not require was not refused");
    }
    auto provider_users = loader.info("ok-fixture-provider");
    if (kernel.memory().frames().free_frames() != free_with_provider || !provider_users
        || provider_users.value().users != 0)
    {
        return Status::fault("refused undeclared import leaked frames or a dependency");
    }
    auto consumer = loader.load(consumer_image);
    if (!consumer)
    {
        return consumer.status();
    }
    auto provider_info = loader.info("ok-fixture-provider");
    auto consumer_info = loader.info("ok-fixture-consumer");
    if (!provider_info || !consumer_info || provider_info.value().users != 1 || consumer_info.value().dependencies != 1
        || consumer_info.value().requirements != 1 || provider_info.value().exports != 3
        || provider_info.value().state != NativeModuleState::live)
    {
        return Status::fault("module dependency reference was not recorded");
    }
    if (!loader.resolve("module_fixture_provider_add"))
    {
        return Status::fault("module export is not resolvable");
    }
    // The provider reaches smp::spin_service, which header-inline lock code
    // shares, as the kernel's object (ok/core/kernel_state.hpp).
    auto shared = loader.resolve("module_fixture_provider_shared_state");
    if (!shared)
    {
        return shared.status();
    }
    using SharedState = const void* (*)();
    if (reinterpret_cast<SharedState>(shared.value())() != &smp::spin_service)
    {
        return Status::fault("module reached a private copy of kernel state");
    }
    if (loader.load(provider_image).status().code() != StatusCode::already_exists)
    {
        return Status::fault("duplicate module name was not refused");
    }

    auto first = loader.acquire_device(ModuleDeviceClass::generic, fixture::provider_device, fixture::interface_name);
    if (!first)
    {
        return first.status();
    }
    auto second = loader.acquire_device(ModuleDeviceClass::generic, fixture::consumer_device, fixture::interface_name);
    if (!second)
    {
        return second.status();
    }
    if (loader.acquire_device(ModuleDeviceClass::generic, fixture::provider_device, "other.interface").ok())
    {
        return Status::fault("device interface mismatch was not refused");
    }
    bool computed = true;
    for (u32 x = 0; x < 64; ++x)
    {
        computed = computed && device(first.value())->compute(x) == fixture::provider_expected(x);
        computed = computed && device(second.value())->compute(x) == fixture::consumer_expected(x);
    }
    if (!computed || device(first.value())->describe() != "provider" || device(second.value())->describe() != "consumer"
        || device(first.value())->constructed() != fixture::constructed_marker)
    {
        return Status::fault("relocated module code returned wrong results");
    }

    // Refusals: a dependent module, then referenced objects.
    const bool dependency_refused = loader.unload("ok-fixture-provider").code() == StatusCode::busy;
    const bool live_refused = loader.unload("ok-fixture-consumer").code() == StatusCode::busy;
    if (!dependency_refused || !live_refused)
    {
        return Status::fault("module unload was not refused while in use");
    }
    if (auto status = loader.release_device(second.value()); !status)
    {
        return status;
    }
    if (auto status = loader.unload("ok-fixture-consumer"); !status)
    {
        return status;
    }
    provider_info = loader.info("ok-fixture-provider");
    if (!provider_info || provider_info.value().users != 0)
    {
        return Status::fault("module dependency reference was not dropped at unload");
    }
    if (loader.unload("ok-fixture-provider").code() != StatusCode::busy)
    {
        return Status::fault("module unload was not refused while its device is referenced");
    }
    const auto relocations = provider_info.value().relocations + consumer_info.value().relocations;
    const auto stubs = provider_info.value().stubs + consumer_info.value().stubs;
    const auto imports = provider_info.value().imports + consumer_info.value().imports;
    const auto base = provider_info.value().base;
    if (auto status = loader.release_device(first.value()); !status)
    {
        return status;
    }
    if (auto status = loader.unload("ok-fixture-provider"); !status)
    {
        return status;
    }

    // A reload gets fresh statics: the constructor and init run again.
    auto again = loader.load(provider_image);
    if (!again)
    {
        return again.status();
    }
    auto third = loader.acquire_device(ModuleDeviceClass::generic, fixture::provider_device, fixture::interface_name);
    if (!third || device(third.value())->compute(9) != fixture::provider_expected(9)
        || device(third.value())->constructed() != fixture::constructed_marker)
    {
        return Status::fault("reloaded module did not execute correctly");
    }
    if (auto status = loader.release_device(third.value()); !status)
    {
        return status;
    }
    if (auto status = loader.unload("ok-fixture-provider"); !status)
    {
        return status;
    }

    // By VFS path: the image is read in chunks from a file and staged in frames.
    constexpr std::string_view file{"/tmp/ok-module-fixture.okmod"};
    if (auto status = kernel.vfs().create_readonly_file(file, provider_image, 0444u); !status)
    {
        return status;
    }
    if (auto elf = loader.file_is_elf(file); !elf || !elf.value())
    {
        return Status::fault("module file was not recognized as ELF");
    }
    auto from_file = loader.load_file(file);
    static_cast<void>(kernel.vfs().unlink(file));
    if (!from_file)
    {
        return from_file.status();
    }
    if (auto status = loader.unload("ok-fixture-provider"); !status)
    {
        return status;
    }
    if (auto status = check_module_control(kernel, file, provider_image); !status)
    {
        return status;
    }

    if (kernel.memory().frames().free_frames() != free_before || loader.module_count() != modules_before
        || loader.pages_in_use() != 0)
    {
        return Status::fault("module unload did not return every frame");
    }

    emit("OK_MODULE_LOADER scope=hardware arch=");
    emit(arch::to_string(kernel.arch().architecture()));
    emit(" modules=2 relocations=");
    emit_number(relocations);
    emit(" stubs=");
    emit_number(stubs);
    emit(" imports=");
    emit_number(imports);
    emit(" base=0x");
    {
        std::array<char, 16> hex{};
        usize count = 0;
        uptr value = base;
        do
        {
            hex[count++] = "0123456789abcdef"[value & 0xf];
            value >>= 4;
        } while (value != 0);
        while (count != 0)
        {
            const char digit = hex[--count];
            emit({&digit, 1});
        }
    }
    emit(" shared_state=pass");
    emit(" code_sync=");
    emit(code_pending == 0 ? "pass" : "pending");
    emit(" online_cpus=");
    emit_number(smp::cpu_count(smp::online_mask()));
    emit(
        " execute=pass dependency_refusal=pass live_refusal=pass unresolved_refusal=pass abi_refusal=pass "
        "requires_refusal=pass undeclared_refusal=pass unload=pass "
        "reload=pass file=pass credentials=pass "
        "frames=balanced\n"
    );
    return Status::success();
}

} // namespace ok::test
