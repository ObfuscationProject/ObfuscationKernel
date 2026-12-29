// One paired allocation before user admission. Each installed image and
// fork holds ordinary shared references through translation retirement.
namespace
{
namespace vc = arch::vclock;
memory::PhysicalFrame clock_frames[2]{};

Status drop_clock_frames()
{
    for (auto& frame : clock_frames)
    {
        if (frame.address)
        {
            if (auto status = page_pool.release_reference(frame); !status)
            {
                return status;
            }
            frame = {};
        }
    }
    return {};
}
} // namespace

bool clock_pages_ready()
{
    return vc::published.load(std::memory_order_acquire) != nullptr;
}

Status start_clock_pages()
{
    if (clock_pages_ready() || !vc::enable_counter())
    {
        return {};
    }
    for (auto& frame : clock_frames)
    {
        auto allocated = page_pool.allocate_frame();
        if (!allocated)
        {
            return drop_clock_frames();
        }
        frame = allocated.value();
        if (!page_pool.mark_shared(frame))
        {
            return drop_clock_frames();
        }
        auto* bytes = reinterpret_cast<u8*>(frame.address);
        for (usize i = 0; i < hw::page_size; ++i)
        {
            bytes[i] = 0;
        }
    }
    if (!vc::build(reinterpret_cast<u8*>(clock_frames[0].address), LinuxExec::architecture))
    {
        return drop_clock_frames();
    }
    auto* data = ::new (reinterpret_cast<void*>(clock_frames[1].address)) vc::Data{};
    data->base(vc::boot_counter, arch::clock_frequency());
    if (auto now = arch::realtime_sample())
    {
        data->set_wall(now.value().value, now.value().monotonic.nanoseconds);
    }
    vc::published.store(data, std::memory_order_release);
    if (!arch::monotonic_nanoseconds())
    {
        vc::disable();
    }
    return {};
}

Status map_clock_pages(Pages& pages, sched::MemoryMap& memory)
{
    if (auto status = pages.reserve(page_pool, pages.size() + 2, true); !status)
    {
        return status;
    }
    for (usize i = 0; i < 2; ++i)
    {
        const auto address = i ? vc::data_address : vc::code_address;
        const u8 access = hw::page_read | (i ? 0 : hw::page_execute);
        const auto& frame = clock_frames[i];
        if (auto status = memory.add_area({address, hw::page_size, memory::page_user | memory::page_shared | access});
            !status)
        {
            return status;
        }
        if (auto status = page_pool.retain_shared(frame); !status)
        {
            return status;
        }
        if (auto status = pages.push_back({address, frame.address, access}, frame); !status)
        {
            const auto released = page_pool.release_reference(frame);
            return released ? status : released;
        }
    }
    return {};
}

Status release_idle_pages()
{
    if (auto status = hw::release_idle_tables(); !status)
    {
        return status;
    }
    vc::published.store(nullptr, std::memory_order_release);
    return drop_clock_frames();
}
