// Actual native retirement/identity code with hosted backend ownership controls.
#define OK_SHUTDOWN_RUNTIME_MODEL 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_ENABLE_TEST_POINTS 1
#include "../../src/fs/mapped_file.hpp"
#include "native_clock_model.hpp"
#include "ok/fs/page_cache.hpp"

#include <chrono>
#include <future>
#include <mutex>
#include <string_view>

namespace ok::user::native
{
struct SyscallOriginTestAccess
{
    static void inject_borrow(SyscallOrigins& table, const sched::ThreadControlBlock& thread)
    {
        table.records_[thread.entry_stack.slot].linux_udp_borrows = 1;
    }
};
} // namespace ok::user::native

namespace
{
// The provider can reject a mapped write after admission.
class FullNode final : public fs::Node
{
public:
    usize references{1};
    usize lost{};
    usize size{100};
    usize fail_after{};
    bool unsupported{};
    fs::FilePageCache cache{};

    std::string_view name() const override
    {
        return "full\n\"file";
    }

    fs::Metadata metadata() const override
    {
        fs::Metadata data{};
        data.size = size;
        return data;
    }

    Result<fs::FileBuffer> read(usize offset, usize count) const override
    {
        fs::FileBuffer buffer{};
        buffer.size = count < size - offset ? count : size - offset;
        return buffer;
    }

    Status write(usize, std::span<const std::byte>) override
    {
        if (fail_after && !--fail_after)
        {
            return Status::io_error("model metadata failure");
        }
        return unsupported ? Status::unsupported("model unsupported write") : Status::no_space("model volume is full");
    }

    Status sync() override
    {
        return fs::mapped::flush(this, fs::mapped::Flush::sync, this);
    }

    Status retain() override
    {
        ++references;
        return {};
    }

    Status release() override
    {
        CHECK(references--);
        return {};
    }

    const void* filesystem_identity() const override
    {
        return this;
    }

    fs::FilePageCache* page_cache() override
    {
        return &cache;
    }

    fs::Node* lookup(std::string_view) override
    {
        return nullptr;
    }

    Status create(std::string_view, fs::NodeType) override
    {
        return Status::unsupported();
    }

    Status chmod(u32) override
    {
        return Status::unsupported();
    }

    Status chown(u32, u32) override
    {
        return Status::unsupported();
    }
};

FullNode full_node;
constexpr fs::mapped::Provider full_provider{
    [](const fs::Node& node) { return static_cast<const FullNode&>(node).references == 1; },
    [](fs::Node& node) -> Result<u32> { return ++static_cast<FullNode&>(node).lost + 6; },
    [](fs::Node&, usize, usize) { return Status{}; }
};

void setup(Kernel& kernel)
{
    CHECK(kernel.boot({}));
    CHECK(native::activate_pool());
    CHECK(native::shared_files.bind(native::page_pool));
    CHECK(kernel.scheduler().set_shared_memory_files(native::shared_files));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    auto made = kernel.scheduler().create_init_process(
        kernel.arch().make_user_context({hw::user_begin, hw::user_begin + 4096})
    );
    CHECK(made && made.value() == 1);
    auto& process = *kernel.scheduler().find(1);
    process.set_credentials(user::root_credentials());
    process.resources().native_space = {0x100000, 0, 1};
    CHECK(native::allocate(process.resources().native_pages, hw::user_begin, hw::page_read | hw::page_execute));
    auto& thread = process.leader();
    CHECK(native::prepare_native_thread(thread));
    thread.native_active = true;
    CHECK(native::private_signal_process(kernel, 1));
    CHECK(native::private_signal_queue(thread));
    CHECK(kernel.scheduler().set_runnable(1));
    CHECK(kernel.scheduler().activate_thread(1, thread.tid));
    CHECK(kernel.posix().activate(1));
    native::runtime_kernel = &kernel;
    native::started = true;
    native::original_shutdown_owner = {&native::original_shutdown_owner, 1, 1, thread.tid};
    mock::shutdown_backend_owners = 1;
}

void authority(Kernel& kernel)
{
    const auto owner = native::shutdown_owner(kernel);
    CHECK(owner);
    CHECK(native::shutdown_caller(kernel));
    CHECK(native::shutdown_preflight(kernel, owner.value()));
    auto stale = owner.value();
    ++stale.incarnation;
    CHECK(!native::shutdown_preflight(kernel, stale));
    auto* process = kernel.scheduler().find(1);
    for (unsigned index = 0; index < 7; ++index)
    {
        auto ids = user::root_credentials();
        if (index == 0)
        {
            ids.uid = 1;
        }
        if (index == 1)
        {
            ids.euid = 1;
        }
        if (index == 2)
        {
            ids.suid = 1;
        }
        if (index == 3)
        {
            ids.gid = 1;
        }
        if (index == 4)
        {
            ids.egid = 1;
        }
        if (index == 5)
        {
            ids.sgid = 1;
        }
        if (index == 6)
        {
            ids.kernel_space = true;
        }
        process->set_credentials(ids);
        CHECK(!native::shutdown_caller(kernel));
        CHECK(!native::shutdown_preflight(kernel, owner.value()));
    }
    process->set_credentials(user::root_credentials());
    process->set_parent(9);
    CHECK(!native::shutdown_caller(kernel));
    process->set_parent(0);
    process->resources().personality = sched::UserPersonality::linux;
    CHECK(!native::shutdown_caller(kernel));
    process->resources().personality = sched::UserPersonality::native;
    auto child = kernel.scheduler().create_user_process("live-service", process->leader().context);
    CHECK(child);
    kernel.scheduler().find(child.value())->set_parent(1);
    CHECK(process->add_child(child.value()));
    CHECK(kernel.scheduler().shutdown_console_status());
    const auto console = kernel.scheduler().claim_console(child.value());
    CHECK(console);
    kernel.scheduler().console_input('s');
    CHECK(kernel.scheduler().shutdown_console_status().code() == StatusCode::busy);
    CHECK(native::shutdown_preflight(kernel, owner.value()));
    CHECK(!native::shutdown_check_commit(kernel, owner.value()));
    CHECK(kernel.scheduler().exit_process(child.value(), 0));
    CHECK(kernel.scheduler().shutdown_console_status());
    CHECK(!native::shutdown_check_commit(kernel, owner.value()));
    CHECK(kernel.scheduler().wait_process(1, child.value()));
    CHECK(kernel.scheduler().find(1)->children().empty());
    CHECK(native::shutdown_check_commit(kernel, owner.value()));
    process = kernel.scheduler().find(1);
    auto peer = kernel.scheduler().create_thread(1, process->leader().context);
    CHECK(peer);
    CHECK(!native::shutdown_caller(kernel));
    CHECK(!native::shutdown_check_commit(kernel, owner.value()));
    CHECK(kernel.scheduler().exit_thread(1, peer.value(), 0));
    CHECK(native::shutdown_caller(kernel));
    native::runtime_step_active[0] = true;
    CHECK(!native::shutdown_outer_boundary(kernel));
    CHECK(!native::shutdown_close_admission(kernel));
    native::runtime_step_active[0] = false;
    CHECK(native::shutdown_outer_boundary(kernel));
    mock::shutdown_backend_executing = true;
    CHECK(!native::shutdown_outer_boundary(kernel));
    mock::shutdown_backend_executing = false;
    const auto before = native::shutdown_report(kernel);
    const auto after = native::shutdown_report(kernel);
    CHECK(before.origin_records == after.origin_records && before.pool_pages == after.pool_pages);
    CHECK(before.leased_entries == 1 && before.backend_spaces == 1 && before.address_spaces == 1);
    CHECK(before.origin_records && before.vfs_records && before.signal_owners);
}

void retire(Kernel& kernel, std::string_view mode)
{
    if (mode == "shared")
    {
        CHECK(kernel.posix().activate(0));
        const auto objects = native::page_pool.object_count();
        auto fd = kernel.posix().memfd_create("boot-shared-owner", posix::mfd_ALLOW_SEALING);
        CHECK(fd);
        CHECK(native::page_pool.object_count() == objects + 1);
        CHECK(kernel.posix().ftruncate(fd.value(), 4096));
        CHECK(native::page_pool.object_count() == objects + 2);
        const std::byte byte{42};
        CHECK(kernel.posix().pwrite(fd.value(), {&byte, 1}, 0));
        CHECK(kernel.posix().activate(1));
    }
    const bool mapped = mode.starts_with("mapped");
    const bool mixed = mode == "mapped-mixed" || mode == "mapped-unsupported-mixed";
    const usize pages = mixed ? 2 : 1;
    if (mapped)
    {
        fs::mapped::provider = &full_provider;
        mock::spaces_enabled = true;
        auto& resources = kernel.scheduler().find(1)->resources();
        full_node.unsupported = mode.starts_with("mapped-unsupported");
        full_node.size += (pages - 1) * hw::page_size;
        const auto address = native::
            native_mmap(resources, 0, pages * hw::page_size, 3, posix::map_SHARED, 3, 0, &full_node, 0, {}, true);
        CHECK(address && full_node.references == 2);
        const auto index = native::record_at(resources.native_pages, address.value());
        for (usize i = 0; i < pages; ++i)
        {
            native::disk::mark_alias(resources.native_pages[index + i].shm_slot);
        }
        // The descriptor goes first, the mapping holds the file.
        CHECK(full_node.release());
    }
    CHECK(native::shutdown_close_admission(kernel));
    const auto entries = mock::entries;
    CHECK(!native::step(kernel) && mock::entries == entries);
    CHECK(!native::start(kernel, {}));
    CHECK(!native::shutdown_caller(kernel));
    if (mode == "borrow")
    {
        native::SyscallOriginTestAccess::inject_borrow(native::syscall_origins, kernel.scheduler().find(1)->leader());
        CHECK(native::shutdown_report(kernel).origin_borrows == 1);
    }
    if (mode == "table-failure")
    {
        mock::fail_destroy_root = kernel.scheduler().find(1)->resources().native_space.root;
    }
    if (mode == "orphan")
    {
        ++mock::shutdown_backend_owners;
    }
    const auto status = native::shutdown_retire(kernel);
    if (mode == "borrow" || mode == "table-failure" || mode == "orphan")
    {
        CHECK(!status && !native::runtime_status());
        const auto report = native::shutdown_report(kernel);
        CHECK(!report.failure && report.retirement_started && !report.retirement_completed);
        CHECK(!native::shutdown_retire(kernel));
        CHECK(!native::shutdown_verify_drained(kernel));
        if (mode == "borrow")
        {
            CHECK(report.leased_entries == 1 && report.address_spaces == 1);
        }
        if (mode == "orphan")
        {
            CHECK(report.backend_spaces == 1 && !report.address_spaces && !report.leased_entries);
        }
        if (mode == "table-failure")
        {
            CHECK(report.quarantined_spaces && report.pool_pages);
        }
        return;
    }
    CHECK(status);
    const auto report = native::shutdown_report(kernel);
    CHECK(report.retirement_completed && !report.native_threads && !report.address_spaces && !report.backend_spaces);
    CHECK(!report.origin_records && !report.vfs_records && !report.signal_owners && !report.leased_entries);
    CHECK(kernel.scheduler().find(1)->state() == sched::ProcessState::zombie);
    if (mode == "shared")
    {
        // The boot descriptor retains the file table and frame index beside its data page.
        CHECK(report.shared_files == 1 && report.user_pages == 1 && native::page_pool.object_count() == 2);
        CHECK(report.pool_pages == 3 && !report.shared_frames && !report.shared_aliases && !report.shared_reservations);
        CHECK(report.failure);
    }
    CHECK(kernel.scheduler().drain_all_resources());
    CHECK(!native::shutdown_data_lost());
    if (mapped)
    {
        CHECK(report.user_pages == pages && full_node.references == 1 && !full_node.lost);
    }
    if (mixed)
    {
        // A failure on the second page must hold the action.
        full_node.fail_after = 2;
        CHECK(native::shutdown_verify_drained(kernel).code() == StatusCode::io_error);
        CHECK(native::runtime_status().code() == StatusCode::io_error);
        CHECK(!native::shutdown_data_lost() && !full_node.lost && full_node.references == 1);
        CHECK(native::shutdown_report(kernel).user_pages == pages);
        return;
    }
    if (mode == "mapped-leak")
    {
        // Giving up file pages must not hide a frame nobody accounts for.
        CHECK(native::page_pool.allocate_frame());
        CHECK(native::shutdown_verify_drained(kernel).code() == StatusCode::busy);
        CHECK(full_node.lost == 1 && !native::runtime_status());
        return;
    }
    CHECK(native::shutdown_verify_drained(kernel));
    CHECK(native::shutdown_data_lost() == mapped && full_node.lost == usize(mapped));
    CHECK(full_node.references == usize(!mapped));
    CHECK(!native::shutdown_retire(kernel));
    CHECK(native::shutdown_verify_drained(kernel));
}
} // namespace

int main(int argc, char** argv)
{
    CHECK(argc == 2);
    static Kernel kernel;
    setup(kernel);
    {
        const auto fault = Status::fault("network guard");
        {
            native::NetworkFailure guard;
            guard.status = fault;
            CHECK(native::runtime_failure.snapshot());
        }
        CHECK(native::runtime_failure.code() == fault.code());
        native::runtime_failure = Status{};
        {
            // A healthy step asks without the lock another CPU may hold.
            std::unique_lock held(native::runtime_status_lock);
            auto asked = std::async(
                std::launch::async,
                []
                {
                    const smp::ScopedHostedCpu peer{1};
                    return native::runtime_failure.ok() && native::runtime_failure.snapshot();
                }
            );
            const bool waited = asked.wait_for(std::chrono::seconds(5)) != std::future_status::ready;
            held.unlock();
            CHECK(asked.get() && !waited);
        }
        std::thread writer(
            [&]
            {
                const smp::ScopedHostedCpu peer{1};
                for (usize i = 0; i < 10000; ++i)
                {
                    native::runtime_failure = i % 2 ? fault : Status::busy("peer");
                }
            }
        );
        for (usize i = 0; i < 10000; ++i)
        {
            const auto value = native::runtime_failure.snapshot();
            CHECK(
                value || (value.code() == StatusCode::fault && value.message() == fault.message())
                || (value.code() == StatusCode::busy && value.message() == "peer")
            );
        }
        writer.join();
        CHECK(!native::shutdown_caller(kernel));
        native::runtime_failure = Status{};
    }
    authority(kernel);
    retire(kernel, argv[1]);
    std::printf("NATIVE_SHUTDOWN_RUNTIME_PASS mode=%s hosted=1 backend_mock=1 guest=0 isolation=0\n", argv[1]);
}
