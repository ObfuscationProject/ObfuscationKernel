#pragma once

#include "ethernet.hpp"
#include "ok/arch/direct.hpp"
#include "ok/driver/pci.hpp"
#include "session.hpp"
#include "window.hpp"

namespace ok::domain
{
template <class Region>
struct alignas(LL_PAGE) FunctionStorage : DomainStorage<Region>
{
    // The bus address of each heap run, which the driver may read.
    alignas(LL_PAGE) u64 bus[LL_PAGE / 8]{};
    // Stands in for device pages that the kernel keeps to itself.
    alignas(LL_PAGE) u8 zeros[LL_PAGE]{};
    alignas(LL_PAGE) Table tables[25]{};

    // The exchange, the region, the stack, the kernel's own page, the two above and the tables.
    static constexpr usize shared_pages =
        1 + page_count(sizeof(Region)) + (LL_STACK_TOP - LL_STACK_BASE) / LL_PAGE + 3 + 25;
    static constexpr usize file_pages = 1 + LL_PCI_IMAGE_PAGES, heap_pages_limit = LL_PCI_HEAP_PAGES;
    static constexpr uptr heap_address = LL_PCI_HEAP_BASE;
};

using PciStorage = FunctionStorage<ll_net>;

static_assert(sizeof(PciStorage) == PciStorage::shared_pages * LL_PAGE);
static_assert(LL_PCI_HEAP_BASE + LL_PCI_HEAP_PAGES * LL_PAGE <= LL_PCI_COHERENT_BASE);
static_assert(LL_PCI_COHERENT_BASE + LL_PCI_COHERENT_PAGES * LL_PAGE <= LL_PCI_BAR_BASE);
static_assert(LL_PCI_BAR_BASE + LL_PCI_BAR_PAGES * LL_PAGE <= LL_PCI_HEAP_BASE + (u64{1} << 30));

template <class T>
concept FunctionControl = requires(T& p, uptr va, u64 address, u16 offset, usize n, PciInterrupt kind, bool on) {
    { p.claim(address) } -> std::same_as<bool>;
    { p.bar(u8{}) } -> std::same_as<Result<PciBar>>;
    { p.read(offset) } -> std::same_as<u32>;
    p.write(offset, u32{});
    // Zero when the function has no such capability, an error when nobody can tell.
    { p.capability(offset, on) } -> std::same_as<Result<u16>>;
    { p.map(va, address, n, Access::device) } -> std::same_as<bool>;
    p.unmap(va, n);
    // Contiguous zeroed pages that end below an address, or null.
    { p.allocate(n, address) } -> std::same_as<u8*>;
    p.release(static_cast<u8*>(nullptr), n);
    { p.vectors(kind, u32{}) } -> std::same_as<Status>;
    { p.mask(u32{}, on) } -> std::same_as<Status>;
    { p.master(on) } -> std::same_as<Status>;
    { p.reset() } -> std::same_as<Status>;
    { p.frequency() } -> std::same_as<u64>;
    { p.clock() } -> std::same_as<u64>;
    { p.fence(on) } -> std::same_as<Fence>;
    { p.retire() } -> std::same_as<bool>;
};

template <class T, class Backing>
concept PciBoard = FunctionControl<T> && requires(T& p, Backing& s) {
    { p.publish(s) } -> std::same_as<bool>;
};

// Which writes to its configuration space a driver may do. The kernel owns the
// header, the interrupt and power state, and whatever creates new functions.
template <class Board>
class ConfigFilter final
{
public:
    explicit ConfigFilter(Board& board)
        : board_(board)
    {
    }

    // Bits of an aligned word that may change, and bits that a write must keep zero
    // because writing a one there clears an event.
    struct Rule
    {
        u32 writable{}, events{};
    };

    [[nodiscard]] Rule rule(u16 word)
    {
        if (word < 0x40)
        {
            // Cache line size and latency timer.
            return {word == 0x0c ? 0xffffu : 0u, 0};
        }
        if (word < 0x100)
        {
            // Power management, MSI, MSI-X, and the reset of conventional functions.
            if (covers(word, 0x01, 8) || covers(word, 0x05, 24) || covers(word, 0x11, 12) || covers(word, 0x13, 8))
            {
                return {};
            }
            if (covers(word, 0x10, 60))
            {
                const auto express = board_.capability(0x10, false);
                switch (express ? word - express.value() : 0)
                {
                    case 8: // Device control and status. Bit 15 would reset the function.
                        return {0xffff7fff, 0xffff0000};
                    case 16: // Link control and status.
                    case 40:
                    case 48:
                        return {0xffffffff, 0xffff0000};
                    default:
                        return {};
                }
            }
            return {0xffffffff, 0};
        }
        // Address services, virtual functions, resizable BARs, page requests and address spaces.
        for (const u16 id : {0x0f, 0x10, 0x13, 0x15, 0x1b})
        {
            if (covers(word, id, 64, true))
            {
                return {};
            }
        }
        return {0xffffffff, 0};
    }

private:
    // Also true when the list could not be read, so that a doubt denies the write.
    bool covers(u16 word, u16 id, u16 size, bool extended = false)
    {
        const auto found = board_.capability(id, extended);
        const u16 at = found ? found.value() : u16{0};
        return !found || (at && word + 4 > at && word < at + size);
    }

    Board& board_;
};

// A driver that programs its PCI function itself. Bus addresses it gives to
// the device are its own responsibility. See docs/design/LIBLINUX_PCI.md.
// Self is the service that the driver gives to the rest of the kernel.
template <class Self, class Board, class Backing>
requires PciBoard<Board, Backing>
class FunctionSession : public Session<Self, Board, Backing>
{
protected:
    using Base = Session<Self, Board, Backing>;
    friend Base;
    // A probe reads much of the configuration space without a pause.
    static constexpr u32 slice_limit = 1024;
    // A driver waits for its card in delays, and a loaded host takes the CPU away meanwhile.
    static constexpr u32 stall_limit = 10;
    // Taking a card down has its pauses.
    static constexpr u64 stop_grace = 3'000'000'000;
    using Base::arm;
    using Base::common;

public:
    FunctionSession(Supervisor& owner, Backing& storage, Board& board)
        : Base(owner, storage, board)
    {
    }

    Status start(Bytes file, const Policy& policy, const PciPackage& package, u32 target, u32 scenario = 0)
    {
        if (!this->available() || package.heap_pages != s_.heap_pages())
        {
            return Status::busy("PCI domain unavailable");
        }
        if (auto result = load(s_.program, file, policy, target); !result)
        {
            return this->refuse(result);
        }
        return this->begin(Self::minor, target, package.profile, package.heap_pages, scenario);
    }

    void interrupt(u32 vectors)
    {
        pending_ |= vectors;
        if (pending_)
        {
            Base::interrupt(id_);
        }
    }

protected:
    [[nodiscard]] bool stalled() const
    {
        return false;
    }

    Fence fence(End reason)
    {
        return board_.fence(reason == End::stopped);
    }

    void delivered(ll_message& event)
    {
        event.auxiliary = pending_;
        pending_ = 0;
    }

    static ll_u32 result(const Status& status)
    {
        switch (status.code())
        {
            case StatusCode::ok:
                return LL_OK;
            case StatusCode::no_memory:
            case StatusCode::no_space:
                return LL_NO_MEMORY;
            case StatusCode::invalid_argument:
                return LL_INVALID;
            case StatusCode::unsupported:
            case StatusCode::not_found:
                return LL_UNSUPPORTED;
            default:
                return LL_DENIED;
        }
    }

    void bar(ll_message& r)
    {
        const auto bar = r.offset < 6 ? board_.bar(static_cast<u8>(r.offset)) : Status::not_found("no such BAR");
        r.status = result(bar.status());
        if (bar)
        {
            const auto& b = bar.value();
            r.value = b.bus;
            r.auxiliary = b.size;
            r.flags =
                (b.io ? LL_PCI_BAR_IO : 0) | (b.wide ? LL_PCI_BAR_WIDE : 0) | (b.prefetch ? LL_PCI_BAR_PREFETCH : 0);
        }
    }

    void config(ll_message& r)
    {
        const bool write = r.flags == 1;
        const u32 width = r.length;
        if (r.flags > 1 || (width != 1 && width != 2 && width != 4) || r.offset > 4096 - width
            || (r.offset & (width - 1)) || (write ? width < 4 && r.value >> (8 * width) : r.value != 0)
            || r.value >> 32)
        {
            r.status = LL_INVALID;
            return;
        }
        const u16 word = static_cast<u16>(r.offset & ~3u);
        const u32 shift = 8 * (r.offset & 3), mask = (width == 4 ? ~0u : (1u << (8 * width)) - 1) << shift;
        const u32 old = board_.read(word);
        if (!write)
        {
            r.value = (old & mask) >> shift;
            return;
        }
        const auto rule = ConfigFilter<Board>(board_).rule(word);
        const u32 wanted = static_cast<u32>(r.value) << shift;
        // A driver that rewrites what is there anyway did nothing wrong.
        if (((old ^ wanted) & mask & ~rule.writable) || (wanted & mask & rule.events & ~rule.writable))
        {
            r.status = LL_DENIED;
        }
        else if (mask & rule.writable)
        {
            board_.write(word, (old & ~mask & ~rule.events) | (wanted & mask));
        }
        r.value = 0;
    }

    // True for a page of device memory that holds interrupt vectors or their pending bits, also
    // when another BAR of the function shares that page.
    bool vector_page(u64 page)
    {
        const auto found = board_.capability(0x11, false);
        if (!found || !found.value())
        {
            return !found;
        }
        const u16 cap = found.value();
        const usize entries = 1 + ((board_.read(cap) >> 16) & 2047);
        const auto inside = [&](u32 where, usize bytes)
        {
            const auto bar =
                (where & 7) < 6 ? board_.bar(static_cast<u8>(where & 7)) : Status::not_found("no such BAR");
            if (!bar)
            {
                return true;
            }
            const u64 first = bar.value().physical + (where & ~7u), last = first + bytes - 1;
            return page + LL_PAGE > first && page <= last;
        };
        return inside(board_.read(cap + 4), 16 * entries) || inside(board_.read(cap + 8), (entries + 63) / 64 * 8);
    }

    void map(ll_message& r)
    {
        const auto bar = r.offset < 6 ? board_.bar(static_cast<u8>(r.offset)) : Status::not_found("no such BAR");
        const bool combining = r.flags == LL_PCI_WRITE_COMBINING;
        if (!bar)
        {
            r.status = result(bar.status());
            return;
        }
        const auto& b = bar.value();
        if (r.flags > LL_PCI_WRITE_COMBINING || b.io || !r.length || r.value >= b.size || r.length > b.size - r.value
            || (combining && !b.prefetch))
        {
            r.status = LL_INVALID;
            return;
        }
        // A small BAR may begin inside a page. The driver gets the byte it asked for.
        const u64 physical = b.physical + r.value, inside = physical & (LL_PAGE - 1);
        const usize pages = static_cast<usize>((inside + r.length + LL_PAGE - 1) / LL_PAGE);
        auto* piece = registers_.take(pages);
        if (!piece)
        {
            r.status = LL_NO_MEMORY;
            return;
        }
        for (usize i = 0; i < pages; ++i)
        {
            const u64 page = physical - inside + i * LL_PAGE;
            const bool hidden = vector_page(page);
            if (!board_.map(
                    piece->address + i * LL_PAGE,
                    hidden ? arch::physical_address(s_.zeros) : page,
                    1,
                    hidden      ? Access::constant
                    : combining ? Access::combining
                                : Access::device
                ))
            {
                board_.unmap(piece->address, i);
                *piece = {};
                r.status = LL_NO_MEMORY;
                return;
            }
        }
        r.value = piece->address + inside;
    }

    void unmap(ll_message& r)
    {
        auto* piece = registers_.find(r.value & ~u64{LL_PAGE - 1});
        if (!piece)
        {
            r.status = LL_INVALID;
            return;
        }
        board_.unmap(piece->address, piece->pages);
        *piece = {};
        r.value = 0;
    }

    void coherent(ll_message& r)
    {
        const usize pages = (usize{r.length} + LL_PAGE - 1) / LL_PAGE;
        const u64 limit = r.value;
        r.value = 0;
        auto* piece = memory_.take(pages);
        if (!piece)
        {
            r.status = LL_NO_MEMORY;
            return;
        }
        piece->memory = board_.allocate(pages, limit);
        const auto address = piece->memory ? arch::physical_address(piece->memory) : 0;
        if (!address || !board_.map(piece->address, address, pages, Access::data))
        {
            if (address)
            {
                board_.release(piece->memory, pages);
            }
            *piece = {};
            r.status = LL_NO_MEMORY;
            return;
        }
        r.value = address;
        r.auxiliary = piece->address;
    }

    void coherent_free(ll_message& r)
    {
        auto* piece = memory_.find(r.value);
        if (!piece)
        {
            r.status = LL_INVALID;
            return;
        }
        board_.unmap(piece->address, piece->pages);
        board_.release(piece->memory, piece->pages);
        *piece = {};
        r.value = 0;
    }

    void vectors(ll_message& r)
    {
        const u32 count = r.length, kinds = r.flags;
        r.length = r.flags = 0;
        if (count > LL_PCI_VECTORS_MAX || kinds > 7 || (!count && kinds) || (count && vectors_))
        {
            r.status = LL_INVALID;
            return;
        }
        if (!count)
        {
            r.status = result(board_.vectors(PciInterrupt::intx, 0));
            vectors_ = pending_ = 0;
            return;
        }
        r.status = LL_UNSUPPORTED;
        for (const auto& [bit, kind] :
             {std::pair{LL_PCI_MSIX, PciInterrupt::msix},
              std::pair{LL_PCI_MSI, PciInterrupt::msi},
              std::pair{LL_PCI_INTX, PciInterrupt::intx}})
        {
            const u32 granted = kind == PciInterrupt::msix ? count : 1;
            if ((kinds & bit) && (r.status = result(board_.vectors(kind, granted))) == LL_OK)
            {
                vectors_ = r.length = granted;
                r.flags = bit;
                return;
            }
        }
    }

    // The operations of every driver that programs a function.
    bool control(ll_message& r)
    {
        const bool plain = !r.offset && !r.length && !r.flags;
        switch (r.operation)
        {
            case LL_HELLO:
                return plain && !r.value && ll_pci_compatible(&header_, header_.target);
            case LL_CLOCK:
                r.value = board_.clock();
                r.auxiliary = board_.frequency();
                return plain;
            case LL_PCI_BAR:
                bar(r);
                return true;
            case LL_PCI_CONFIG:
                config(r);
                return true;
            case LL_PCI_MAP:
                map(r);
                return true;
            case LL_PCI_UNMAP:
                unmap(r);
                return plain;
            case LL_PCI_COHERENT:
                coherent(r);
                return true;
            case LL_PCI_COHERENT_FREE:
                coherent_free(r);
                return plain;
            case LL_PCI_VECTORS:
                vectors(r);
                return true;
            case LL_PCI_MASK:
                if (r.offset >= vectors_ || r.flags > 1)
                {
                    return false;
                }
                r.status = result(board_.mask(r.offset, r.flags == 1));
                return true;
            case LL_PCI_MASTER:
                if (r.flags > 1)
                {
                    return false;
                }
                r.status = result(board_.master(r.flags == 1));
                return true;
            case LL_PCI_RESET:
                r.status = vectors_ ? u32{LL_DENIED} : result(board_.reset());
                return plain;
            case LL_ARM:
                return plain && arm(r.value);
            default:
                return plain && common(r);
        }
    }

    using Base::board_;
    using Base::header_;
    using Base::id_;
    using Base::park;
    using Base::s_;
    using Base::token;

private:
    Addresses<32> registers_{LL_PCI_BAR_BASE, LL_PCI_BAR_PAGES};
    Addresses<128> memory_{LL_PCI_COHERENT_BASE, LL_PCI_COHERENT_PAGES};
    u32 vectors_{}, pending_{};
};

// A network card. Without LL_ETHERNET the driver serves nobody, as the fixture does.
template <class Board>
class PciFunction final : public FunctionSession<PciFunction<Board>, Board, PciStorage>
{
    using Base = FunctionSession<PciFunction<Board>, Board, PciStorage>;
    using Shared = typename Base::Base;
    friend Shared;
    friend Base;
    using Base::header_;
    using Base::id_;
    using Base::park;
    using Base::s_;
    static constexpr u16 minor = LL_PCI_MINOR;

public:
    PciFunction(Supervisor& owner, PciStorage& storage, Board& board, Port& port)
        : Base(owner, storage, board)
        , link_(port, storage.region)
    {
    }

    [[nodiscard]] const Ethernet& link() const
    {
        return link_;
    }

private:
    [[nodiscard]] bool broken() const
    {
        return link_.broken();
    }

    [[nodiscard]] bool news(ll_message& event) const
    {
        return link_.news(event);
    }

    [[nodiscard]] static constexpr bool takes(u32)
    {
        return false;
    }

    void close()
    {
        link_.close();
    }

    // How many frames the driver finished since the last wait. It copies a frame
    // out of the ring, so the kernel learns only here that the device sent it.
    bool completed(u64 total)
    {
        for (; completed_ != total; ++completed_)
        {
            if (!link_.port().complete())
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] u64 state() const
    {
        u64 config = u64{s_.region.link.up & 1u} << 48;
        for (usize i = 0; i < 6; ++i)
        {
            config |= u64{s_.region.link.mac[i]} << (8 * i);
        }
        return config;
    }

    bool dispatch(ll_message& r)
    {
        if (r.handle != this->token(1))
        {
            return false;
        }
        if (r.operation != LL_WAIT)
        {
            return this->control(r);
        }
        const bool ready = (header_.required & LL_ETHERNET) && s_.region.link.generation == id_;
        return !r.offset && !r.length && !r.flags && (ready || !link_.attached())
               && (!ready || link_.publish(id_, state())) && park() && completed(r.value);
    }

    Ethernet link_;
    u64 completed_{};
};
} // namespace ok::domain
