// ELF admission, the initial stack (argv/envp/auxv), image installation and exec.
#include "linux_rseq.hpp"
#include "ok/arch/direct.hpp"
#include "private.hpp"
#ifdef OK_KERNEL_FREESTANDING
#include "../../arch/user_clock_elf.hpp"
#endif

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
// The program table and interpreter path usually fit in the shared buffer.
// A concurrent loader or a larger ABI record takes a private run instead.
#ifdef OK_PRIVATE_PPC32_SIGNAL
// Pinned PPC musl debug files retain section tables after their debug data.
constexpr usize elf_buffer_bytes = 512 * 1024;
#else
constexpr usize elf_buffer_bytes = 128 * 1024;
#endif
constexpr usize image_batch_pages = 16;

struct ElfBuffer
{
    std::atomic_flag claimed{};
    std::array<std::byte, elf_buffer_bytes> bytes{};
};

constinit ElfBuffer elf_buffer{};

class ElfPrefix final : private NonCopyable
{
public:
    static constexpr usize initial_bytes = 256;
    static constexpr usize max_bytes = 16 * 1024 * 1024;
    ElfPrefix() = default;

    ~ElfPrefix()
    {
        release();
    }

    // Immutable archive bytes stay valid through admission and all later faults.
    void borrow(std::span<const std::byte> bytes)
    {
        archive_ = bytes;
    }

    [[nodiscard]] std::span<const std::byte> archive() const
    {
        return archive_;
    }

    [[nodiscard]] const std::byte* data() const
    {
        return archive_.empty() ? storage() : archive_.data();
    }

    [[nodiscard]] usize size() const
    {
        return size_;
    }

    [[nodiscard]] std::span<const std::byte> bytes() const
    {
        return {data(), size_};
    }

    // Gives the storage back; data() is empty afterwards.
    void release()
    {
        if (run_)
        {
            static_cast<void>(page_pool.release_object_run(run_, pages_));
        }
        if (buffered_)
        {
            elf_buffer.claimed.clear(std::memory_order_release);
        }
        archive_ = {};
        run_ = 0;
        pages_ = size_ = 0;
        buffered_ = false;
    }

    [[nodiscard]] Status read(fs::Node& node, usize size)
    {
        if (size > max_bytes)
        {
            return Status::no_memory("ELF metadata prefix exceeds the admission bound");
        }
        if (!archive_.empty())
        {
            if (size > archive_.size())
            {
                return Status::invalid_argument("ELF prefix exceeds archive member");
            }
            if (size > size_)
            {
                size_ = size;
            }
            return {};
        }
        if (size > capacity())
        {
            if (!run_ && !buffered_ && size <= elf_buffer_bytes
                && !elf_buffer.claimed.test_and_set(std::memory_order_acquire))
            {
                buffered_ = true;
            }
            else
            {
                if (auto status = activate_pool(); !status)
                {
                    return status;
                }
                const usize pages = (size + hw::page_size - 1) / hw::page_size;
                auto run = page_pool.allocate_object_run(pages, hw::page_size, false);
                if (!run)
                {
                    return run.status();
                }
                const auto saved = size_;
                if (saved)
                {
                    copy_bytes(reinterpret_cast<void*>(run.value()), data(), saved);
                }
                release();
                run_ = run.value();
                pages_ = pages;
                size_ = saved;
            }
        }
        while (size_ < size)
        {
            smp::rcu_checkpoint();
            constexpr usize limit = image_batch_pages * hw::page_size;
            std::span part{storage() + size_, size - size_ < limit ? size - size_ : limit};
            if (auto status = node.read_image(size_, {&part, 1}); !status)
            {
                return status;
            }
#ifdef OK_PROCESS_COST_MODEL
            process_cost.image_bytes += part.size();
#endif
            size_ += part.size();
        }
        return Status::success();
    }

private:
    [[nodiscard]] std::byte* storage() const
    {
        return buffered_ ? elf_buffer.bytes.data() : reinterpret_cast<std::byte*>(run_);
    }

    [[nodiscard]] usize capacity() const
    {
        return buffered_ ? elf_buffer_bytes : pages_ * hw::page_size;
    }

    std::span<const std::byte> archive_{};
    uptr run_{};
    usize pages_{}, size_{};
    bool buffered_{};
};

// Size the reads only. The ELF parsers still admit the resulting prefix.
Status read_program_headers(ElfPrefix& prefix, fs::Node& node, usize file_bytes, bool interpreter, bool& dynamic)
{
    const usize limit = interpreter ? LinuxDynamicExec::max_prefix_bytes : elf_buffer_bytes;
    const usize bound = file_bytes < limit ? file_bytes : limit;
    if (auto status = prefix.read(node, bound < ElfPrefix::initial_bytes ? bound : ElfPrefix::initial_bytes); !status)
    {
        return status;
    }
    constexpr bool big = __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__;
    constexpr bool wide = sizeof(uptr) == 8;
    auto read = [&](usize at, usize width)
    {
        u64 value = 0;
        for (usize i = 0; i < width; ++i)
        {
            value |= static_cast<u64>(std::to_integer<u8>(prefix.data()[at + i])) << ((big ? width - 1 - i : i) * 8);
        }
        return value;
    };
    if (prefix.size() < (wide ? 64u : 52u) || read(0, 1) != 0x7f || read(1, 1) != 'E' || read(2, 1) != 'L'
        || read(3, 1) != 'F' || read(4, 1) != (wide ? 2u : 1u) || read(5, 1) != (big ? 2u : 1u))
    {
        return {};
    }
    dynamic = read(16, 2) == 3;
    const u64 table = read(wide ? 32 : 28, wide ? 8 : 4), entry = read(wide ? 54 : 42, 2);
    const u64 count = read(wide ? 56 : 44, 2);
    if (entry < (wide ? 56u : 32u) || table > bound || count > (bound - table) / entry)
    {
        return {};
    }
    if (auto status = prefix.read(node, static_cast<usize>(table + count * entry)); !status)
    {
        return status;
    }
    usize required = prefix.size();
    for (u64 i = 0; i < count; ++i)
    {
        const auto at = static_cast<usize>(table + i * entry);
        const auto type = read(at, 4);
        dynamic |= type == 2 || type == 3;
        if (type == 3 && !interpreter)
        {
            const auto offset = read(at + (wide ? 8 : 4), wide ? 8 : 4);
            const auto length = read(at + (wide ? 32 : 16), wide ? 8 : 4);
            if (length <= LinuxDynamicExec::max_interpreter_bytes && offset <= bound && length <= bound - offset
                && offset + length <= LinuxDynamicExec::max_prefix_bytes && offset + length > required)
            {
                required = static_cast<usize>(offset + length);
            }
        }
    }
    return prefix.read(node, required);
}

// The prefix the configured architecture's admission still needs, if more.
usize admission_prefix(
    [[maybe_unused]] std::span<const std::byte> bytes,
    [[maybe_unused]] usize file_bytes,
    [[maybe_unused]] bool dynamic,
    [[maybe_unused]] bool interpreter
)
{
    usize required = 0;
    [[maybe_unused]] auto need = [&](usize bytes_needed)
    {
        if (bytes_needed > required)
        {
            required = bytes_needed;
        }
    };
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    need(
        ::ok::user::mips64_n64_elf_admission::admit(
            bytes,
            file_bytes,
            interpreter ? ::ok::user::mips64_n64_elf_admission::Linkage::interpreter
            : dynamic   ? ::ok::user::mips64_n64_elf_admission::Linkage::dynamic_executable
                        : ::ok::user::mips64_n64_elf_admission::Linkage::static_executable
        )
            .required_prefix_bytes
    );
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
    need(
        ::ok::user::mips_o32_elf_admission::admit(
            bytes,
            file_bytes,
            interpreter ? ::ok::user::mips_o32_elf_admission::Linkage::interpreter
            : dynamic   ? ::ok::user::mips_o32_elf_admission::Linkage::dynamic_executable
                        : ::ok::user::mips_o32_elf_admission::Linkage::static_executable
        )
            .required_prefix_bytes
    );
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
    if (!interpreter && bytes.size() > 7)
    {
        need(
            ppc32_elf_admission::admit(
                bytes,
                file_bytes,
                dynamic || std::to_integer<u8>(bytes[7]) == 3 ? ppc32_elf_admission::Personality::linux_user
                                                              : ppc32_elf_admission::Personality::native_os,
                ppc32_elf_admission::RuntimeProfile::e500v2_scalar_soft_float,
                dynamic ? ppc32_elf_admission::Linkage::dynamic_executable
                        : ppc32_elf_admission::Linkage::static_executable
            )
                .required_prefix_bytes
        );
    }
#endif
    return required;
}

Status read_admission(ElfPrefix& prefix, fs::Node& node, usize file_bytes, bool interpreter, bool& dynamic)
{
    if (auto status = read_program_headers(prefix, node, file_bytes, interpreter, dynamic); !status)
    {
        return status;
    }
    // Each grown prefix can expose one further record (section names, then
    // attributes), so a few rounds cover every bounded admission.
    for (usize round = 0; round < 4; ++round)
    {
        const usize required = admission_prefix(prefix.bytes(), file_bytes, dynamic, interpreter);
        if (required <= prefix.size() || required > file_bytes
            || (interpreter && required > LinuxDynamicExec::max_prefix_bytes))
        {
            break;
        }
        if (auto status = prefix.read(node, required); !status.ok())
        {
            return status;
        }
    }
    return {};
}
} // namespace

// Exec argument and environment strings. Small sets live inline, as the
// former fixed arrays did; larger ones move to one kernel object run sized to
// them and released with the object. As on Linux, each string with its NUL is
// at most MAX_ARG_STRLEN and the whole set at most ARG_MAX; beyond that execve
// fails with E2BIG.
class Arguments final : private NonCopyable
{
public:
    static constexpr usize max_string_bytes = 32 * hw::page_size;
    static constexpr usize max_total_bytes = 64 * hw::page_size;
    static constexpr usize max_strings = 4096;

    Arguments() = default;

    Arguments(Arguments&& other) noexcept
        : run_(std::exchange(other.run_, 0))
        , pages_(std::exchange(other.pages_, 0))
        , capacity_(std::exchange(other.capacity_, inline_capacity))
        , string_capacity_(std::exchange(other.string_capacity_, inline_string_capacity))
        , argc_(std::exchange(other.argc_, 0))
        , envc_(std::exchange(other.envc_, 0))
        , used_(std::exchange(other.used_, 0))
    {
        if (!run_)
        {
            copy_bytes(entries(false), other.entries(false), argc_ * sizeof(Entry));
            copy_bytes(entries(true), other.entries(true), envc_ * sizeof(Entry));
            copy_bytes(strings(), other.strings(), used_);
        }
    }

    Arguments& operator=(Arguments&&) = delete;

    ~Arguments()
    {
        if (run_)
        {
            static_cast<void>(page_pool.release_object_run(run_, pages_));
        }
    }

    [[nodiscard]] Status push_argv(std::string_view text)
    {
        return insert(text, false, argc_);
    }

    [[nodiscard]] Status push_envp(std::string_view text)
    {
        return insert(text, true, envc_);
    }

    // A #! script runs as its interpreter with the script path before its own arguments.
    [[nodiscard]] Status prepend_argv(std::string_view text)
    {
        return insert(text, false, 0);
    }

    [[nodiscard]] Status replace_argv(usize index, std::string_view text)
    {
        if (index >= argc_)
        {
            return Status::invalid_argument("exec argument index");
        }
        if (auto status = insert(text, false, index); !status)
        {
            return status;
        }
        auto* list = entries(false);
        for (usize i = index + 1; i + 1 < argc_; ++i)
        {
            list[i] = list[i + 1];
        }
        --argc_;
        return Status::success();
    }

    [[nodiscard]] usize argc() const
    {
        return argc_;
    }

    [[nodiscard]] usize envc() const
    {
        return envc_;
    }

    [[nodiscard]] std::string_view argv(usize index) const
    {
        return view(entries(false)[index]);
    }

    // As on Linux the strings and their pointers get a quarter of the stack
    // limit, but never less than 128 KiB.
    [[nodiscard]] bool fit(u64 stack_limit) const
    {
        constexpr u64 least = 128 * 1024;
        const u64 budget = stack_limit / 4 > least ? stack_limit / 4 : least;
        return string_bytes() + (argc_ + envc_) * sizeof(uptr) <= budget;
    }

    // The strings in order with their NULs, cut at `out`: /proc/PID/cmdline.
    [[nodiscard]] std::string_view command_line(std::span<char> out) const
    {
        usize size = 0;
        for (usize i = 0; i < argc_; ++i)
        {
            for (const char value : argv(i))
            {
                if (size < out.size())
                {
                    out[size++] = value;
                }
            }
            if (size < out.size())
            {
                out[size++] = '\0';
            }
        }
        return {out.data(), size};
    }

    [[nodiscard]] std::string_view envp(usize index) const
    {
        return view(entries(true)[index]);
    }

    // String bytes including each NUL, as they are copied to the new stack.
    [[nodiscard]] usize string_bytes() const
    {
        usize bytes = 0;
        for (usize i = 0; i < argc_; ++i)
        {
            bytes += entries(false)[i].size + 1;
        }
        for (usize i = 0; i < envc_; ++i)
        {
            bytes += entries(true)[i].size + 1;
        }
        return bytes;
    }

private:
    struct Entry
    {
        u32 offset{}, size{};
    };

    // Region layout: argv entries, envp entries (capacity_ each), then strings.
    static constexpr usize inline_capacity = 64;
    static constexpr usize inline_string_capacity = 4096 - 2 * inline_capacity * sizeof(Entry);

    [[nodiscard]] std::byte* base() const
    {
        return run_ ? reinterpret_cast<std::byte*>(run_) : const_cast<std::byte*>(inline_.data());
    }

    [[nodiscard]] Entry* entries(bool environment) const
    {
        return reinterpret_cast<Entry*>(base()) + (environment ? capacity_ : 0);
    }

    [[nodiscard]] char* strings() const
    {
        return reinterpret_cast<char*>(base() + 2 * capacity_ * sizeof(Entry));
    }

    [[nodiscard]] std::string_view view(Entry entry) const
    {
        return {strings() + entry.offset, entry.size};
    }

    [[nodiscard]] Status insert(std::string_view text, bool environment, usize at)
    {
        auto bytes = reserve(text.size(), environment, at);
        if (!bytes)
        {
            return bytes.status();
        }
        for (usize i = 0; i < text.size(); ++i)
        {
            bytes.value()[i] = text[i];
        }
        return Status::success();
    }

    // A new entry of `length` bytes plus its NUL; the caller fills the bytes.
    [[nodiscard]] Result<char*> reserve(usize length, bool environment, usize at)
    {
        auto& count = environment ? envc_ : argc_;
        if (length + 1 > max_string_bytes || count == max_strings / 2 || used_ + length + 1 > max_total_bytes)
        {
            return Status::argument_list_too_long("exec arguments exceed ARG_MAX");
        }
        if (count == capacity_ || used_ + length + 1 > string_capacity_)
        {
            if (auto status = grow(count == capacity_ ? 2 * capacity_ : capacity_, used_ + length + 1); !status)
            {
                return status;
            }
        }
        char* bytes = strings() + used_;
        bytes[length] = 0;
        auto* list = entries(environment);
        for (usize i = count; i > at; --i)
        {
            list[i] = list[i - 1];
        }
        list[at] = {static_cast<u32>(used_), static_cast<u32>(length)};
        ++count;
        used_ += length + 1;
        return bytes;
    }

    friend Status argument_from_user(const hw::AddressSpace&, uptr, Arguments&, bool);

    // Entry vectors double up to max_strings / 2; string space doubles up to ARG_MAX.
    [[nodiscard]] Status grow(usize capacity, usize string_bytes)
    {
        if (string_bytes <= string_capacity_)
        {
            string_bytes = string_capacity_;
        }
        else if (string_bytes < 2 * string_capacity_)
        {
            string_bytes = 2 * string_capacity_ < max_total_bytes ? 2 * string_capacity_ : max_total_bytes;
        }
        const usize bytes = 2 * capacity * sizeof(Entry) + string_bytes;
        const usize pages = (bytes + hw::page_size - 1) / hw::page_size;
        if (auto status = activate_pool(); !status)
        {
            return status;
        }
        auto run = page_pool.allocate_object_run(pages, hw::page_size, false);
        if (!run)
        {
            return run.status();
        }
        auto* target = reinterpret_cast<std::byte*>(run.value());
        copy_bytes(target, entries(false), argc_ * sizeof(Entry));
        copy_bytes(target + capacity * sizeof(Entry), entries(true), envc_ * sizeof(Entry));
        copy_bytes(target + 2 * capacity * sizeof(Entry), strings(), used_);
        if (run_)
        {
            static_cast<void>(page_pool.release_object_run(run_, pages_));
        }
        run_ = run.value();
        pages_ = pages;
        capacity_ = capacity;
        string_capacity_ = pages * hw::page_size - 2 * capacity * sizeof(Entry);
        return Status::success();
    }

    alignas(alignof(Entry)) std::array<std::byte, 4096> inline_;
    uptr run_{};
    usize pages_{}, capacity_{inline_capacity}, string_capacity_{inline_string_capacity};
    usize argc_{}, envc_{}, used_{};
};

// A local loaded image must reserve failure retention before it acquires any
// pages. Publishing its complete directory into this cell is infallible; a
// failed backend or frame retirement cannot leave a local metadata destructor
// holding the last record of a live translation or exact data-page owner.
class ImageRetirementReservation final : private NonCopyable
{
public:
    ImageRetirementReservation(const ImageRetirementReservation&) = delete;
    ImageRetirementReservation& operator=(const ImageRetirementReservation&) = delete;
    ImageRetirementReservation& operator=(ImageRetirementReservation&&) = delete;

    ImageRetirementReservation(ImageRetirementReservation&& other) noexcept
        : saved_(std::exchange(other.saved_, nullptr))
    {
    }

    ~ImageRetirementReservation()
    {
        cancel();
    }

    [[nodiscard]] static Result<ImageRetirementReservation> reserve()
    {
        if (auto* saved = reserve_quarantine())
        {
            return ImageRetirementReservation{*saved};
        }
        return Status::no_memory("native image retirement bookkeeping is full");
    }

    [[nodiscard]] bool active() const
    {
        return saved_ != nullptr;
    }

    void cancel()
    {
        if (saved_)
        {
            cancel_quarantine(*saved_);
        }
        saved_ = nullptr;
    }

    Status retire(hw::AddressSpace& space, Pages& pages)
    {
        return transfer(space, pages, true);
    }

    Status retain(hw::AddressSpace& space, Pages& pages)
    {
        return transfer(space, pages, false);
    }

private:
    explicit ImageRetirementReservation(QuarantinedSpace& saved)
        : saved_(&saved)
    {
    }

    Status transfer(hw::AddressSpace& space, Pages& pages, bool destroy_table)
    {
        if (!saved_ || !saved_->reserved || saved_->used)
        {
            // Continuing would let the caller destroy the only metadata for a
            // live image. Move-only, serialized reservation ownership excludes
            // this breach; fail stopped if the invariant is ever violated.
            runtime_failure = Status::fault("native image retirement lost its reservation");
            __builtin_trap();
        }
        auto& saved = *std::exchange(saved_, nullptr);
        saved.pages = std::move(pages);
        const auto table = std::exchange(space, {});
        saved.pinned_count = 0;
        // The slot stays claimed by this CPU until the transfer ends.
        publish_quarantine(saved, table, table.root == 0, table.root == 0);
        const auto result = transfer_claimed(saved, table, destroy_table);
        unclaim_quarantine(saved);
        return result;
    }

    // The caller claimed `saved`, which names `table`.
    static Status transfer_claimed(QuarantinedSpace& saved, hw::AddressSpace table, bool destroy_table)
    {
        if (auto status = validate_page_owners(saved.pages); !status)
        {
            saved.reset(QuarantinedSpace::Ownership::pending);
            return status;
        }
        Status result{};
        bool retired = table.root == 0;
        if (!retired && destroy_table)
        {
            // Destroyed outside mm_retire_lock: quiesce_root may wait here.
            result = hw::destroy_space(table);
            retired = result.ok();
            if (retired)
            {
                set_quarantine_state(saved, true, true);
            }
        }
        if (retired)
        {
            return retire_validated_pages(saved);
        }
        saved.reset(QuarantinedSpace::Ownership::pending);
        for (usize index = 0; index < saved.pages.size(); ++index)
        {
            smp::rcu_checkpoint();
            if (saved.pages[index].reservation())
            {
                continue;
            }
            const auto* frame = owned_frame(saved.pages, saved.pages[index]);
            if (!frame)
            {
                return Status::fault("native image pin lost exact owner token");
            }
            if (auto status = page_pool.pin(*frame); !status)
            {
                return status;
            }
            saved.pin_held(index) = true;
            ++saved.pinned_count;
        }
        set_quarantine_state(saved, false, true);
        if (!destroy_table)
        {
            return Status::success();
        }
        const auto discharged = discharge_quarantine(saved);
        return !result ? result : discharged;
    }

    QuarantinedSpace* saved_{};
};

struct Image
{
    explicit Image(ImageRetirementReservation owner)
        : retirement(std::move(owner))
    {
    }

    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    Image& operator=(Image&&) = delete;

    Image(Image&& other) noexcept
        : retirement(std::move(other.retirement))
        , pages(std::move(other.pages))
        , space(std::exchange(other.space, {}))
        , frames(other.frames)
    {
#ifdef OK_PRIVATE_PPC32_SIGNAL
        signal_image = other.signal_image;
#endif
        personality = other.personality;
        frame = other.frame;
        memory = std::move(other.memory);
        program_break = other.program_break;
        vectors = other.vectors;
        stack_begin = other.stack_begin;
        stack_end = other.stack_end;
    }

    ~Image()
    {
        if (retirement.active())
        {
            static_cast<void>(retire());
        }
    }

    Status retire()
    {
        const auto status = retirement.retire(space, pages);
        if (!status)
        {
            runtime_failure = status;
        }
        return status;
    }

    Status retain_for_diagnosis()
    {
        const auto status = retirement.retain(space, pages);
        if (!status)
        {
            runtime_failure = status;
        }
        return status;
    }

    ImageRetirementReservation retirement;
#ifdef OK_PRIVATE_PPC32_SIGNAL
    Ppc32ImageAdmission signal_image{};
#endif
    Personality personality{Personality::native};
    Pages pages;
    hw::AddressSpace space;
    ImageFrames frames;
    hw::UserFrame frame;
    sched::MemoryMap memory{&page_pool};
    uptr program_break{hw::user_begin};
    uptr stack_begin{}, stack_end{};
    sched::ExecVectors vectors{};
};

namespace
{
struct Executable
{
    std::optional<fs::PathReference> reference;
    fs::Metadata metadata{};
    ElfPrefix prefix;
    PathString location;

    Status open(Kernel& kernel, std::string_view path, i32 dirfd = posix::at_FDCWD, u32 flags = 0, bool by_fd = false)
    {
        // Keep the final interpreter path separate from AT_EXECFN and argv.
        location.clear();
        auto resolved = [&]() -> Result<fs::PathReference>
        {
            if (!by_fd)
            {
                return kernel.posix().resolve_node(
                    dirfd,
                    path,
                    flags & posix::at_SYMLINK_NOFOLLOW ? fs::FinalComponent::no_follow : fs::FinalComponent::follow
                );
            }
            const auto pin = kernel.posix().pin(dirfd);
            if (!pin)
            {
                return Status::bad_descriptor("exec descriptor closed");
            }
            static_cast<void>(location.assign(pin->open_path()));
            return fs::PathReference::retain({pin->node, pin->mount_id});
        }();
        if (!resolved)
        {
            return resolved.status();
        }
        if (!by_fd && !path.starts_with('/'))
        {
            if (dirfd == posix::at_FDCWD)
            {
                if (auto cwd = kernel.posix().current_directory(); cwd)
                {
                    location = std::move(cwd.value());
                }
            }
            else if (auto directory = kernel.posix().pin(dirfd); directory)
            {
                static_cast<void>(location.assign(directory->open_path()));
            }
            if (!location.view().starts_with('/') || (!(location == "/") && !location.append('/'))
                || !location.append(path))
            {
                location.clear();
            }
        }
        auto queried = resolved.value().node()->query_metadata();
        if (!queried)
        {
            return queried.status();
        }
        metadata = queried.value();
        if (metadata.type == fs::NodeType::symlink && (flags & posix::at_SYMLINK_NOFOLLOW))
        {
            return Status::too_many_symlinks("exec link");
        }
        if (metadata.type != fs::NodeType::regular || (metadata.mode & 0111u) == 0)
        {
            return Status::denied("file is not executable");
        }
        if (auto status = fs::require_access(metadata, kernel.posix().credentials(), fs::access_execute); !status)
        {
            return status;
        }
        const auto archive = kernel.vfs().archive_bytes(resolved.value().node(), linked_archive);
        if (archive.size() == metadata.size)
        {
            prefix.borrow(archive);
        }
        reference.emplace(std::move(resolved.value()));
        return {};
    }
};

// Only the unpublished image owns these frames. A failed batch cannot reach create_space.
Status populate_segment(
    Pages& pages,
    fs::Node& source,
    std::span<const std::byte> prefix,
    std::span<const std::byte> archive,
    uptr begin,
    uptr end,
    uptr address,
    usize offset,
    usize file_size,
    u8 flags
)
{
    if (!(flags & hw::page_write) && !archive.empty() && offset <= archive.size()
        && file_size <= archive.size() - offset)
    {
        const usize start = address - begin;
        const usize count = file_size ? (start + file_size + hw::page_size - 1) / hw::page_size : 0;
        if (count)
        {
            if (auto status = reserve_pages(
                    pages,
                    begin,
                    count,
                    hw::PageMapping::demand_image | flags,
                    archive.subspan(offset, file_size),
                    start
                );
                !status)
            {
                return status;
            }
            begin += count * hw::page_size;
        }
        return begin == end
                   ? Status{}
                   : reserve_pages(pages, begin, (end - begin) / hw::page_size, hw::PageMapping::demand_zero | flags);
    }
    std::array<std::span<std::byte>, image_batch_pages> batch;
    usize count = 0;
    usize next = offset;
    for (uptr page = begin; page < end; page += hw::page_size)
    {
        // Whole BSS pages have no file snapshot to preserve.
        if (!file_size)
        {
            return reserve_pages(pages, page, (end - page) / hw::page_size, hw::PageMapping::demand_zero | flags);
        }
        smp::rcu_checkpoint();
        std::span<std::byte> bytes;
        if (auto status = allocate(pages, page, flags, false, &bytes); !status)
        {
            return status;
        }
        const usize first = page < address ? address - page : 0;
        const usize available = hw::page_size - first;
        const usize take = file_size < available ? file_size : available;
        __builtin_memset(bytes.data(), 0, first);
        __builtin_memset(bytes.data() + first + take, 0, available - take);
        auto target = bytes.subspan(first, take);
        if (offset < prefix.size() && take)
        {
            const auto left = prefix.size() - offset;
            const auto cached = left < take ? left : take;
            copy_bytes(target.data(), prefix.data() + offset, cached);
            target = target.subspan(cached);
        }
        offset += take;
        file_size -= take;
        if (!target.empty())
        {
            if (!count)
            {
                next = offset - target.size();
            }
            batch[count++] = target;
        }
        if (count && (count == batch.size() || !file_size))
        {
            auto parts = std::span{batch}.first(count);
            smp::rcu_checkpoint();
#ifdef OK_PROCESS_COST_MODEL
            for (auto part : parts)
            {
                process_cost.image_bytes += part.size();
            }
#endif
            if (auto status = source.read_image(next, parts); !status)
            {
                for (auto part : parts)
                {
                    for (auto& byte : part)
                    {
                        byte = {};
                    }
                }
                return status;
            }
            count = 0;
        }
    }
    return {};
}

Result<Image> load(Kernel& kernel, std::string_view path, const Arguments& args, Executable& input)
{
    auto* node = input.reference->node();
    const auto& metadata = input.metadata;
    auto& prefix = input.prefix;
    bool dynamic_linkage{};
    if (auto status = read_admission(prefix, *node, metadata.size, false, dynamic_linkage); !status)
    {
        return status;
    }
    const usize prefix_size = prefix.size();
    const auto* image_bytes = prefix.data();
    constexpr u8 native_encoding = __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ ? 2 : 1;
    if (metadata.size < 4 || image_bytes[0] != std::byte{0x7f} || image_bytes[1] != std::byte{'E'}
        || image_bytes[2] != std::byte{'L'} || image_bytes[3] != std::byte{'F'})
    {
        return Status::exec_format("not an ELF executable");
    }
    if (metadata.size < 16 || std::to_integer<u8>(image_bytes[4]) != (sizeof(uptr) == 8 ? 2 : 1)
        || std::to_integer<u8>(image_bytes[5]) != native_encoding)
    {
        return Status::invalid_argument("ELF class or byte order does not match the native ABI");
    }
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    if (!::ok::user::mips64_n64_elf_admission::admit(
            {image_bytes, prefix_size},
            metadata.size,
            dynamic_linkage ? ::ok::user::mips64_n64_elf_admission::Linkage::dynamic_executable
                            : ::ok::user::mips64_n64_elf_admission::Linkage::static_executable
        ))
    {
        return Status::unsupported("private n64 signal ELF profile is not admitted");
    }
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
    if (!::ok::user::mips_o32_elf_admission::admit(
             {image_bytes, prefix_size},
             metadata.size,
             dynamic_linkage ? ::ok::user::mips_o32_elf_admission::Linkage::dynamic_executable
                             : ::ok::user::mips_o32_elf_admission::Linkage::static_executable
        )
             .ok())
    {
        return Status::unsupported("private MIPS signal ELF profile is not admitted");
    }
#endif
    auto retained = ImageRetirementReservation::reserve();
    if (!retained)
    {
        return retained.status();
    }
    Image image{std::move(retained.value())};
    lu::ExecMetadata linux_metadata{};
    // A dynamic Linux image runs its PT_INTERP loader, mapped at its own
    // bias; an ET_DYN main program is mapped at a second one. Both are fixed
    // qualification addresses inside every profile's user window, clear of
    // the stack and of the first-fit mmap area's start (no ASLR claim).
    constexpr uptr dynamic_main_bias = hw::layout_base + 0x02000000;
    constexpr uptr dynamic_interpreter_bias = hw::layout_base + 0x20000000;
    uptr interpreter_entry = 0;
    uptr main_bias = 0;
    PathString interpreter_path;
    const auto osabi = std::to_integer<u8>(image_bytes[7]);
    // Both Linux inspectors already run the architecture's ELF loader.
    auto elf = [&]() -> Result<sched::LoadedElf>
    {
        // The native ABI reserves static System V ET_EXEC. Never retry a
        // failed dynamic admission as native, even for a malformed PT_INTERP.
        if (osabi == 0 && !dynamic_linkage)
        {
            return sched::ElfLoader{}.load_prefix(prefix.bytes(), metadata.size, kernel.arch().architecture());
        }
        if ((osabi != 0 && osabi != 3) || LinuxExec::architecture != kernel.arch().architecture())
        {
            return Status::unsupported("unsupported ELF syscall personality");
        }
        constexpr u8 abi_version =
            LinuxExec::architecture == arch::Architecture::mips || LinuxExec::architecture == arch::Architecture::mips64
                ? 1
                : 0;
        if (std::to_integer<u8>(image_bytes[8]) != (osabi == 0 ? 0 : abi_version))
        {
            return Status::unsupported("Linux ELF ABI version differs from configured profile");
        }
        image.personality = Personality::linux;
        const usize linux_prefix =
            prefix_size < LinuxExec::max_prefix_bytes ? prefix_size : LinuxExec::max_prefix_bytes;
        if (!dynamic_linkage)
        {
            auto inspected = LinuxExec::inspect({image_bytes, linux_prefix}, metadata.size);
            if (!inspected)
            {
                return inspected.status();
            }
            linux_metadata = inspected.value().metadata;
            return std::move(inspected.value().loaded);
        }
        auto inspected = LinuxDynamicExec::inspect({image_bytes, linux_prefix}, metadata.size, lu::DynamicRole::main);
        if (!inspected)
        {
            return inspected.status();
        }
        if (auto status = interpreter_path.assign(
                LinuxDynamicExec::interpreter_path({image_bytes, linux_prefix}, inspected.value())
            );
            !status)
        {
            return status;
        }
        main_bias = inspected.value().position_independent ? dynamic_main_bias : 0;
        linux_metadata = inspected.value().metadata;
        if (linux_metadata.program_headers > ~uptr{0} - main_bias || linux_metadata.entry > ~uptr{0} - main_bias)
        {
            return Status::overflow("dynamic main metadata relocation wraps");
        }
        linux_metadata.program_headers += main_bias;
        linux_metadata.entry += main_bias;
        return std::move(inspected.value().loaded);
    }();
    if (!elf)
    {
        return elf.status();
    }
    if (image.personality == Personality::native && !elf.value().static_executable)
    {
        return Status::unsupported("native dynamic ELF images are unsupported");
    }
#ifdef OK_PRIVATE_PPC32_SIGNAL
    image.signal_image = Ppc32ImageAdmission::inspect(
        private_ppc_backend::capability(),
        {image_bytes, prefix_size},
        metadata.size,
        image.personality == Personality::linux ? ppc32_elf_admission::Personality::linux_user
                                                : ppc32_elf_admission::Personality::native_os,
        ppc32_elf_admission::RuntimeProfile::e500v2_scalar_soft_float,
        dynamic_linkage ? ppc32_elf_admission::Linkage::dynamic_executable
                        : ppc32_elf_admission::Linkage::static_executable
    );
    if (!image.signal_image.valid(private_ppc_backend::capability()))
    {
        return Status::unsupported("private PPC ELF profile is not admitted");
    }
#endif
    auto fail = [&](Status status) -> Result<Image> { return status; };
    constexpr uptr stack_top = hw::user_end - 0x100000;
    // Arguments up to 16 KiB share the 64 KiB initial stack, as before; larger
    // ones get their own pages above it.
    const usize string_bytes = args.string_bytes();
    const usize argument_bytes = string_bytes + (args.argc() + args.envc() + 3) * sizeof(uptr);
    const usize stack_size =
        16 * hw::page_size
        + (argument_bytes > 4 * hw::page_size ? (argument_bytes + hw::page_size - 1) & ~(hw::page_size - 1) : 0);
    auto map_loaded = [&](const sched::LoadedElf& loaded,
                          fs::Node* source,
                          const ElfPrefix& head,
                          usize file_size,
                          uptr bias,
                          bool main_program,
                          const std::optional<lu::TlsTemplate>& tls) -> Status
    {
        bool entry_executable = false;
        const uptr load_limit = stack_top - stack_size - hw::page_size;
        if (loaded.entry > ~uptr{0} - bias)
        {
            return Status::overflow("ELF entry relocation wraps");
        }
        const uptr entry = loaded.entry + bias;
        for (const auto& segment : loaded.segments)
        {
            if (segment.memory_size == 0)
            {
                continue;
            }
            if (segment.virtual_address > ~uptr{0} - bias)
            {
                return Status::overflow("ELF segment relocation wraps");
            }
            const uptr address = segment.virtual_address + bias;
            if (address < hw::user_begin || address >= load_limit || segment.memory_size > load_limit - address
                || segment.file_offset > file_size || segment.file_size > file_size - segment.file_offset)
            {
                return Status::invalid_argument("ELF segment outside user window");
            }
            u8 flags = hw::page_read;
            if (segment.permissions & memory::page_write)
            {
                flags |= hw::page_write;
            }
            if (segment.permissions & memory::page_execute)
            {
                flags |= hw::page_execute;
            }
            if ((flags & (hw::page_write | hw::page_execute)) == (hw::page_write | hw::page_execute))
            {
                return Status::denied("writable executable pages are forbidden");
            }
            if ((flags & hw::page_execute) && entry >= address && entry - address < segment.memory_size)
            {
                entry_executable = true;
            }
            const uptr begin = address & ~(hw::page_size - 1);
            const uptr end = (address + segment.memory_size + hw::page_size - 1) & ~(hw::page_size - 1);
            if (main_program && end > image.program_break)
            {
                image.program_break = end;
            }
            if (auto status = image.memory.add_area({begin, end - begin, memory::page_user | flags}); !status.ok())
            {
                return status;
            }
            if (auto status = populate_segment(
                    image.pages,
                    *source,
                    head.bytes(),
                    head.archive(),
                    begin,
                    end,
                    address,
                    segment.file_offset,
                    segment.file_size,
                    flags
                );
                !status)
            {
                return status;
            }
        }
        if (!entry_executable)
        {
            return Status::invalid_argument("ELF entry is not executable");
        }
        if (auto status = prepare_image_range(image.pages, entry, 1); !status)
        {
            return status;
        }
        // User space establishes TP. Only the initialized template is file-backed.
        if (tls && tls->file_size)
        {
            return prepare_image_range(image.pages, bias + tls->virtual_address, tls->file_size);
        }
        return {};
    };
    if (auto status = map_loaded(elf.value(), node, prefix, metadata.size, main_bias, true, linux_metadata.tls);
        !status.ok())
    {
        return fail(status);
    }
    if (!interpreter_path.empty())
    {
        Executable interpreter;
        if (auto status = interpreter.open(kernel, interpreter_path.view()); !status)
        {
            return fail(status);
        }
        auto* interpreter_node = interpreter.reference->node();
        const auto& interpreter_metadata = interpreter.metadata;
        // The image's own prefix is read no more; its storage (usually the
        // static buffer) takes the interpreter's.
        prefix.release();
        auto& interpreter_bytes = interpreter.prefix;
        bool interpreter_dynamic{};
        if (auto status = read_admission(
                interpreter_bytes,
                *interpreter_node,
                interpreter_metadata.size,
                true,
                interpreter_dynamic
            );
            !status.ok())
        {
            return fail(
                status.code() == StatusCode::invalid_argument
                    ? Status::invalid_argument("truncated ELF interpreter prefix")
                    : status
            );
        }
        auto inspected = LinuxDynamicExec::inspect(
            interpreter_bytes.bytes(),
            interpreter_metadata.size,
            lu::DynamicRole::interpreter
        );
        if (!inspected)
        {
            return fail(inspected.status());
        }
        // The interpreter's ABI-flags record must match the private MIPS
        // profile too. (The PPC attribute proof covers the main program only:
        // a shared libc's section table lies past any bounded prefix.)
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
        if (!::ok::user::mips64_n64_elf_admission::admit(
                interpreter_bytes.bytes(),
                interpreter_metadata.size,
                ::ok::user::mips64_n64_elf_admission::Linkage::interpreter
            ))
        {
            return fail(Status::unsupported("private n64 signal profile does not admit the interpreter"));
        }
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
        if (!::ok::user::mips_o32_elf_admission::admit(
                 interpreter_bytes.bytes(),
                 interpreter_metadata.size,
                 ::ok::user::mips_o32_elf_admission::Linkage::interpreter
            )
                 .ok())
        {
            return fail(Status::unsupported("private MIPS signal profile does not admit the interpreter"));
        }
#endif
        constexpr uptr interpreter_bias = dynamic_interpreter_bias;
        if (auto status = map_loaded(
                inspected.value().loaded,
                interpreter_node,
                interpreter_bytes,
                interpreter_metadata.size,
                interpreter_bias,
                false,
                inspected.value().metadata.tls
            );
            !status.ok())
        {
            return fail(status);
        }
        interpreter_entry = interpreter_bias + inspected.value().loaded.entry;
        linux_metadata.interpreter_base = interpreter_bias;
        if (auto status = interpreter.reference->release(); !status.ok())
        {
            return fail(status);
        }
    }
    // Neither source identity is released until both unpublished images are complete.
    if (auto status = input.reference->release(); !status.ok())
    {
        return fail(status);
    }
    // Keep the first call's working space above the lazy part of the stack.
    constexpr usize auxv_capacity = LinuxExec::max_auxv_bytes;
    constexpr auto platform = LinuxExec::Aux::platform;
    const usize needed = argument_bytes + path.size() + 1 + platform.size() + 1 + 16 + auxv_capacity + 15;
    const usize hot = (needed + hw::page_size / 2 + hw::page_size - 1) / hw::page_size;
    const usize cold = hot < stack_size / hw::page_size ? stack_size / hw::page_size - hot : 0;
    if (cold)
    {
        if (auto status = reserve_pages(
                image.pages,
                stack_top - stack_size,
                cold,
                hw::PageMapping::demand_zero | hw::page_read | hw::page_write
            );
            !status)
        {
            return fail(status);
        }
    }
    const auto first_hot = image.pages.size();
    const uptr hot_begin = stack_top - stack_size + cold * hw::page_size;
    for (uptr address = hot_begin; address < stack_top; address += hw::page_size)
    {
        if (auto status = allocate(image.pages, address, hw::page_read | hw::page_write); !status.ok())
        {
            return fail(status);
        }
    }
    image.stack_begin = stack_top - stack_size;
    image.stack_end = stack_top;
    if (auto status = image.memory.add_area(
            {stack_top - stack_size, stack_size, memory::page_user | memory::page_read | memory::page_write}
        );
        !status)
    {
        return fail(status);
    }
    // The admitted stack follows all segments. Index its resident suffix
    // directly, even when a later clock mapping moves directory storage.
    auto stack_store = [&](uptr address, const void* data, usize count) -> Status
    {
        if (address < hot_begin || address > stack_top || count > stack_top - address)
        {
            return Status::fault("initial stack write exceeds backed pages");
        }
        const auto* source = static_cast<const std::byte*>(data);
        while (count)
        {
            const auto index = first_hot + (address - hot_begin) / hw::page_size;
            const auto offset = address % hw::page_size;
            if (index >= image.pages.size() || image.pages[index].virtual_address != address - offset
                || !image.pages[index].physical_address || !(image.pages[index].flags & hw::page_write))
            {
                return Status::fault("initial stack lost its backing");
            }
            const auto chunk = count < hw::page_size - offset ? count : hw::page_size - offset;
            copy_bytes(reinterpret_cast<void*>(image.pages[index].physical_address + offset), source, chunk);
            address += chunk;
            source += chunk;
            count -= chunk;
        }
        return {};
    };
    // Strings ascend from argv[0] to the last environment string, as on Linux.
    const uptr strings_begin = stack_top - string_bytes;
    uptr sp = strings_begin;
    {
        uptr cursor = strings_begin;
        auto strings = [&](usize count, bool environment) -> Status
        {
            for (usize i = 0; i < count; ++i)
            {
                const auto text = environment ? args.envp(i) : args.argv(i);
                // Arguments owns the trailing NUL as well.
                if (auto status = stack_store(cursor, text.data(), text.size() + 1); !status.ok())
                {
                    return status;
                }
                cursor += text.size() + 1;
            }
            return Status::success();
        };
        if (auto status = strings(args.argc(), false); !status.ok())
        {
            return fail(status);
        }
        if (auto status = strings(args.envc(), true); !status.ok())
        {
            return fail(status);
        }
    }
    // argc, the argv and envp pointer vectors (each NULL-terminated) and the
    // auxiliary vector form one record that starts 16-byte aligned.
    std::array<u8, auxv_capacity> auxv{};
    usize auxv_bytes = 0;
    if (image.personality == Personality::linux)
    {
        sp -= path.size() + 1;
        if (auto status = stack_store(sp, path.data(), path.size()); !status.ok())
        {
            return fail(status);
        }
        const char terminator = 0;
        if (auto status = stack_store(sp + path.size(), &terminator, 1); !status.ok())
        {
            return fail(status);
        }
        const uptr execfn = sp;
        sp -= platform.size() + 1;
        if (auto status = stack_store(sp, platform.data(), platform.size() + 1); !status.ok())
        {
            return fail(status);
        }
        const uptr platform_address = sp;
        std::array<std::byte, 16> random{};
        auto acquired = kernel.posix().getrandom(random);
        if (!acquired)
        {
            return fail(acquired.status());
        }
        if (acquired.value() != random.size())
        {
            return fail(Status::would_block("incomplete AT_RANDOM entropy"));
        }
        sp -= random.size();
        if (auto status = stack_store(sp, random.data(), random.size()); !status.ok())
        {
            return fail(status);
        }
        const uptr random_address = sp;
        std::optional<u64> sysinfo;
#ifdef OK_KERNEL_FREESTANDING
        if (clock_pages_ready())
        {
            if (auto status = map_clock_pages(image.pages, image.memory); !status)
            {
                return fail(status);
            }
            sysinfo = arch::vclock::code_address;
        }
#endif
        auto encoded = LinuxExec::encode_auxv(
            auxv,
            linux_metadata,
            {.page_size = hw::page_size,
             .uid = kernel.posix().uid(),
             .euid = kernel.posix().euid(),
             .gid = kernel.posix().gid(),
             .egid = kernel.posix().egid(),
             .secure = kernel.posix().uid() != kernel.posix().euid() || kernel.posix().gid() != kernel.posix().egid(),
             .execfn = execfn,
             .random = random_address},
            platform_address,
            sysinfo
        );
        if (!encoded)
        {
            return fail(encoded.status());
        }
        auxv_bytes = encoded.value();
    }
    else
    {
        const std::array<uptr, 6> native_auxv{6, hw::page_size, 9, elf.value().entry, 0, 0}; // AT_PAGESZ, AT_ENTRY
        copy_bytes(auxv.data(), native_auxv.data(), sizeof(native_auxv));
        auxv_bytes = sizeof(native_auxv);
    }
    const usize vector_bytes = (1 + args.argc() + 1 + args.envc() + 1) * sizeof(uptr);
    sp = (sp - vector_bytes - auxv_bytes) & ~uptr(15);
    {
        uptr cursor = sp, string = strings_begin;
        auto word = [&](uptr value) -> Status
        {
            const auto status = stack_store(cursor, &value, sizeof(value));
            cursor += sizeof(value);
            return status;
        };
        if (auto status = word(args.argc()); !status.ok())
        {
            return fail(status);
        }
        for (usize i = 0; i < args.argc(); string += args.argv(i).size() + 1, ++i)
        {
            if (auto status = word(string); !status.ok())
            {
                return fail(status);
            }
        }
        if (auto status = word(0); !status.ok())
        {
            return fail(status);
        }
        image.vectors.environment = string;
        for (usize i = 0; i < args.envc(); string += args.envp(i).size() + 1, ++i)
        {
            if (auto status = word(string); !status.ok())
            {
                return fail(status);
            }
        }
        if (auto status = word(0); !status.ok())
        {
            return fail(status);
        }
        image.vectors.environment_bytes = string - image.vectors.environment;
        static_assert(auxv_capacity - LinuxExec::suffix_bytes <= std::tuple_size_v<decltype(image.vectors.auxiliary)>);
        image.vectors.auxiliary_bytes =
            auxv_bytes - (image.personality == Personality::linux ? LinuxExec::suffix_bytes : 0);
        copy_bytes(image.vectors.auxiliary.data(), auxv.data(), image.vectors.auxiliary_bytes);
        if (auto status = stack_store(cursor, auxv.data(), auxv_bytes); !status.ok())
        {
            return fail(status);
        }
    }
#ifdef OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE
    if (image.personality == Personality::linux)
    {
        // ELF admission excludes this region above the initial stack. Fill an
        // owned page before publishing RX PTEs; there is no user-writable alias.
        constexpr auto code = PrivateSignalCode::image();
        if (auto status = allocate(image.pages, private_signal_code_address, hw::page_read | hw::page_execute); !status)
        {
            return fail(status);
        }
        if (auto status = store(image.pages, private_signal_code_address, code.data(), code.size()); !status)
        {
            return fail(status);
        }
        if (auto status = image.memory.add_area(
                {private_signal_code_address,
                 hw::page_size,
                 memory::page_user | memory::page_read | memory::page_execute}
            );
            !status)
        {
            return fail(status);
        }
        // RISC-V entry executes fence.i; LoongArch entry executes dbar/ibar
        // before this new page executes on the serialized boot CPU.
    }
#endif
    // The admitted ranges describe intended access, including cold pages.
    image.memory.merge_neighbours();
    ImageFrames* range = nullptr;
#if defined(OK_NATIVE_EXIT_REPORTS) || defined(OK_ENABLE_TEST_POINTS)
    if (image.personality == Personality::linux)
    {
        range = &image.frames;
    }
#endif
    auto space = create_page_space(image.pages, range);
    if (!space)
    {
        return fail(space.status());
    }
    image.space = space.value();
    image.frame = hw::initial_frame(interpreter_entry ? interpreter_entry : main_bias + elf.value().entry, sp);
    return image;
}

Result<Image> load(Kernel& kernel, std::string_view path, const Arguments& args)
{
    Executable input;
    if (auto status = input.open(kernel, path); !status)
    {
        return status;
    }
    return load(kernel, path, args, input);
}
} // namespace

// Copy one NUL-terminated user string, a page-bounded chunk at a time.
Status argument_from_user(const hw::AddressSpace& space, uptr address, Arguments& out, bool environment)
{
    std::array<char, 256> chunk{};
    usize length = 0;
    for (;;)
    {
        if (address + length < address)
        {
            return Status::fault("invalid user string");
        }
        const uptr at = address + length;
        const usize to_page = hw::page_size - (at & (hw::page_size - 1));
        const usize count = to_page < chunk.size() ? to_page : chunk.size();
        if (!uaccess::copy_from_user(space, chunk.data(), at, count))
        {
            return Status::fault("invalid user string");
        }
        usize used = 0;
        while (used < count && chunk[used])
        {
            ++used;
        }
        length += used;
        if (length + 1 > Arguments::max_string_bytes)
        {
            return Status::argument_list_too_long("exec string exceeds MAX_ARG_STRLEN");
        }
        if (used < count)
        {
            break;
        }
    }
    // Copy into the arena now that the length is known and bounded.
    auto bytes = out.reserve(length, environment, environment ? out.envc() : out.argc());
    if (!bytes)
    {
        return bytes.status();
    }
    if (!uaccess::copy_from_user(space, bytes.value(), address, length))
    {
        return Status::fault("invalid user string");
    }
    return Status::success();
}

Status arguments_from_user(const hw::AddressSpace& space, uptr pointer, Arguments& out, bool environment)
{
    if (pointer == 0)
    {
        return Status::success();
    }
    for (usize i = 0;; ++i)
    {
        uptr value{};
        const uptr address = pointer + i * sizeof(uptr);
        if (address < pointer || !uaccess::copy_from_user(space, &value, address, sizeof(value)))
        {
            return Status::fault("invalid argument vector");
        }
        if (value == 0)
        {
            return Status::success();
        }
        if (auto status = argument_from_user(space, value, out, environment); !status.ok())
        {
            return status;
        }
    }
}

namespace
{
// Holding the process's mm (taken here unless the caller holds it).
Status install(
    sched::ProcessControlBlock& process,
    Image& image,
    sched::SignalMask mask = {},
    u16 thread_affinity = sched::cpu_affinity_any
)
{
    const sched::AddressSpaceGate::Hold hold(process.resources().mm);
    // Native bridges currently execute only on the boot CPU.
    const bool previous_quarantined = space_quarantined(process.resources().native_space);
    if (!process.resources().native_pages.empty() || (process.resources().native_space.root && !previous_quarantined))
    {
        return Status::busy("previous native image must retire before installation");
    }
    auto& resources = process.resources();
    auto& thread = process.leader();
    if (auto status = cancel_native_vfs_thread(thread); !status)
    {
        return status;
    }
    const auto previous_thread = thread;
    auto previous_memory = std::move(resources.memory);
    const auto previous_space = resources.native_space;
    const auto previous_personality = resources.personality;
    const auto previous_break_base = resources.program_break_base;
    const auto previous_break = resources.program_break;
    const auto previous_break_limit = resources.program_break_limit;
    const auto previous_stack_begin = resources.stack_begin, previous_stack_end = resources.stack_end;
    const auto previous_affinity = process.cpu_affinity_mask();
    auto* scheduler = runtime_kernel ? &runtime_kernel->scheduler() : nullptr;
    const auto previous_thread_affinity =
        scheduler ? scheduler->thread_affinity(process, thread) : sched::cpu_affinity_any;
    bool origin_prepared = false;
    auto fail_prepare = [&](Status status)
    {
        if (origin_prepared)
        {
            syscall_origins.retire(thread);
        }
        vfs_continuations.revoke(thread);
        thread = previous_thread;
        resources.memory = std::move(previous_memory);
        sched::publish_native_space(resources, previous_space);
        resources.personality = previous_personality;
        resources.program_break_base = previous_break_base;
        resources.program_break = previous_break;
        resources.program_break_limit = previous_break_limit;
        resources.stack_begin = previous_stack_begin;
        resources.stack_end = previous_stack_end;
        process.set_cpu_affinity_mask(previous_affinity);
        if (scheduler)
        {
            scheduler->store_thread_affinity(process, thread, previous_thread_affinity);
        }
        return status;
    };
    // Native threads run on every online CPU; the scheduler places them.
    process.set_cpu_affinity_mask(sched::cpu_affinity_any);
#if defined(OK_NATIVE_EXIT_REPORTS) || defined(OK_ENABLE_TEST_POINTS)
    if (image.personality == Personality::linux)
    {
        emit("\nOK_NATIVE_IMAGE personality=linux source=");
        emit(page_pool.source() == NativePagePool::Source::qualified_firmware ? "firmware" : "linker");
        emit(" pages=");
        emit_number(image.pages.size());
        emit(" physical_first=");
        emit_hex(image.frames.first - arch::ram_base);
        emit(" physical_last=");
        emit_hex(image.frames.last - arch::ram_base);
        emit(" owner=retained\n");
    }
#endif
    resources.personality = image.personality;
    sched::publish_native_space(resources, image.space);
    resources.program_break_base = image.program_break;
    resources.program_break = image.program_break;
    resources.vectors = image.vectors;
    resources.stack_begin = image.stack_begin;
    resources.stack_end = image.stack_end;
    resources.program_break_limit = stack_floor(resources) - stack_gap;
    thread.tls = {};
    thread.native_signal_mask = mask;
    // The exec'ing thread's affinity, which the new image's only thread keeps.
    if (scheduler)
    {
        scheduler->store_thread_affinity(process, thread, thread_affinity);
    }
    thread.native_frame = image.frame;
    thread.native_active = true;
    thread.syscall_pending = false;
    thread.native_deadline.cancel();
    thread.wait_registration.cancel();
    process.memory_map() = std::move(image.memory);
    if (auto status = syscall_origins.prepare_image(thread, vfs_continuations); !status)
    {
        return fail_prepare(status);
    }
    origin_prepared = true;
#ifdef OK_PRIVATE_PPC32_SIGNAL
    if (image.personality == Personality::linux && !private_ppc_initial(process, thread, image.signal_image))
    {
        return fail_prepare(Status::fault("private PPC initial image admission failed"));
    }
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    if (!private_n64_initial(process, thread))
    {
        return fail_prepare(Status::fault("private n64 initial signal context publication failed"));
    }
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
    if (!private_mips_initial(thread))
    {
        return fail_prepare(Status::fault("private MIPS initial signal context publication failed"));
    }
#endif
    // Every fallible origin and signal preparation has completed while the
    // staged image still owns records borrowed by its backend. Transfer only
    // now; block addresses do not change when the directory moves.
    rseq::registrations[thread.entry_stack.slot] = {};
    resources.lock_future = {};
    resources.native_pages = std::move(image.pages);
    image.space = {};
    image.retirement.cancel();
    return Status::success();
}
} // namespace

// The exec commit, under the process's mm: the old image retires (its tables
// are destroyed, a translation write) and the new one is published.
template <typename Install>
Status retire_then_install(
    sched::ProcessResources& resources,
    Image& image,
    ImageRetirementReservation& previous,
    Install&& install_image
)
{
    const MappedRetirement retired_files{resources};
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    auto previous_space = resources.native_space;
    check_translation_writer(resources, "exec retires the previous image");
    const auto retired = previous.retire(previous_space, resources.native_pages);
    sched::publish_native_space(resources, previous_space);
    if (!retired)
    {
        static_cast<void>(image.retire());
        runtime_failure = retired;
        return retired;
    }
    // The old image's module file mappings close (module-files.md row 15) while
    // no space is published: closing clears their translations by address.
    if (auto status = module_mappings.detach(&resources); !status && runtime_failure)
    {
        runtime_failure = status;
    }
    const auto installed = install_image();
    if (!installed)
    {
        static_cast<void>(image.retire());
        runtime_failure = installed;
    }
    return installed;
}

class VfsImageRetirement final : private NonCopyable
{
public:
    Status prepare(sched::SchedulerState& scheduler, sched::ProcessControlBlock& process)
    {
        if (staged_ || scheduler.find(process.pid()) != &process || process.record_count() == 0)
        {
            return Status::denied("VFS image retirement has no canonical source image");
        }
        staged_ = true;
        process_ = &process;
        scheduler_ = &scheduler;
        pid_ = process.pid();
        image_ = process.address_space_id();
        space_ = process.resources().native_space;
        usize requests{};
        for (const auto& thread : process.thread_records())
        {
            auto handle = vfs_continuations.pending(pid_, thread.tid);
            const auto ticket = vfs_continuations.ticket(handle);
            auto completion = sched::WaitCompletion::none;
            if (handle.request)
            {
                ++requests;
                const auto wait = scheduler.wait_snapshot(process, thread);
                completion = wait.completion;
                const bool active = wait.active && wait.state == sched::ProcessState::blocked;
                const bool ready = !wait.active && wait.runnable() && completion == sched::WaitCompletion::ready;
                if (!thread.entry_stack.pool || scheduler.find_thread(pid_, thread.tid) != &thread
                    || wait.ticket != ticket || wait.reason != sched::ThreadWaitReason::vfs_operation
                    || wait.key != handle.request || (!active && !ready))
                {
                    return Status::fault("VFS image retirement lost its exact old scheduler ticket");
                }
            }
            records_[count_++] = {thread.tid, thread.entry_stack, handle, ticket, completion};
        }
        if (vfs_continuations.pending_count(pid_) != requests)
        {
            return Status::fault("VFS image retirement found a request without its canonical old thread");
        }
        requests_ = requests;
        prepared_ = true;
        return {};
    }

    Status consume(sched::SchedulerState& scheduler, sched::ProcessControlBlock& process)
    {
        if (!prepared_ || consumed_ || scheduler_ != &scheduler || process_ != &process
            || scheduler.find(pid_) != &process || process.pid() != pid_ || process.address_space_id() == image_
            || !same_space(process.resources().native_space, space_) || process.record_count() != 1)
        {
            return Status::fault("VFS image cancellation requires its committed scheduler image");
        }
        if (vfs_continuations.pending_count(pid_) != requests_)
        {
            return Status::fault("VFS image cancellation changed its staged request count");
        }
        const auto& leader = process.leader();
        const bool leader_lease =
            records_[0].lease.pool
                ? leader.entry_stack == records_[0].lease
                : !records_[0].handle.request
                      && entry_stacks.validate_inactive(leader.entry_stack, {pid_, records_[0].tid}).ok();
        if (leader.tid != records_[0].tid || !leader_lease || leader.state != sched::ProcessState::runnable
            || leader.wait_registration.active() || leader.wait_reason != sched::ThreadWaitReason::none
            || leader.wait_key)
        {
            return Status::fault("VFS image cancellation found a replacement live wait or lease");
        }
        // Validate the entire plan before cancelling any request. Missing old
        // peers are valid only at this committed scheduler collapse boundary.
        for (usize i = 0; i < count_; ++i)
        {
            const auto& old = records_[i];
            if (i && scheduler.find_thread(pid_, old.tid))
            {
                return Status::fault("VFS image cancellation retained an unexpected old peer");
            }
            if (old.lease.pool)
            {
                if (auto status = entry_stacks.validate_inactive(old.lease, {pid_, old.tid}); !status)
                {
                    return status;
                }
            }
            if (vfs_continuations.pending(pid_, old.tid) != old.handle
                || vfs_continuations.ticket(old.handle) != old.ticket)
            {
                return Status::fault("VFS image cancellation changed its pending request or ticket");
            }
            if (!i && old.handle.request)
            {
                const auto expected = old.completion == sched::WaitCompletion::ready ? sched::WaitCompletion::ready
                                                                                     : sched::WaitCompletion::cancelled;
                if (leader.wait_registration.ticket() != old.ticket
                    || leader.wait_registration.completion() != expected)
                {
                    return Status::fault("VFS image cancellation lost its exact committed leader ticket");
                }
            }
        }
        for (usize i = 0; i < count_; ++i)
        {
            if (records_[i].handle.request)
            {
                if (auto status = vfs_continuations.cancel(scheduler, records_[i].handle); !status)
                {
                    return status;
                }
            }
        }
        consumed_ = true;
        return {};
    }

private:
    using Continuation = VfsStatContinuation<lu::configured_native_profile()>;

    struct Record
    {
        sched::ThreadId tid{};
        memory::KernelEntryStackHandle lease{};
        Continuation::Handle handle{};
        sched::WaitTicket ticket{};
        sched::WaitCompletion completion{};
    };

    static bool same_space(hw::AddressSpace a, hw::AddressSpace b)
    {
        return a.root == b.root && a.slot == b.slot && a.generation == b.generation;
    }

    std::array<Record, sched::max_threads_per_process> records_{};
    sched::SchedulerState* scheduler_{};
    sched::ProcessControlBlock* process_{};
    sched::ProcessId pid_{};
    u64 image_{};
    hw::AddressSpace space_{};
    usize count_{}, requests_{};
    bool staged_{}, prepared_{}, consumed_{};
};

struct ExecRetirement
{
    struct Thread
    {
        sched::ThreadId tid{};
        sched::ThreadLocalState tls{};
    };

    StaticVector<Thread, sched::max_threads_per_process> threads;
    sched::ThreadId caller{};

    ExecRetirement(const sched::ProcessControlBlock& process, sched::ThreadId invoking)
        : caller(invoking)
    {
        // A wake can change a frozen thread's state, but not its slot membership.
        for (const auto& thread : process.live_threads())
        {
            static_cast<void>(threads.push_back({thread.tid, thread.tls}));
        }
    }

    void consume(Kernel& kernel, sched::ProcessControlBlock& process)
    {
        cancel_descriptor_waits(kernel, process.pid());
        cancel_child_wait(kernel, process.pid());
        // Scheduler collapse is committed, but the process still owns its old
        // VM. No user can observe this boundary until all retirement is done.
        for (auto& thread : threads)
        {
            if (thread.tid != caller)
            {
                static_cast<void>(retire_robust(kernel, process, thread.tls, thread.tid));
                clear_child_tid(kernel, process, thread.tls, true);
            }
        }
        for (auto& thread : threads)
        {
            if (thread.tid == caller)
            {
                // Linux de_thread transfers the process TID before caller
                // futex_exec_release. The old TID must not be used here.
                static_cast<void>(retire_robust(kernel, process, thread.tls, process.pid()));
                clear_child_tid(kernel, process, thread.tls, false);
            }
        }
        threads.clear();
    }
};

namespace
{
// Linux binfmt_script: an executable whose first line is "#!interpreter [arg]"
// runs as `interpreter [arg] path argv[1..]`. The line must fit 256 bytes.
struct Script
{
    FixedString<256> interpreter, argument;
    bool has_argument{};
};

Result<bool> script_interpreter(std::span<const std::byte> bytes, Script& out)
{
    if (bytes.size() < 2 || bytes[0] != std::byte{'#'} || bytes[1] != std::byte{'!'})
    {
        return false;
    }
    Result<bool> result{false};
    const auto* line = reinterpret_cast<const char*>(bytes.data());
    usize end = 2;
    while (end < bytes.size() && line[end] != '\n')
    {
        ++end;
    }
    if (end == bytes.size() && bytes.size() == 256)
    {
        result = Status::exec_format("script interpreter line exceeds 256 bytes");
    }
    else
    {
        auto blank = [](char c) { return c == ' ' || c == '\t'; };
        usize at = 2;
        while (at < end && blank(line[at]))
        {
            ++at;
        }
        const usize name = at;
        while (at < end && !blank(line[at]) && line[at])
        {
            ++at;
        }
        usize tail = end;
        while (tail > at && (blank(line[tail - 1]) || !line[tail - 1]))
        {
            --tail;
        }
        usize argument = at;
        while (argument < tail && blank(line[argument]))
        {
            ++argument;
        }
        if (at == name)
        {
            result = Status::exec_format("script names no interpreter");
        }
        else if (auto status = out.interpreter.assign({line + name, at - name}); !status.ok())
        {
            result = status;
        }
        else if (auto status = out.argument.assign({line + argument, tail - argument}); !status.ok())
        {
            result = status;
        }
        else
        {
            out.has_argument = argument < tail;
            result = true;
        }
    }
    return result;
}

// Rewrites `path` and `arguments` through at most four nested interpreters.
// `name` is what the first interpreter opens. With `through_fd` it leads
// through `dirfd`, which therefore must stay open.
Status resolve_scripts(
    Kernel& kernel,
    PathString& path,
    std::string_view name,
    Arguments& arguments,
    Executable& input,
    i32 dirfd = posix::at_FDCWD,
    u32 flags = 0,
    bool by_fd = false,
    bool through_fd = false
)
{
    for (usize depth = 0;; ++depth)
    {
        if (auto status =
                input.open(kernel, path.view(), depth ? posix::at_FDCWD : dirfd, depth ? 0 : flags, !depth && by_fd);
            !status)
        {
            return status;
        }
        const auto size = input.metadata.size;
        if (auto status = input.prefix.read(
                *input.reference->node(),
                size < ElfPrefix::initial_bytes ? size : ElfPrefix::initial_bytes
            );
            !status)
        {
            return status;
        }
        Script script;
        auto found = script_interpreter(input.prefix.bytes(), script);
        if (found && !found.value())
        {
            return {};
        }
        if (!depth && through_fd)
        {
            const auto slot = kernel.posix().fcntl(dirfd, posix::f_GETFD, 0);
            if (slot && slot.value())
            {
                return Status::not_found("script descriptor closes on exec");
            }
        }
        input.prefix.release();
        if (auto status = input.reference->release(); !status)
        {
            return status;
        }
        if (!found)
        {
            return found.status();
        }
        if (depth == 4)
        {
            return Status::too_many_symlinks("script interpreters nest more than four levels");
        }
        const auto script_name = depth ? path.view() : name;
        if (arguments.argc())
        {
            if (auto status = arguments.replace_argv(0, script_name); !status.ok())
            {
                return status;
            }
        }
        else if (auto status = arguments.push_argv(script_name); !status.ok())
        {
            return status;
        }
        if (script.has_argument)
        {
            if (auto status = arguments.prepend_argv(script.argument.view()); !status.ok())
            {
                return status;
            }
        }
        if (auto status = arguments.prepend_argv(script.interpreter.view()); !status.ok())
        {
            return status;
        }
        if (auto status = path.assign(script.interpreter.view()); !status)
        {
            return status;
        }
    }
}
} // namespace

namespace
{
// An exec claim that ends without a commit thaws the group (spec 4.8): every
// sibling kept its frame and continues.
class ExecThaw final
{
public:
    ExecThaw(sched::SchedulerState& scheduler, sched::ProcessId pid, sched::ThreadId claimer)
        : scheduler_(scheduler)
        , pid_(pid)
        , claimer_(claimer)
    {
    }

    ~ExecThaw()
    {
        if (armed_)
        {
            scheduler_.unfreeze(pid_, claimer_);
        }
    }

    ExecThaw(const ExecThaw&) = delete;
    ExecThaw& operator=(const ExecThaw&) = delete;

    void disarm()
    {
        armed_ = false;
    }

private:
    sched::SchedulerState& scheduler_;
    sched::ProcessId pid_;
    sched::ThreadId claimer_;
    bool armed_{true};
};
} // namespace

i64 exec_image(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ProcessControlBlock* process,
    sched::ThreadId calling_tid,
    hw::AddressSpace& space,
    const std::array<uptr, 6>& a,
    bool& complete
)
{
    // quiesce_group first (spec 4.8, 4.12): every other thread of the group
    // leaves its CPU before anything is read, so nothing captured below
    // needs revalidating after the wait, which releases the kernel lock.
    // Another transition of the group returns this call to the boundary
    // with its syscall pending: an exit or the winning exec ends this thread.
    switch (quiesce_group(kernel, pid, calling_tid, sched::GroupTransition::exec))
    {
        case sched::QuiesceResult::quiesced:
            break;
        case sched::QuiesceResult::lost:
            complete = false;
            return 0;
        case sched::QuiesceResult::departed:
            return error(Status::no_process("exec caller's group departed"));
    }
    ExecThaw thaw{kernel.scheduler(), pid, calling_tid};
    if (auto status = wait_for_file_requests(kernel.scheduler(), *process, complete); !status || !complete)
    {
        return status ? 0 : error(status);
    }
    PathString path;
    Arguments arguments;
    if (auto status = pathname_from_user(space, a[0], path); !status.ok())
    {
        return error(status);
    }
    if (auto status = arguments_from_user(space, a[1], arguments, false); !status.ok())
    {
        return error(status);
    }
    if (auto status = arguments_from_user(space, a[2], arguments, true); !status.ok())
    {
        return error(status);
    }
    const bool at = process->resources().personality == Personality::linux && a[5];
    const auto dirfd = at ? static_cast<i32>(a[3]) : posix::at_FDCWD;
    const u32 flags = at ? a[4] : 0;
    const bool by_fd = path.empty();
    if (by_fd)
    {
        if (!(flags & posix::at_EMPTY_PATH))
        {
            return -2;
        }
        if (dirfd < 0)
        {
            return -9;
        }
    }
    // The name for comm, AT_EXECFN and a script's interpreter, which looks it
    // up from its own directory.
    PathString command;
    const bool through_fd = by_fd || (dirfd != posix::at_FDCWD && path.view().front() != '/');
    if (through_fd)
    {
        static_cast<void>(command.assign("/dev/fd/"));
        char digits[10];
        usize n = 0;
        u32 fd = dirfd;
        do
        {
            digits[n++] = static_cast<char>('0' + fd % 10);
        } while ((fd /= 10));
        while (n)
        {
            static_cast<void>(command.append(digits[--n]));
        }
        if (!by_fd)
        {
            static_cast<void>(command.append('/'));
        }
    }
    if (auto status = command.append(path.view()); !status)
    {
        return error(status);
    }
    Executable input;
    if (auto status = resolve_scripts(kernel, path, command.view(), arguments, input, dirfd, flags, by_fd, through_fd);
        !status.ok())
    {
        return error(status);
    }
    if (!arguments.fit(process->resources().limits.stack.current))
    {
        return error(Status::argument_list_too_long("exec arguments exceed the stack limit's share"));
    }
    auto previous_image_retirement = ImageRetirementReservation::reserve();
    if (!previous_image_retirement)
    {
        return error(previous_image_retirement.status());
    }
    auto image = [&]
    {
        // The group remains frozen. Only the retained executable and the
        // unpublished image cross the gap before the exit recheck.
        const smp::ProcessWork work{
            smp::ProcessPhase::image,
            kernel.scheduler().current_pid() == pid && input.reference->node()->concurrent_io()
        };
        return load(kernel, command.view(), arguments, input);
    }();
    input.prefix.release();
    if (!image)
    {
        return error(image.status());
    }
    if (auto status = process->resources().limits.admit(image.value().pages.size(), hw::page_size); !status)
    {
        return error(status); // The quota survives exec.
    }
    auto context = kernel.arch().make_user_context({image.value().frame.pc, image.value().frame.sp});
    auto& caller = *kernel.scheduler().find_thread(pid, calling_tid);
#ifdef OK_PRIVATE_POLL_MASK
    const auto& mask_owner = caller;
    const auto inherited_mask =
        signal_waits.find(mask_owner) ? signal_waits.exec_mask(mask_owner) : poll_signal_masks.exec_mask(mask_owner);
#else
    const auto inherited_mask = caller.native_signal_mask;
#endif
    const auto inherited_affinity = kernel.scheduler().thread_affinity(*process, caller);
    // The old image owns these leases through commit, including the surviving leader's.
    std::array<RetainedEntryStack, sched::max_threads_per_process> old_owners{};
    usize old_owner_count{};
    for (const auto& old_thread : process->thread_records())
    {
        if (old_thread.entry_stack.pool)
        {
            old_owners[old_owner_count++] = {{pid, old_thread.tid}, old_thread.entry_stack, 0};
        }
    }
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
    const auto personality_before_exec = process->resources().personality;
    auto* pending_before_exec = private_signal_queue(caller);
    const auto altstack_before_exec = *private_signal_altstack(caller);
#endif
    ExecRetirement retirement{*process, calling_tid};
    VfsImageRetirement vfs_retirement;
    if (auto status = vfs_retirement.prepare(kernel.scheduler(), *process); !status)
    {
        return error(status);
    }
#if defined(OK_PRIVATE_MIPS64_N64_SIGNAL) || defined(OK_PRIVATE_PPC32_SIGNAL)
    std::array<u32, sched::max_threads_per_process> previous_signal_slots{};
    usize previous_signal_count{};
    for (const auto& old_thread : process->thread_records())
    {
        if (old_thread.entry_stack.pool)
        {
            previous_signal_slots[previous_signal_count++] = old_thread.entry_stack.slot;
        }
    }
#endif
    // Every sibling is off its CPU and frozen with its frame kept: a refusal
    // thaws the group (ExecThaw) and no sibling loses user progress. Past
    // the preflights only commits remain, and those fail only on an
    // invariant breach, which stops the runtime without resuming the
    // caller's frame, so it receives no error.
    const auto stop = [&](Status status) -> i64
    {
        static_cast<void>(image.value().retain_for_diagnosis());
        runtime_failure = status;
        started = false;
        complete = false;
        return 0;
    };
    if (auto status = kernel.scheduler().preflight_replace_image(pid, context); !status)
    {
        return error(status);
    }
    EntryStackPlan entry_plan;
    if (auto status = prepare_entry_stacks(entry_stacks, *process, entry_plan); !status)
    {
        return error(status);
    }
    // Every slot in place, bank by bank; a free one names no owner.
    for (usize first = 0; first < process->thread_slots(); first += sched::thread_bank_slots)
    {
        if (auto status = validate_quiesced_leases({&process->thread_slot(first), sched::thread_bank_slots}); !status)
        {
            return error(status);
        }
    }
    // These predict retirement and install steps whose failure is an invariant
    // breach that stops the runtime; finding it first stops it the same way.
    if (auto status = prepare_cancel_futex(pid); !status)
    {
        return stop(status);
    }
    if (auto status = prepare_native_udp_receives_for_exec(pid); !status)
    {
        return stop(status);
    }
    if (auto status = prepare_linux_udp_receives_for_exec(pid); !status)
    {
        return stop(status);
    }
    if (auto status = syscall_origins.preflight_prepare(entry_plan.leader().handle); !status)
    {
        return stop(status);
    }
    if (auto status = vfs_continuations.preflight_prepare(entry_plan.leader().handle); !status)
    {
        return stop(status);
    }
    // The commit check (spec 4.8): exit beats exec. A pending exit set while
    // the claim waited (a kill, a sibling's exit_group) converts the claim,
    // and this thread exits the group in place of the exec.
    if (const auto superseded = kernel.scheduler().exec_superseded(pid, calling_tid))
    {
        thaw.disarm();
        finish(kernel, pid, superseded->code, superseded->signal);
        complete = false;
        return 0;
    }
    // The point of no return: replacement releases the siblings' leases.
    thaw.disarm();
    {
        const sched::AddressSpaceGate::Hold hold(process->resources().mm);
        process->resources().replacing_image = true;
    }
    const auto replaced = commit_entry_stacks(
        entry_stacks,
        *process,
        entry_plan,
        [&] { return kernel.posix().exec(pid, context, image.value().memory); },
        [&]
        {
            // Scheduler commit has escrowed the old entry stacks. A failed
            // futex discharge must retain them and both VM generations.
            for (usize i = 0; i < old_owner_count; ++i)
            {
                cpu_control_retire(old_owners[i].handle, pid, old_owners[i].owner.tid);
            }
            if (auto status = cancel_futex(kernel, pid); !status)
            {
                return status;
            }
            const auto native_udp_retired = retire_native_udp_receives_for_exec(kernel, pid);
            const auto linux_udp_retired = retire_linux_udp_receives_for_exec(kernel, pid);
            if (!native_udp_retired)
            {
                return native_udp_retired;
            }
            if (!linux_udp_retired)
            {
                return linux_udp_retired;
            }
            const auto status = vfs_retirement.consume(kernel.scheduler(), *process);
            if (!status)
            {
                return status;
            }
#ifdef OK_PRIVATE_POLL_MASK
            {
                for (const auto& wait : signal_waits.records())
                    if (wait.phase != PrivateSignalWaitState::Phase::none && wait.pid == pid)
                        private_signal_wait_trace_retire(wait, "exec");
                poll_signal_masks.discard_process(pid);
                signal_waits.discard_process(pid);
            }
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
            for (usize i = 0; i < previous_signal_count; ++i)
                private_n64_revoke_slot(previous_signal_slots[i]);
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
            for (usize i = 0; i < previous_signal_count; ++i)
                private_ppc_revoke_slot(previous_signal_slots[i]);
#endif
            // Close callbacks may invalidate an escrowed lease. Retire the
            // old image's robust lists and clear-TID words before any close.
            for (usize i = 0; i < old_owner_count; ++i)
            {
                syscall_origins.revoke_lease(old_owners[i].handle, old_owners[i].owner);
            }
#ifdef OK_PRIVATE_POLL_MASK
            // The caller's directed queue belongs to its old lease.
            private_signal_exec_pending(*process, pending_before_exec, altstack_before_exec);
            if (!runtime_failure)
                return Status::fault("failed to transfer exec signal state");
            for (usize index = 0; index < old_owner_count; ++index)
            {
                if (old_owners[index].handle != process->leader().entry_stack)
                {
                    private_signal_thread_retire(pid, old_owners[index].owner.tid, old_owners[index].handle);
                }
            }
#endif
            retirement.consume(kernel, *process);
            static_cast<void>(kernel.scheduler().close_on_exec_descriptors(process->resources()));
            cancel_poll(kernel, pid);
            return status;
        }
    );
    if (!replaced)
    {
        if (!replaced.committed)
        {
            {
                const sched::AddressSpaceGate::Hold hold(process->resources().mm);
                process->resources().replacing_image = false;
            }
            // The leases are back in their TCBs: the old image continues,
            // its siblings thawed with their frames.
            kernel.scheduler().unfreeze(pid, calling_tid);
            return error(replaced.status);
        }
        // Exec cannot return to the old image after scheduler commit. Keep
        // both VM generations and every unreleased lease for diagnosis.
        for (usize i = 0; i < replaced.retained_count; ++i)
        {
            const auto& saved = replaced.retained[i];
            stranded_entry_stacks[saved.handle.slot] = {saved.owner, saved.handle};
        }
        static_cast<void>(image.value().retain_for_diagnosis());
        runtime_failure = replaced.status;
        started = false;
        complete = false;
        return 0;
    }
    if (!runtime_failure)
    {
        static_cast<void>(image.value().retain_for_diagnosis());
        started = false;
        complete = false;
        return 0;
    }
    std::array<char, sched::max_command_line> command_line;
    release_vfork(*process);
    if (auto status = retire_then_install(
            process->resources(),
            image.value(),
            previous_image_retirement.value(),
            [&]
            {
                auto status = install(*process, image.value(), inherited_mask, inherited_affinity);
                if (status)
                {
                    process->set_command(
                        input.location.empty() ? path.view() : input.location.view(),
                        arguments.command_line(command_line),
                        command.view()
                    );
                    process->resources().replacing_image = false;
                }
                return status;
            }
        );
        !status)
    {
        runtime_failure = status;
        started = false;
        complete = false;
        return 0;
    }
    sysv_release(*process, false);
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
    private_signal_exec_commit(kernel, *process);
    private_jobctl_exec(kernel, *process, personality_before_exec);
#endif
    complete = false; // The new image has its own entry register state.
    return 0;
}

Result<sched::ProcessId> install_init(Kernel& kernel, const fs::BootArchive& archive)
{
    Arguments arguments;
    if (auto status = arguments.push_argv(archive.initial_program); !status.ok())
    {
        return status;
    }
    if (auto status = arguments.push_envp("PATH=/bin"); !status.ok())
    {
        return status;
    }
    const auto initial_credentials = archive.initial_credentials;
    if (initial_credentials.kernel_space || initial_credentials.uid != initial_credentials.euid
        || initial_credentials.gid != initial_credentials.egid || initial_credentials.suid != initial_credentials.euid
        || initial_credentials.sgid != initial_credentials.egid)
    {
        return Status::invalid_argument("initial user identity requires equal unprivileged IDs");
    }
    if (auto status = kernel.posix().set_credentials(initial_credentials); !status)
    {
        return status;
    }
    linked_archive = {archive.data, archive.size};
    auto image = load(kernel, archive.initial_program, arguments);
    const auto restored = kernel.posix().set_credentials(user::root_credentials());
    if (!restored)
    {
        return restored;
    }
    if (!image)
    {
        return image.status();
    }
    auto context = kernel.arch().make_user_context({image.value().frame.pc, image.value().frame.sp});
    auto pid = kernel.scheduler().create_init_process(context);
    if (!pid)
    {
        return pid.status();
    }
    auto* process = kernel.scheduler().find(pid.value());
    process->set_credentials(initial_credentials);
    std::array<char, sched::max_command_line> command_line;
    process->set_command(archive.initial_program, arguments.command_line(command_line));
    if (auto status = prepare_native_thread(process->leader()); !status)
    {
        finish(kernel, pid.value(), 127);
        return status;
    }
    if (auto status = install(*process, image.value()); !status)
    {
        finish(kernel, pid.value(), 127);
        return status;
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (!private_signal_process(kernel, pid.value()))
    {
        finish(kernel, pid.value(), 127);
        return Status::no_memory("private process signal owner capacity");
    }
#endif
    return pid.value();
}
} // namespace runtime_detail
} // namespace ok::user::native
