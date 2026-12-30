#pragma once

// Count complete barriers, including their home pass and log reset.
template <class Action>
fs::PathMetrics storage_work(const char* label, RecordingDevice& disk, fs::Ext4FileSystem& mount, Action action)
{
    const auto writes = disk.writes(), flushes = disk.flushes(), commits = mount.durable_report().commits;
    fs::path_metrics = {};
    action();
    const auto work = fs::path_metrics;
    std::printf(
        "%s writes=%zu flushes=%zu journal=%u payloads=%u admissions=%u commits=%llu\n",
        label,
        disk.writes() - writes,
        disk.flushes() - flushes,
        work.journal_blocks,
        work.journal_payloads,
        work.operations,
        static_cast<unsigned long long>(mount.durable_report().commits - commits)
    );
    return work;
}

template <class Check>
void storage_cuts(std::vector<std::byte> image, const QueuedDisk& disk, Check check)
{
    usize cut{};
    CHECK(disk.commit);
    for (const auto& op : disk.log())
    {
        if (!op.flush)
        {
            std::memcpy(image.data() + op.sector * 512, op.data.data(), op.data.size());
        }
        RecordingDevice survivor(image);
        auto mount = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(mount->mount(survivor, options(true)));
        check(*mount->root(), ++cut);
        CHECK_OK(mount->sync());
    }
    std::printf("recovered %zu cuts\n", cut);
}

auto work_options()
{
    auto config = options(true);
    config.batch_operations = fs::Ext4MountOptions{}.batch_operations;
    return config;
}

void editor_work(const std::vector<std::byte>& base)
{
    RecordingDevice original(base);
    {
        auto seed = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(seed->mount(original, work_options()));
        CHECK_OK(make(*seed->root(), "document")->write(0, bytes("old")));
        CHECK_OK(seed->sync());
    }
    QueuedDisk disk(original.image(), true);
    auto mount = std::make_unique<fs::Ext4FileSystem>();
    CHECK_OK(mount->mount(disk, work_options()));
    auto& root = *mount->root();
    usize first{};
    storage_work(
        "editor",
        disk,
        *mount,
        [&]
        {
            {
                auto tmp = make(root, "temp");
                CHECK_OK(tmp->write(0, bytes("new")));
                CHECK_OK(tmp->sync());
                first = disk.commit;
            }
            CHECK_OK(root.rename("temp", root, "document"));
            CHECK_OK(root.sync());
        }
    );
    CHECK(first && first < disk.commit && mount->durable_report().commits == 2);
    storage_cuts(
        original.image(),
        disk,
        [&](fs::Node& dir, usize cut)
        {
            auto doc = find(dir, "document"), tmp = find(dir, "temp");
            CHECK(doc && read_all(*doc.node) == (cut < disk.commit ? "old" : "new"));
            CHECK(bool(tmp) == (cut >= first && cut < disk.commit));
            if (tmp)
            {
                CHECK(read_all(*tmp.node) == "new");
            }
        }
    );
}

enum class Install
{
    single,
    group,
    failure
};

void package_work(const std::vector<std::byte>& base, Install mode)
{
    const bool failure = mode == Install::failure;
    const bool grouped = mode != Install::single;
    QueuedDisk disk(base, true);
    auto mount = std::make_unique<fs::Ext4FileSystem>();
    CHECK_OK(mount->mount(disk, work_options()));
    auto& root = *mount->root();
    constexpr usize count = 64;
    const auto initial_flushes = disk.flushes();
    const auto name = [](usize i) { return "pkg-" + std::to_string(i); };
    const auto work = storage_work(
        failure   ? "group failure"
        : grouped ? "group commit"
                  : "install",
        disk,
        *mount,
        [&]
        {
            Held first, last;
            for (usize i = 0; i < count; ++i)
            {
                auto file = make(root, name(i));
                CHECK_OK(file->write(0, bytes(name(i))));
                if (grouped && !i)
                {
                    first = std::move(file);
                }
                if (grouped && i == count - 1)
                {
                    last = std::move(file);
                }
            }
            CHECK(!disk.writes());
            if (!grouped)
            {
                CHECK_OK(root.sync());
                return;
            }
            fs::SyncTicket owner, peer;
            {
                const fs::SyncScope scope(first.node, owner);
                CHECK(first->sync().code() == StatusCode::would_block && owner.waiting);
            }
            {
                const fs::SyncScope scope(last.node, peer);
                CHECK(last->sync().code() == StatusCode::would_block && peer.waiting);
            }
            CHECK(!disk.pending.empty() && peer.serial == owner.serial && !peer.retry);
            if (failure)
            {
                disk.fault = disk.pending.back().tag;
            }
            CHECK(peer.poll(true).ok() != failure);
            const auto writes = disk.writes(), flushes = disk.flushes();
            CHECK(owner.poll(true).ok() != failure);
            CHECK(disk.pending.empty() && disk.writes() == writes && disk.flushes() == flushes);
        }
    );
    CHECK(work.operations == 2 * count + 1 + grouped);
    CHECK(
        work.group_syncs == static_cast<unsigned>(grouped) && work.delayed_files == count && work.allocation_runs == 1
    );
    if (failure)
    {
        return;
    }
    CHECK(mount->durable_report().commits == 1 && work.journal_blocks == work.journal_payloads + 4);
    CHECK(disk.writes() < count + 2 * work.journal_payloads + 4 && disk.flushes() - initial_flushes == 6);
    std::vector<u64> blocks;
    for (const auto& op : disk.log())
    {
        if (op.flush && !blocks.empty())
        {
            break;
        }
        for (usize i = 0; i < op.data.size(); i += 4096)
        {
            if (!std::memcmp(op.data.data() + i, "pkg-", 4))
            {
                blocks.push_back(op.sector + i / 512);
            }
        }
    }
    std::sort(blocks.begin(), blocks.end());
    CHECK(blocks.size() == count && blocks.back() == blocks.front() + 8 * (count - 1));
    for (usize i = 1; i < count; ++i)
    {
        CHECK(blocks[i] == blocks[i - 1] + 8);
    }
    // Both barriers cover the same data and journal sequence.
    if (!grouped)
    {
        return;
    }
    storage_cuts(
        base,
        disk,
        [&](fs::Node& dir, usize cut)
        {
            for (usize i = 0; i < count; ++i)
            {
                auto child = find(dir, name(i));
                CHECK(bool(child) == (cut >= disk.commit));
                if (child)
                {
                    CHECK(read_all(*child.node) == name(i));
                }
            }
        }
    );
}

void pressure_work(const std::vector<std::byte>& base)
{
    QueuedDisk slow(base, true), fast(base, true);
    auto one = std::make_unique<fs::Ext4FileSystem>(), two = std::make_unique<fs::Ext4FileSystem>();
    auto config = work_options();
    config.cache_pages = 8;
    CHECK_OK(one->mount(slow, config));
    CHECK_OK(two->mount(fast, config));
    const auto hook = [](void* context, u64 now) { return static_cast<fs::Ext4FileSystem*>(context)->commit_due(now); };
    fs::set_storage_housekeeping(hook, one.get());
    CHECK_OK(fs::add_storage_housekeeping(hook, two.get()));
    for (auto* volume : {one.get(), two.get()})
    {
        CHECK_OK(make(*volume->root(), "two")->write(0, bytes(pattern(8192, 3))));
        CHECK(volume->durable_report().dirty_pages == 2);
    }
    CHECK_OK(fs::run_storage_housekeeping(1));
    CHECK(!slow.pending.empty() && !fast.pending.empty());
    slow.pending.back().delay = 2000;
    for (u64 tick = 1; tick <= 256 && !fast.commit; ++tick)
    {
        CHECK_OK(fs::run_storage_housekeeping(1 + tick * 1'000'000));
    }
    CHECK(fast.commit && !slow.commit && !slow.pending.empty());
    slow.pending.back().delay = 0;
    for (u64 tick = 257; tick <= 512 && !slow.pending.empty() && !slow.pending.back().transfer.fua; ++tick)
    {
        CHECK_OK(fs::run_storage_housekeeping(1 + tick * 1'000'000));
    }
    CHECK(!slow.pending.empty() && slow.pending.back().transfer.fua && !slow.commit);
    CHECK_OK(fs::stop_storage_housekeeping());
    CHECK(slow.commit && slow.pending.empty() && fast.pending.empty());
    auto file = make(*two->root(), "large");
    const auto data = pattern(12 * 4096, 19);
    fs::path_metrics = {};
    CHECK_OK(file->write(0, bytes(data)));
    CHECK(fs::path_metrics.pressure_drains && two->durable_report().cached_pages <= 8);
    CHECK_OK(file->sync());
    CHECK(read_all(*file.node) == data);
}

void relative_work(const std::vector<std::byte>& base)
{
    auto mount = std::make_unique<fs::Ext4FileSystem>();
    RecordingDevice disk(base);
    auto config = work_options();
    config.timestamps = fs::Ext4TimestampPolicy::relatime;
    const auto tick = [](i64 sec)
    { testing::ext4_clock::set({{sec, 1}, {0, 1}, 1, time::RealtimeOrigin::administrator_software}); };
    constexpr i64 start = 1700000111;
    tick(start);
    CHECK_OK(mount->mount(disk, config));
    auto file = make(*mount->root(), "time");
    CHECK_OK(file->write(0, bytes("x")));
    CHECK_OK(file->sync());
    const auto commits = mount->durable_report().commits;
    for (int seconds : {1, 2, 86401})
    {
        tick(start + seconds);
        fs::path_metrics = {};
        CHECK(file->read(0, 1));
        CHECK(fs::path_metrics.inode_stores == (seconds == 2 ? 0u : 1u));
        CHECK(file->query_metadata().value().attributes.access.seconds == start + (seconds == 2 ? 1 : seconds));
    }
    CHECK_OK(mount->commit_due(1));
    CHECK_OK(mount->commit_due(86'400'000'000'000ULL));
    CHECK(mount->durable_report().commits == commits);
    CHECK_OK(mount->commit_due(86'400'000'000'001ULL));
    CHECK(mount->durable_report().commits == commits + 1);
    testing::ext4_clock::reset();
}

void metadata_work(const std::vector<std::byte>& base)
{
    {
        QueuedDisk disk(base, true);
        auto mount = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(mount->mount(disk, work_options()));
        auto& root = *mount->root();
        const auto measure = [&](const char* label, auto action)
        {
            const auto before = mount->durable_report().commits;
            const auto work = storage_work(
                label,
                disk,
                *mount,
                [&]
                {
                    action();
                    CHECK_OK(root.sync());
                }
            );
            CHECK(mount->durable_report().commits == before + 1 && work.journal_blocks == work.journal_payloads + 4);
        };
        measure("create", [&] { make(root, "a"); });
        auto file = find(root, "a");
        measure(
            "append",
            [&]
            {
                usize off{};
                CHECK(file->write_some(off, bytes("abc"), true));
            }
        );
        CHECK_OK(file->write(3, bytes("def")));
        storage_work("fsync", disk, *mount, [&] { CHECK_OK(file->sync()); });
        file = {};
        make(root, "b");
        CHECK_OK(root.sync());
        measure("rename-over", [&] { CHECK_OK(root.rename("a", root, "b")); });
        measure("unlink", [&] { CHECK_OK(root.remove("b", false)); });
        measure("mkdir", [&] { make(root, "folder", fs::NodeType::directory); });
    }
    editor_work(base);
    package_work(base, Install::group);
    package_work(base, Install::failure);
    pressure_work(base);
    relative_work(base);
}

void directory_work(const char* path)
{
    RecordingDevice disk(load(path));
    auto mount = std::make_unique<fs::Ext4FileSystem>();
    CHECK_OK(mount->mount(disk, work_options()));
    auto folder = make(*mount->root(), "many", fs::NodeType::directory);
    storage_work(
        "create-10000",
        disk,
        *mount,
        [&]
        {
            for (usize i = 0; i < 10000; ++i)
            {
                make(*folder.node, "item-" + std::to_string(i));
            }
            CHECK_OK(folder->sync());
        }
    );
    CHECK(mount->durable_report().commits < 313);
    const auto writes = disk.writes();
    const auto work = storage_work("list-10000", disk, *mount, [&] { CHECK(names(*folder.node).size() == 10000); });
    CHECK(work.dirents >= 10000 && work.dirents < 12000 && disk.writes() == writes);
    save(path, disk.image());
}
