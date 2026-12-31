#pragma once

// A used ring that always retires the newest tag first.
class QueuedDisk final
    : public RecordingDevice
    , public driver::BlockQueue
{
public:
    using RecordingDevice::RecordingDevice;
    using Transfer = driver::BlockTransfer;

    struct Item
    {
        Transfer transfer;
        u64 tag;
        unsigned delay;
    };

    std::vector<Item> pending;
    std::vector<u64> retired;
    usize depth{3}, maximum{8192}, peak{}, largest{}, fetched{}, commit{}, barriers{}, attempts{}, refuse{}, fault{};
    bool fua{true};

    driver::BlockQueue* block_queue() override
    {
        return this;
    }

    driver::BlockLimits limits() const override
    {
        return {depth, maximum, fua};
    }

    Status read_blocks(u64 first, std::span<std::byte> output) override
    {
        CHECK(pending.empty());
        return RecordingDevice::read_blocks(first, output);
    }

    Status write_blocks(u64 first, std::span<const std::byte> input) override
    {
        CHECK(pending.empty());
        return RecordingDevice::write_blocks(first, input);
    }

    Status flush() override
    {
        CHECK(pending.empty());
        return RecordingDevice::flush();
    }

    Result<u64> submit(Transfer request) override
    {
        CHECK(pending.size() < depth && request.in.size() <= maximum && request.out.size() <= maximum);
        CHECK(pending.empty() || (!request.barrier() && !pending.front().transfer.barrier()));
        if (++attempts == refuse)
        {
            return Status::io_error("refused queue descriptor");
        }
        if (request.fua)
        {
            CHECK(fua && !log().empty() && log().back().flush);
            CHECK(request.in.size() >= 8 && request.in[0] == std::byte{0xc0} && request.in[7] == std::byte{2});
        }
        pending.push_back({request, attempts, 2});
        peak = std::max(peak, pending.size());
        largest = std::max(largest, request.in.size());
        fetched += request.kind == Transfer::Kind::read;
        return attempts;
    }

    Result<bool> poll_tag(u64 tag) override
    {
        CHECK(!pending.empty());
        auto& item = pending.back();
        if (item.tag != tag || item.delay--)
        {
            return false;
        }
        auto request = item.transfer;
        pending.pop_back();
        retired.push_back(tag);
        if (tag == fault)
        {
            return Status::io_error("late queue failure");
        }
        if (request.kind == Transfer::Kind::flush)
        {
            ++barriers;
            CHECK_OK(flush());
        }
        else if (request.kind == Transfer::Kind::write)
        {
            CHECK_OK(RecordingDevice::write_blocks(request.first_block, request.in));
            if (request.fua)
            {
                commit = log().size();
            }
        }
        else
        {
            CHECK_OK(RecordingDevice::read_blocks(request.first_block, request.out));
        }
        return true;
    }
};

void queued_cuts(const std::vector<std::byte>& base, const QueuedDisk& disk, const std::string& data)
{
    CHECK(disk.commit && disk.commit < disk.log().size() && disk.log()[disk.commit].flush);
    auto image = base;
    usize cut{};
    for (const auto& op : disk.log())
    {
        ++cut;
        if (!op.flush)
        {
            std::memcpy(image.data() + op.sector * 512, op.data.data(), op.data.size());
        }
        // Lose power after every completed write, including a partial home pass.
        RecordingDevice survivor(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(volume->mount(survivor, options(true)));
        auto file = find(*volume->root(), "bulk");
        CHECK(file && read_all(*file.node) == (cut < disk.commit ? std::string{} : data));
        CHECK_OK(volume->sync());
    }
    std::printf("queued ext4 cuts=%zu commit=%zu depth=%zu largest=%zu\n", cut, disk.commit, disk.peak, disk.largest);
}

void sequential_reads(const std::vector<std::byte>& image, const std::string& data)
{
    constexpr usize page = 4096;
    for (const unsigned budget : {256u, 2u})
    {
        QueuedDisk disk(image, true);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        auto config = options(true);
        config.cache_pages = budget;
        CHECK_OK(volume->mount(disk, config));
        auto file = find(*volume->root(), "bulk");
        CHECK(file);
        std::array<std::byte, page> buffer{};
        auto read = [&](usize index)
        {
            auto got = file->read_chunk(index * page, buffer);
            CHECK(got && got.value() == page && !std::memcmp(buffer.data(), data.data() + index * page, page));
            CHECK(volume->durable_report().cached_pages <= budget);
        };
        read(0);
        CHECK(disk.fetched == 1);
        read(1);
        if (budget == 2)
        {
            CHECK(disk.fetched == 2);
            read(2);
            CHECK(disk.fetched <= 4 && !disk.writes());
            continue;
        }
        CHECK(disk.fetched == 3 && disk.peak == 2);
        const auto before = disk.reads();
        read(2);
        CHECK(disk.reads() == before);
        read(3);
        CHECK(disk.fetched == 11 && disk.peak == 3);
        read(13);
        CHECK(disk.fetched == 12);
        read(14);
        CHECK(disk.fetched == 14);
        read(15);
        CHECK(disk.fetched == 14 && !disk.writes());
        std::printf("queued read-ahead requests=%zu peak=%zu random=1\n", disk.fetched, disk.peak);
    }
    for (bool demand : {false, true})
    {
        QueuedDisk disk(image, true);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(volume->mount(disk, options(true)));
        auto file = find(*volume->root(), "bulk");
        CHECK(file);
        std::array<std::byte, 2 * page> image_bytes{};
        std::array<std::span<std::byte>, 2> buffers{{{image_bytes.data(), page}, {image_bytes.data() + page, page}}};
        disk.fault = demand ? 2 : 3;
        const auto status = file->read_image(0, buffers);
        CHECK(disk.pending.empty() && disk.fetched == 3);
        if (demand)
        {
            CHECK(status.code() == StatusCode::io_error && !file->query_metadata());
        }
        else
        {
            CHECK(status && !std::memcmp(image_bytes.data(), data.data(), image_bytes.size()));
            CHECK(!file->page_cache()->lookup(2));
            auto retry = file->read_chunk(2 * page, buffers[0]);
            CHECK(retry && !std::memcmp(image_bytes.data(), data.data() + 2 * page, page));
        }
    }
}

void queued_superblocks(const std::vector<std::byte>& base, const std::string& data)
{
    QueuedDisk disk(base, true);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK_OK(volume->mount(disk, options(true)));
    auto file = find(*volume->root(), "bulk");
    CHECK(file && file->write(0, bytes(data)));
    fs::SyncTicket ticket;
    {
        const fs::SyncScope scope(file.node, ticket);
        CHECK(file->sync().code() == StatusCode::would_block && ticket.mount);
    }
    // Both superblocks need a read/modify/write before the log and
    // again at quiescence. Each half must be visible to the waiter.
    using Kind = QueuedDisk::Transfer::Kind;
    u64 journal{};
    usize controls{};
    bool writing{};
    while (ticket.mount)
    {
        CHECK(ticket.waiting && !disk.pending.empty());
        const auto& op = disk.pending.front().transfer;
        if (op.kind == Kind::read || writing)
        {
            if (!controls && !writing)
            {
                journal = op.first_block;
                CHECK(journal > 2);
            }
            const bool marker = controls % 2;
            CHECK(disk.pending.size() == 1 && op.first_block == (marker ? 2 : journal));
            CHECK(op.kind == (writing ? Kind::write : Kind::read));
            CHECK(!marker || (writing ? op.in.size() : op.out.size()) == 1024);
            controls += writing;
            writing = !writing;
        }
        // Every tag takes three polls. A broken waiter must fail the test.
        for (usize polls = 0; !ticket.ready(ticket.mount, ticket.serial, ticket.request); ++polls)
        {
            CHECK(polls < 3 * block::Batch::capacity);
        }
        const auto status = ticket.poll();
        CHECK(ticket.mount ? status.code() == StatusCode::would_block : status.ok());
    }
    CHECK(!writing && controls == 4);
    CHECK(disk.pending.empty() && disk.attempts == disk.retired.size());

    // A write-only submission companion has no read tags. Never poll it
    // for a synchronous control transfer.
    DelayedDisk legacy(base, true);
    auto fallback = std::make_unique<fs::Ext4FileSystem>();
    auto config = options(true);
    config.submission = &legacy;
    CHECK_OK(fallback->mount(legacy, config));
    auto other = find(*fallback->root(), "bulk");
    CHECK(other && other->write(0, bytes(data)));
    {
        const fs::SyncScope scope(other.node, ticket);
        CHECK(other->sync().code() == StatusCode::would_block && ticket.mount);
    }
    while (ticket.mount)
    {
        CHECK(ticket.waiting && legacy.pending);
        const auto status = ticket.poll();
        CHECK(ticket.mount ? status.code() == StatusCode::would_block : status.ok());
    }
    CHECK(!legacy.pending && legacy.image() == disk.image());
}

void queued_io(const std::vector<std::byte>& original)
{
    const auto data = pattern(16 * 4096, 73);
    RecordingDevice seed(original);
    {
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(volume->mount(seed, options(true)));
        make(*volume->root(), "bulk");
        CHECK_OK(volume->sync());
    }
    QueuedDisk disk(seed.image(), true);
    {
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(volume->mount(disk, options(true)));
        auto file = find(*volume->root(), "bulk");
        CHECK(file && file->write(0, bytes(data)));
        fs::SyncTicket ticket;
        {
            const fs::SyncScope scope(file.node, ticket);
            CHECK(!file->sync() && ticket.waiting && disk.pending.size() == 3);
        }
        auto stale = ticket;
        CHECK(!volume->durable_report().written_back_pages);
        CHECK(!ticket.ready(ticket.mount, ticket.serial, ticket.request));
        CHECK_OK(ticket.poll(true));
        CHECK(disk.pending.empty() && disk.peak == 3 && disk.largest == 8192 && disk.retired[0] == 3);
        CHECK(disk.attempts == disk.retired.size() && disk.barriers >= 4);
        CHECK(volume->durable_report().written_back_pages == 16 && !volume->durable_report().dirty_pages);
        CHECK(stale.ready(stale.mount, stale.serial, stale.request) && stale.poll());
    }
    queued_superblocks(seed.image(), data);
    queued_cuts(seed.image(), disk, data);
    sequential_reads(disk.image(), data);

    // Both refusal after a prefix and errors at every queued completion drain all tags.
    for (usize failure = 0; failure <= disk.attempts; ++failure)
    {
        QueuedDisk broken(seed.image(), true);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(volume->mount(broken, options(true)));
        auto file = find(*volume->root(), "bulk");
        CHECK(file && file->write(0, bytes(data)));
        broken.refuse = failure ? 0 : 3;
        broken.fault = failure;
        CHECK(file->sync().code() == StatusCode::io_error && !file->query_metadata());
        CHECK(broken.pending.empty() && broken.retired.size() + !failure == broken.attempts);
        if (failure <= 3)
        {
            CHECK(!broken.commit && !volume->durable_report().written_back_pages);
        }
    }
    for (bool error : {false, true})
    {
        QueuedDisk background(disk.image(), true);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK_OK(volume->mount(background, options(true)));
        auto file = find(*volume->root(), "bulk");
        const auto replacement = pattern(data.size(), 4);
        CHECK(file && volume->commit_due(1) && file->write(error ? data.size() : 0, bytes(replacement)));
        fs::set_storage_housekeeping(
            [](void* context, u64 now) { return static_cast<fs::Ext4FileSystem*>(context)->commit_due(now); },
            volume.get()
        );
        CHECK(fs::run_storage_housekeeping(9'000'000'000) && !background.pending.empty());
        if (error)
        {
            CHECK(background.pending.size() == 3);
            background.fault = background.pending.back().tag;
        }
        CHECK(fs::stop_storage_housekeeping().ok() == !error && background.pending.empty());
        CHECK(background.retired.size() == background.attempts);
        CHECK(volume->sync().ok() == !error);
        if (!error)
        {
            CHECK(background.largest == 8192);
            RecordingDevice survivor(background.image());
            auto recovered = std::make_unique<fs::Ext4FileSystem>();
            CHECK_OK(recovered->mount(survivor, options(true)));
            auto updated = find(*recovered->root(), "bulk");
            CHECK(updated && read_all(*updated.node) == replacement);
        }
    }
    QueuedDisk single(seed.image(), true);
    single.depth = 1;
    single.fua = false;
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK_OK(volume->mount(single, options(true)));
    auto file = find(*volume->root(), "bulk");
    CHECK(file && file->write(0, bytes(data)) && file->sync() && single.peak == 1);
    CHECK(single.image() == disk.image());
    std::printf("queued failures=%zu shutdown=drained single=identical\n", disk.attempts + 1);
}
