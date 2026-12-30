#pragma once

#include "ok/core/kernel_state.hpp"
#include "ok/core/types.hpp"

#include <array>
#include <atomic>
#include <span>
#include <utility>

namespace ok
{
inline constexpr usize path_capacity = 4096;

// Independent of the page allocator: also used before RAM storage is bound.
struct PathPage
{
    std::atomic_flag busy{};
    std::array<std::byte, path_capacity> bytes{};

    char* data()
    {
        return reinterpret_cast<char*>(bytes.data());
    }
};

using PathPool = std::array<PathPage, 64>;
OK_KERNEL_STATE PathPool path_pages OK_KERNEL_STATE_INIT({});
// Parked calls may hold only these. The rest serve calls that finish.
inline constexpr usize parked_path_pages = std::tuple_size_v<PathPool> - 16;

// Owner rows are trivially destructible. Their completion and cancellation
// paths must clear a saved path before recycling the row.
struct SavedPath
{
    PathPage* page{};
    usize length{};
    std::array<char, 96> local{};

    [[nodiscard]] std::string_view view() const
    {
        return {page ? page->data() : local.data(), length};
    }

    void clear()
    {
        if (page)
        {
            std::exchange(page, nullptr)->busy.clear(std::memory_order_release);
        }
        length = 0;
        local[0] = 0;
    }
};

class PathString final : private NonCopyable
{
public:
    PathString() = default;

    template <usize N>
    explicit PathString(const char (&literal)[N])
    {
        static_assert(N <= 96);
        static_cast<void>(assign({literal, N - 1}));
    }

    PathString(PathString&& other) noexcept
        : storage_(other.take())
    {
    }

    PathString& operator=(PathString&& other) noexcept
    {
        if (this != &other)
        {
            clear();
            storage_ = other.take();
        }
        return *this;
    }

    ~PathString()
    {
        clear();
    }

    [[nodiscard]] SavedPath take()
    {
        return std::exchange(storage_, {});
    }

    void clear()
    {
        storage_.clear();
    }

    [[nodiscard]] usize size() const
    {
        return storage_.length;
    }

    [[nodiscard]] bool empty() const
    {
        return !size();
    }

    [[nodiscard]] std::string_view view() const
    {
        return storage_.view();
    }

    [[nodiscard]] const char* c_str() const
    {
        return view().data();
    }

    operator std::string_view() const
    {
        return view();
    }

    bool operator==(std::string_view other) const
    {
        return view() == other;
    }

    Status assign(std::string_view value)
    {
        if (auto status = reserve(value.size()); !status)
        {
            return status;
        }
        storage_.length = 0;
        return append(value);
    }

    // For a call that keeps the path while it waits.
    Status assign_parked(std::string_view value)
    {
        clear();
        if (auto status = reserve(value.size(), parked_path_pages); !status)
        {
            return status;
        }
        return append(value);
    }

    Status append(char byte)
    {
        return append({&byte, 1});
    }

    Status append(std::string_view value)
    {
        if (value.size() >= path_capacity - size())
        {
            return Status::name_too_long("pathname exceeds capacity");
        }
        if (auto status = reserve(size() + value.size()); !status)
        {
            return status;
        }
        auto* out = data();
        if (value.size() == 1)
        {
            out[storage_.length++] = value.front();
        }
        else if (!value.empty())
        {
            __builtin_memmove(out + storage_.length, value.data(), value.size());
            storage_.length += value.size();
        }
        out[size()] = 0;
        return {};
    }

    Status prepend_component(std::string_view name)
    {
        if (auto status = reserve(size() + name.size() + 1); !status)
        {
            return status;
        }
        auto* out = data();
        for (usize i = size() + 1; i; --i)
        {
            out[i + name.size()] = out[i - 1];
        }
        out[0] = '/';
        for (usize i = 0; i < name.size(); ++i)
        {
            out[i + 1] = name[i];
        }
        storage_.length += name.size() + 1;
        return {};
    }

    // Block-backed links must read the terminator along with the target.
    Result<std::array<std::byte, path_capacity>*> scratch_page()
    {
        if (auto status = reserve(path_capacity - 1); !status)
        {
            return status;
        }
        return &storage_.page->bytes;
    }

    Result<std::span<std::byte>> resize_for_write(usize length)
    {
        if (auto status = reserve(length); !status)
        {
            return status;
        }
        storage_.length = length;
        data()[length] = 0;
        return std::span{reinterpret_cast<std::byte*>(data()), length};
    }

private:
    char* data()
    {
        return storage_.page ? storage_.page->data() : storage_.local.data();
    }

    Status reserve(usize length, usize usable = std::tuple_size_v<PathPool>)
    {
        if (length >= path_capacity)
        {
            return Status::name_too_long("pathname exceeds capacity");
        }
        if (length < storage_.local.size() || storage_.page)
        {
            return {};
        }
        // From the end: short calls leave the parked calls' pages alone.
        while (usable)
        {
            auto& page = path_pages[--usable];
            if (!page.busy.test_and_set(std::memory_order_acquire))
            {
                for (usize i = 0; i <= size(); ++i)
                {
                    page.data()[i] = storage_.local[i];
                }
                storage_.page = &page;
                return {};
            }
        }
        return Status::no_memory("pathname pool exhausted");
    }

    SavedPath storage_{};
};
} // namespace ok
