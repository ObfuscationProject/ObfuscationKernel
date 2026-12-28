#include "hosted_extension.hpp"
#include "ok/arch/execution.hpp"
#include "ok/core/kernel.hpp"
#include "ok/user/native_shared_files.hpp"
#include "ok/user/runtime.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace ok;
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

// The rescue shell copies and moves whole files, not only their first page.
void shell_files(Kernel& kernel)
{
    constexpr usize pages = 256;
    alignas(4096) static std::array<std::byte, pages * 4096> backing{};
    static memory::FrameAllocator frames;
    static memory::FrameMetadataStorage<2048> metadata;
    static user::native::NativePagePool pool;
    static user::native::SharedMemoryFiles store;
    const memory::MemoryRegion region{
        reinterpret_cast<uptr>(backing.data()),
        backing.size(),
        memory::RegionType::usable
    };
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes));
    CHECK(pool.activate(frames, user::native::NativePagePool::Source::linker_reserved, pages / 2) && store.bind(pool));
    auto& vfs = kernel.vfs();
    CHECK(vfs.mount_shm(store.storage()));
    CHECK(kernel.posix().set_identity(0, 0));
    static std::array<std::byte, 3 * 4096 + 5> data{};
    for (usize i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<std::byte>(i * 7 + i / 4096);
    }
    CHECK(vfs.create("/tmp/long", fs::NodeType::regular) && vfs.write_file("/tmp/long", data));
    const auto same = [&](std::string_view path)
    {
        const auto file = kernel.posix().open(path, posix::o_RDONLY);
        CHECK(file && kernel.posix().fstat(file.value()).value().size == data.size());
        static std::array<std::byte, data.size()> read{};
        usize done{};
        while (done < read.size())
        {
            const auto count = kernel.posix().read(file.value(), std::span{read}.subspan(done));
            CHECK(count && count.value());
            done += count.value();
        }
        CHECK(kernel.posix().close(file.value()));
        return !std::memcmp(read.data(), data.data(), data.size());
    };
    auto& shell = kernel.debug_shell();
    static_cast<void>(shell.execute("cp /tmp/long /tmp/copy"));
    CHECK(same("/tmp/long") && same("/tmp/copy"));
    static_cast<void>(shell.execute("cp /tmp/long /tmp/long"));
    CHECK(same("/tmp/long"));
    static_cast<void>(shell.execute("mv /tmp/long /tmp/moved"));
    CHECK(!vfs.stat("/tmp/long") && same("/tmp/moved"));
    static_cast<void>(shell.execute("mv /tmp/moved /dev/shm/other"));
    CHECK(!vfs.stat("/tmp/moved") && same("/dev/shm/other"));
    CHECK(vfs.unlink("/dev/shm/other") && vfs.unlink("/tmp/copy") && !pool.user_count());
}

class ServiceExtension final : public HostedExtension
{
public:
    unsigned calls{};

    Status observe(Kernel& kernel)
    {
        CHECK(kernel.posix().getpid() == 0);
        ++calls;
        return kernel.posix().set_identity(1000, 1000);
    }

    Status start(Kernel& kernel) override
    {
        return observe(kernel);
    }

    Status refresh(Kernel& kernel, bool) override
    {
        return observe(kernel);
    }

    Status surface_action(Kernel& kernel, gui::SurfaceId, ExtensionSurfaceAction) override
    {
        return observe(kernel);
    }

    Result<bool> key(Kernel& kernel, int) override
    {
        CHECK(observe(kernel));
        return true;
    }

    Result<bool> pointer_click(Kernel& kernel, i32, i32) override
    {
        CHECK(observe(kernel));
        return true;
    }
};

int main()
{
    arch::execution::AddressSpace stub_space{.root = 0x1234, .slot = 7, .generation = 9};
    auto stub_frame = arch::execution::initial_frame(0x400000, 0x800000);
    const arch::execution::KernelEntryStackView stub_stack;
    CHECK(!arch::execution::supported());
    CHECK(arch::execution::enter(stub_space, stub_frame).status().code() == StatusCode::unsupported);
    CHECK(arch::execution::enter_owned(stub_space, stub_frame, stub_stack).status().code() == StatusCode::unsupported);
    CHECK(stub_space.root == 0x1234 && stub_space.slot == 7 && stub_space.generation == 9);
    CHECK(stub_frame.pc == 0x400000 && stub_frame.sp == 0x800000 && !stub_stack.valid());
    static Kernel kernel;
    static ServiceExtension extension;
    CHECK(kernel.boot({.extension = &extension}));
    auto result = kernel.scheduler().create_background_process(
        "identity-sentinel",
        kernel.arch().make_kernel_context(0x1000, 0x8000)
    );
    CHECK(result);
    const auto pid = result.value();
    const auto identity = kernel.scheduler().find(pid)->credentials();
    auto select = [&] { CHECK(kernel.posix().activate(pid)); };
    auto preserved = [&]
    {
        CHECK(kernel.posix().getpid() == 0);
        const auto* process = kernel.scheduler().find(pid);
        CHECK(
            process && process->credentials().kernel_space == identity.kernel_space
            && process->credentials().euid == identity.euid && process->credentials().egid == identity.egid
        );
    };

    select();
    CHECK(kernel.start_extension());
    preserved();
    select();
    CHECK(kernel.handle_gui_key('x'));
    preserved();
    select();
    CHECK(kernel.handle_gui_mouse_position(2, 2, true));
    preserved();
    CHECK(extension.calls == 3);

    auto& compositor = kernel.gui().compositor();
    auto surface = compositor.create_surface({100, 100, 240, 160}, "extension-window");
    CHECK(surface);
    CHECK(compositor.maximize_surface(surface.value()));
    select();
    CHECK(kernel.handle_gui_mouse(0, 0, false));
    preserved();
    CHECK(extension.calls == 4);

    select();
    CHECK(kernel.handle_gui_scroll(1));
    preserved();
    select();
    CHECK(kernel.tick());
    preserved();
    select();
    CHECK(!user::native::step(kernel));
    preserved();
    select();
    CHECK(kernel.scheduler().block_current(sched::ThreadWaitReason::child, 77));
    CHECK(!user::native::step(kernel));
    preserved();
    const auto* blocked = kernel.scheduler().find(pid);
    CHECK(
        blocked->state() == sched::ProcessState::blocked
        && blocked->leader().wait_reason == sched::ThreadWaitReason::child && blocked->leader().wait_key == 77
    );
    shell_files(kernel);
    static fs::VirtualFileSystem selected_root;
    CHECK(selected_root.create("/selected", fs::NodeType::regular));
    CHECK(kernel.posix().set_identity(0, 0) && kernel.posix().chdir("/"));
    auto covered = kernel.posix().open("/", posix::o_RDONLY | posix::o_DIRECTORY);
    CHECK(covered && kernel.vfs().mount("/", *selected_root.lookup("/")));
    CHECK(kernel.posix().current_directory().status().code() == StatusCode::not_found);
    CHECK(kernel.posix().chdir("/"));
    auto pwd = kernel.debug_shell().execute("pwd");
    CHECK(pwd && pwd.value() == "/\n");
    auto selected = kernel.posix().open("selected", posix::o_RDONLY);
    CHECK(selected && kernel.posix().close(selected.value()));
    CHECK(kernel.posix().openat(covered.value(), "selected", posix::o_RDONLY).status().code() == StatusCode::not_found);
    CHECK(kernel.posix().close(covered.value()));
    std::puts("PASS kernel services: GUI callbacks, window events, tick, native step identity and selected-root cwd");
}
