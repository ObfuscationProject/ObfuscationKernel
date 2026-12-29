#pragma once

namespace
{
using ModelPage = std::array<u8, hw::page_size>;

// A no-op mprotect can be elided by update_tables. A software AF fault
// must still recognize the clear in the old leaf.
static_assert(
    []
    {
        hw::PageMapping page{hw::user_begin, hw::page_size, hw::page_read};
        page.aged = true;
        native::settle_access(page, hw::page_read, true);
        if (!page.aged)
        {
            return false;
        }
        native::settle_access(page, hw::page_read | hw::page_write, true);
        return !page.aged && !page.sampled_access;
    }()
);

void codec_checks()
{
    native::PageBlock codec;
    ModelPage input{}, output{}, block{};
    test::Sequence random{329123};
    // Every possible prefix length, including the extension-byte boundaries.
    for (usize n = 0; n <= input.size(); ++n)
    {
        if (n)
        {
            input[n - 1] = static_cast<u8>(random.next());
        }
        const auto length = codec.encode(input, block);
        if (length)
        {
            CHECK(native::PageBlock::decode({block.data(), length}, output) && input == output);
            CHECK(!native::PageBlock::decode({block.data(), length - 1}, output));
            CHECK(!codec.encode(input, {block.data(), length - 1}));
        }
        else
        {
            CHECK(n > 4000);
        }
    }
    CHECK(!codec.encode(input, block));
    for (usize period = 1; period <= 256; ++period)
    {
        for (usize i = 0; i < input.size(); ++i)
        {
            input[i] = static_cast<u8>(i % period);
        }
        const auto length = codec.encode(input, block);
        CHECK(length && native::PageBlock::decode({block.data(), length}, output) && input == output);
    }
    for (usize n = 0; n < 4096; ++n)
    {
        block[n] = static_cast<u8>(random.next());
        static_cast<void>(native::PageBlock::decode({block.data(), n}, output));
    }
    block.fill(255);
    CHECK(!native::PageBlock::decode(block, output));
    block.fill(0);
    CHECK(!native::PageBlock::decode(block, output));
}

void policy_checks()
{
    auto marks = memory::Watermarks::for_frames(16384);
    CHECK(marks.needed(127, false) && !marks.needed(128, false));
    CHECK(marks.needed(255, true) && !marks.needed(256, true));
    memory::Victim victim{};
    victim.consider(1, 999, 1000, {}, false);
    victim.consider(2, 999, 1000, {-1000}, false);
    CHECK(!victim.pid);
    victim.consider(3, 999, 1000, {}, true);
    victim.consider(4, 20, 1000, {}, false);
    CHECK(victim.pid == 4);
    victim.consider(5, 500, 1000, {}, false);
    victim.consider(6, 200, 1000, {301}, false);
    CHECK(victim.pid == 6 && victim.score == 501);
    victim.consider(7, 200, 1000, {301}, false);
    CHECK(victim.pid == 7);
    memory::MemoryStalls stalls;
    stalls.transition(100000000, true);
    stalls.transition(200000000, true);
    stalls.transition(900000000, false);
    stalls.transition(1100000000, false);
    const auto current = stalls.sample(1100000000);
    CHECK(current.microseconds == 1000000 && current.percent_hundredths[0] == 1000);
    const auto later = stalls.sample(13000000000);
    CHECK(!later.percent_hundredths[0] && later.percent_hundredths[1] == 166);
    CHECK(!stalls.sample(400000000000).percent_hundredths[2]);
}

// These fixtures own all the user charges after the simulated child exits.
void check_charges(sched::ProcessResources& r)
{
    auto& pool = native::page_pool;
    auto& stats = pool.backing()->counters;
    usize users = stats.bins.load(), promised = 0, packed = 0, zero = 0;
    for (const auto& page : r.native_pages)
    {
        if (!page.deferred)
        {
            CHECK(pool.reference_count(page.physical_address) == 1);
            const auto pins = pool.pin_count(*r.native_pages.frame(page));
            CHECK(pins && !pins.value());
        }
        users += !page.deferred;
        promised += page.deferred && !page.packed();
        packed += page.packed() && page.block_id;
        zero += page.packed() && !page.block_id;
    }
    const auto validation = native::validate_page_owners(r.native_pages);
    if (!validation)
    {
        std::fprintf(stderr, "bad owner %.*s\n", int(validation.message().size()), validation.message().data());
        std::abort();
    }
    if (!native::runtime_failure || pool.user_count() != users || pool.reserved_count() != promised
        || stats.packed != packed || stats.zero != zero || mock::live_spaces() != 1)
    {
        std::fprintf(
            stderr,
            "users %zu/%zu promises %zu/%zu packed %u/%zu zero %u/%zu spaces %zu error %.*s\n",
            pool.user_count(),
            users,
            pool.reserved_count(),
            promised,
            stats.packed.load(),
            packed,
            stats.zero.load(),
            zero,
            mock::live_spaces(),
            int(native::runtime_failure.message().size()),
            native::runtime_failure.message().data()
        );
        std::abort();
    }
}

void packed_lifetime()
{
    Fixture f;
    auto& r = f.resources;
    auto& pool = native::page_pool;
    auto& stats = pool.backing()->counters;
    const usize step = hw::page_size;
    const auto base = f.map(4 * step).value();
    const auto first = native::record_at(r.native_pages, base);
    const auto frame = *r.native_pages.frame(first);
    auto age = [&](usize i)
    {
        const sched::AddressSpaceGate::Hold guard(r.mm);
        return native::age_page(r, first + i);
    };
    auto touch = [&](sched::ProcessResources& owner, uptr at)
    {
        return native::resolve_user_fault(
            owner,
            {hw::TrapKind::page_fault, 0, 0, at},
            owner.mm.translation_sequence.load()
        );
    };
    CHECK(pool.pin(frame) && !age(0) && pool.unpin(frame));
    CHECK(native::native_mlock(r, base + 17, 3, true) && !age(0) && !r.native_pages[first].sampled_access);
    CHECK(!native::native_madvise(r, base, step, 4));
    CHECK(native::native_mlock(r, base, step, false));
    mock::fail_update = true;
    CHECK(!age(0) && mock::page(r.native_space, base));
    mock::fail_update = false;
    mock::pin_on_update = frame;
    CHECK(!age(0) && mock::page(r.native_space, base) && !r.native_pages[first].packed());
    CHECK(pool.unpin(frame));
    native::FutexWait waiter{};
    waiter.key.address = base + 16;
    native::futex_buckets.link_tail(4, waiter);
    CHECK(!age(0) && !age(0) && mock::page(r.native_space, base));
    native::futex_buckets.unlink(4, waiter);
    CHECK(!age(0) && touch(r, base) && !r.native_pages[first].sampled_access);
    CHECK(!age(0) && mock::page(r.native_space, base));
    for (usize i = 0; i < 4; ++i)
    {
        auto* data = reinterpret_cast<u8*>(r.native_pages[first + i].physical_address);
        data[300] = static_cast<u8>(i + 37);
        CHECK(!age(i) && age(i) && r.native_pages[first + i].packed());
    }
    CHECK(stats.bins == 1 && stats.packed == 4 && pool.user_count() == 3 && !pool.reserved_count());
    const usize available = native::headroom();
    CHECK(available && pool.reserve_user(available));
    CHECK(touch(r, base) && r.native_pages[first].packed() && r.unfunded == base && stats.urgent);
    CHECK(pool.cancel_user(available));
    stats.urgent = false;
    const auto id = r.native_pages[first].block_id;
    CHECK(!pool.pin(frame));
    auto* data = reinterpret_cast<u8*>(frame.address);
    data[12] ^= 1;
    CHECK(!touch(r, base) && r.native_pages[first].packed() && pool.user_count() == 3);
    data[12] ^= 1;
    mock::fail_update = true;
    CHECK(!touch(r, base) && r.native_pages[first].block_id == id && pool.user_count() == 3);
    mock::fail_update = false;
    sched::ProcessResources child;
    fork_resources(r, child);
    CHECK(touch(child, base));
    auto* copy = reinterpret_cast<u8*>(mock::page(child.native_space, base)->physical_address);
    CHECK(copy[300] == 37);
    copy[300] = 77;
    CHECK(native::native_mprotect(r, base, step, 0) && !touch(r, base));
    CHECK(native::native_mprotect(r, base, step, 1) && touch(r, base));
    CHECK(reinterpret_cast<u8*>(mock::page(r.native_space, base)->physical_address)[300] == 37);
    CHECK(mock::page(r.native_space, base)->flags == 1 && copy[300] == 77);
    native::release(child.native_space, child.native_pages);
    CHECK(stats.packed == 3 && !native::packed_pages.retain(pool, id));
    CHECK(native::native_madvise(r, base + step, step, 4) && touch(r, base + step));
    CHECK(!reinterpret_cast<u8*>(mock::page(r.native_space, base + step)->physical_address)[300]);
    CHECK(!age(1) && !age(1) && age(1) && stats.zero == 1);
    CHECK(native::native_munmap(r, base + step, step) && !stats.zero);
    CHECK(f.map(step, base + 4 * step));
    auto moved = native::native_mremap(r, base + 2 * step, 2 * step, 3 * step, true);
    CHECK(moved && moved.value() != base + 2 * step && touch(r, moved.value()));
    CHECK(reinterpret_cast<u8*>(mock::page(r.native_space, moved.value())->physical_address)[300] == 39);
    CHECK(stats.packed == 1);
    const auto left = native::headroom();
    CHECK(left && pool.reserve_user(left));
    data[12] ^= 1;
    CHECK(!touch(r, moved.value() + step) && stats.packed == 1);
    data[12] ^= 1;
    mock::fail_update = true;
    CHECK(!touch(r, moved.value() + step) && !stats.packed && !stats.bins);
    mock::fail_update = false;
    CHECK(touch(r, moved.value() + step));
    CHECK(reinterpret_cast<u8*>(mock::page(r.native_space, moved.value() + step)->physical_address)[300] == 40);
    CHECK(pool.cancel_user(left));
    check_charges(r);
}

void scan_checks()
{
    Fixture f;
    auto& r = f.resources;
    auto& pool = native::page_pool;
    constexpr usize count = 34;
    const auto base = f.map(count * hw::page_size).value();
    const auto first = native::record_at(r.native_pages, base);
    const auto frame = *r.native_pages.frame(first);
    bool pinned{}, isolated{};
    test::race(
        2,
        [&](unsigned cpu)
        {
            if (cpu == 1)
            {
                pinned = pool.pin(frame).ok();
            }
            else
            {
                isolated = pool.isolate(frame);
            }
        }
    );
    CHECK(pinned != isolated);
    CHECK(pinned ? pool.unpin(frame) : pool.finish_isolated(frame, false));

    const sched::AddressSpaceGate::Hold guard(r.mm);
    CHECK(!r.mm.try_enter());
    CHECK(pool.retain_copy(frame) && !native::age_page(r, first) && !r.native_pages[first].sampled_access);
    CHECK(pool.release_reference(frame));
    ModelPage noise{};
    test::Sequence random{329123};
    for (auto& byte : noise)
    {
        byte = static_cast<u8>(random.next());
    }
    __builtin_memcpy(reinterpret_cast<void*>(frame.address), noise.data(), hw::page_size);
    const auto before = pool.backing()->counters.scanned.load();
    native::scan_batch(r, 1);
    CHECK(r.age_revisit && !r.age_round && pool.backing()->counters.scanned - before <= 16);
    for (usize n = 0; n < 128 && !r.age_round; ++n)
    {
        native::scan_batch(r, 1);
    }
    CHECK(r.age_round == 1 && !r.native_pages[first].packed());
    CHECK(!__builtin_memcmp(reinterpret_cast<void*>(frame.address), noise.data(), hw::page_size));
    CHECK(r.native_pages[first + count - 1].packed());
    check_charges(r);
}

void histories()
{
    Fixture f;
    auto& r = f.resources;
    constexpr usize count = 12, step = hw::page_size;
    std::array<ModelPage, count> model{};
    test::Sequence random{1223};
    const auto base = f.map(count * step).value();
    const auto first = native::record_at(r.native_pages, base);
    const auto access = [&](usize i)
    {
        const auto address = base + i * step;
        if (!mock::page(r.native_space, address))
        {
            CHECK(
                native::resolve_user_fault(
                    r,
                    {hw::TrapKind::page_fault, 0, 0, address},
                    r.mm.translation_sequence.load()
                )
            );
        }
        auto* data = reinterpret_cast<u8*>(mock::page(r.native_space, address)->physical_address);
        CHECK(!__builtin_memcmp(data, model[i].data(), step));
        return data;
    };
    for (usize n = 0; n < 4096; ++n)
    {
        const usize i = random.next() % count;
        const auto address = base + i * step;
        check_charges(r);
        switch (random.next() % 8)
        {
            case 0:
                CHECK(native::native_madvise(r, address, step, 4));
                model[i].fill(0);
                break;
            case 1:
                CHECK(native::native_munmap(r, address, step));
                CHECK(f.map(step, address).value() == address);
                model[i].fill(0);
                break;
            case 2:
                CHECK(native::native_mprotect(r, address, step, 0));
                CHECK(!hw::user_range(r.native_space, address, 1, false));
                CHECK(native::native_mprotect(r, address, step, 3));
                break;
            case 3:
            case 4:
            case 5:
            {
                const sched::AddressSpaceGate::Hold hold(r.mm);
                native::age_page(r, first + i);
                break;
            }
            default:
            {
                auto* data = access(i);
                const auto offset = random.next() % step;
                data[offset] = model[i][offset] = static_cast<u8>(random.next());
            }
        }
    }
    for (usize i = 0; i < count; ++i)
    {
        access(i);
    }
    const auto before = test::lock_violations();
    test::race(
        2,
        [&](unsigned cpu)
        {
            for (usize n = 0; n < 600; ++n)
            {
                const sched::AddressSpaceGate::Hold hold(r.mm);
                if (cpu == 1)
                {
                    native::age_page(r, first);
                }
                else
                {
                    auto* data = access(0);
                    data[73] = ++model[0][73];
                }
            }
        }
    );
    access(0);
    CHECK(test::lock_violations() == before);
    check_charges(r);
}
} // namespace

void lock_compressed_pages()
{
    Fixture f;
    auto& r = f.resources;
    const auto base = f.map(2 * hw::page_size).value();
    const auto first = native::record_at(r.native_pages, base);
    auto age = [&]()
    {
        const sched::AddressSpaceGate::Hold hold(r.mm);
        return native::age_page(r, first);
    };
    reinterpret_cast<u8*>(r.native_pages[first].physical_address)[77] = 18;
    CHECK(!age() && age() && r.native_pages[first].packed());
    CHECK(native::native_mlock(r, base, hw::page_size, true));
    CHECK(r.native_pages[first].locked && !r.native_pages[first].packed());
    CHECK(reinterpret_cast<u8*>(r.native_pages[first].physical_address)[77] == 18);
    CHECK(!age() && !age() && mock::page(r.native_space, base));
    CHECK(native::native_mlockall(r, 0, false));
    CHECK(!age() && age() && r.native_pages[first].packed());
    CHECK(native::native_mlockall(r, 1, false));
    CHECK(!age() && !age() && !r.native_pages[first].packed());
}

void memory_pressure_checks()
{
    const auto violations = test::lock_violations();
    codec_checks();
    policy_checks();
    packed_lifetime();
    lock_compressed_pages();
    scan_checks();
    histories();
    auto& stats = native::page_pool.backing()->counters;
    CHECK(
        !stats.bins && !stats.packed && !stats.zero && !native::page_pool.reserved_count() && native::runtime_failure
    );
    CHECK(test::lock_violations() == violations);
    std::puts("PASS hosted pressure codec, policy, retirement, histories and two-thread mm race");
}

// Drive the real controller. Only the process directory and exit delivery are modeled.
void pressure_turn_checks()
{
    struct Directory
    {
        std::array<sched::ProcessControlBlock, 4> tasks{};

        auto& processes()
        {
            return tasks;
        }

        bool pending_exit(sched::ProcessId) const
        {
            return false;
        }

        sched::ProcessControlBlock* find(sched::ProcessId id)
        {
            return id && id <= tasks.size() ? &tasks[id - 1] : nullptr;
        }
    };

    static Directory scheduler;
    const auto before = test::lock_violations();
    constexpr uptr address = hw::user_begin;
    for (usize i = 0; i < scheduler.tasks.size(); ++i)
    {
        auto& task = scheduler.tasks[i];
        CHECK(task.configure(i + 1, 1, "pressure-model"));
        task.set_execution(sched::ProcessExecution::user_process);
        task.set_state(sched::ProcessState::runnable);
        user::Credentials credentials{};
        credentials.uid = credentials.euid = i == 1 ? 999 : 1000;
        task.set_credentials(credentials);
        auto& r = task.resources();
        CHECK(native::allocate(r.native_pages, address, hw::page_read | hw::page_write));
        auto space = native::create_page_space(r.native_pages);
        CHECK(space);
        r.native_space = space.value();
        CHECK(native::page_memory_map(r.native_pages, r.memory));
        CHECK(r.oom.adjust(i == 3 ? 0 : 999, true));
    }
    auto& app = scheduler.find(4)->resources();
    auto& cold = app.native_pages[0];
    cold.private_anonymous = true;
    auto& pool = native::page_pool;
    auto& counters = pool.backing()->counters;
    const usize promise = native::headroom();
    CHECK(promise && pool.reserve_user(promise) && !native::headroom());
    memory::Victim killed{};
    usize decisions{};
    const auto turn = [&](u64 now)
    {
        native::pressure_turn(
            scheduler,
            now,
            3,
            [&](const memory::Victim& victim)
            {
                killed = victim;
                ++decisions;
            }
        );
    };

    counters.dirty = 1;
    turn(1);
    turn(2);
    CHECK(counters.writeback && !counters.scanned && !decisions);
    // A thousand turns in a millisecond still wait for the checkpoint.
    for (usize i = 0; i < 1000; ++i)
    {
        turn(3 + i * 1000);
    }
    CHECK(counters.writeback && !counters.scanned && !decisions);
    counters.dirty = 0;
    counters.writeback = false;
    for (usize i = 0; i < 12 && !cold.packed(); ++i)
    {
        turn(3 + i);
    }
    CHECK(cold.packed() && !cold.block_id && native::headroom() == 1 && !decisions);
    CHECK(pool.reserve_user(1));
    for (usize i = 0; i < 40; ++i)
    {
        turn(20 + i);
    }
    CHECK(!decisions && !counters.urgent);
    // Only CPU 0 reclaims. The fault wakes it, and it stays awake until the
    // shortage is settled.
    auto& boot_work = smp::return_work[0];
    boot_work.begin();
    CHECK(native::defer_shortage(app, address));
    CHECK(boot_work.pending());
    {
        const sched::AddressSpaceGate::Hold held(app.mm);
        for (usize i = 0; i < 50; ++i)
        {
            boot_work.begin();
            turn(80 + i);
            CHECK(boot_work.pending());
        }
        CHECK(!decisions);
    }
    for (usize i = 0; i < 64 && !decisions; ++i)
    {
        turn(150 + i);
    }
    CHECK(decisions == 1 && killed.pid == 4 && app.oom.killed && app.oom.pages == 1 && app.oom.score == killed.score);
    CHECK(counters.kills == 1);
    // The victim's exit frees the memory. Further turns cannot hurry it.
    boot_work.begin();
    counters.urgent = true;
    for (usize i = 0; i < 80; ++i)
    {
        turn(230 + i);
    }
    CHECK(decisions == 1 && !boot_work.pending());
    CHECK(pool.cancel_user(promise + 1));
    turn(310);
    CHECK(!native::reclaim_pass.active && !counters.urgent);
    for (auto& task : scheduler.tasks)
    {
        native::release_address_space(task.resources());
    }
    CHECK(!pool.charged() && !mock::live_spaces() && native::runtime_failure);
    CHECK(test::lock_violations() == before);
    std::puts("PASS pressure controller writeback, zero reclaim, demand, init, service, seat and victim exit request");
}
