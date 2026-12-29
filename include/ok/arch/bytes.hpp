#pragma once

#include "ok/core/types.hpp"

#include <type_traits>

// Ordinary RAM only. Volatile stores keep the freestanding libc entry points
// from turning back into calls to themselves.
namespace ok::bulk
{
namespace detail
{
using Word [[gnu::may_alias]] = uptr;
constexpr usize width = sizeof(Word);

inline usize misalignment(const volatile void* p)
{
    return reinterpret_cast<uptr>(p) % width;
}

#if (defined(__x86_64__) || defined(__i386__)) && (defined(OK_ARCH_TARGET_X86_64) || defined(OK_ARCH_TARGET_I386))
inline constexpr bool strings = true;
#else
inline constexpr bool strings = false;
#endif

// Only x86 uses a word with alignment one.
using Packed [[gnu::may_alias, gnu::aligned(1)]] = uptr;

} // namespace detail

inline uptr load_word(const void* p)
{
    if constexpr (detail::strings)
    {
        return *static_cast<const detail::Packed*>(p);
    }
    if (!detail::misalignment(p))
    {
        return *static_cast<const detail::Word*>(p);
    }
    uptr result{};
    for (usize i = 0; i < sizeof(result); ++i)
    {
        reinterpret_cast<u8*>(&result)[i] = static_cast<const volatile u8*>(p)[i];
    }
    return result;
}

inline void store_word(void* p, uptr word)
{
    if constexpr (detail::strings)
    {
        *static_cast<volatile detail::Packed*>(p) = word;
    }
    else if (!detail::misalignment(p))
    {
        *static_cast<volatile detail::Word*>(p) = word;
    }
    else
    {
        for (usize i = 0; i < sizeof(word); ++i)
        {
            static_cast<volatile u8*>(p)[i] = reinterpret_cast<const u8*>(&word)[i];
        }
    }
}

namespace detail
{
enum class Access
{
    plain,
    read_shared,
    write_shared
};

template <Access access, bool wide>
inline void unit(u8* out, const u8* in)
{
    using T [[gnu::may_alias]] = std::conditional_t<wide, uptr, u8>;
    if constexpr (access == Access::read_shared)
    {
        *reinterpret_cast<volatile T*>(out) = __atomic_load_n(reinterpret_cast<const T*>(in), __ATOMIC_RELAXED);
    }
    else if constexpr (access == Access::write_shared)
    {
        __atomic_store_n(reinterpret_cast<T*>(out), *reinterpret_cast<const T*>(in), __ATOMIC_RELAXED);
    }
    else
    {
        *reinterpret_cast<volatile T*>(out) = *reinterpret_cast<const T*>(in);
    }
}

template <Access access, bool backward = false>
inline void scalar(u8* out, const u8* in, usize size)
{
    usize done = 0;
    auto byte = [&]()
    {
        const auto at = backward ? size - 1 : done;
        unit<access, false>(out + at, in + at);
        --size;
        ++done;
    };
    const auto* aligned = access == Access::read_shared ? in : out;
    while (size && misalignment(aligned + (backward ? size : done)))
    {
        byte();
    }
    if (misalignment(out) == misalignment(in))
    {
        while (size >= 4 * width)
        {
            const auto at = backward ? size - 4 * width : done;
            const auto step = [&](usize i)
            {
                const auto offset = at + (backward ? 3 - i : i) * width;
                unit<access, true>(out + offset, in + offset);
            };
            step(0);
            step(1);
            step(2);
            step(3);
            done += 4 * width;
            size -= 4 * width;
        }
        while (size >= width)
        {
            const auto at = backward ? size - width : done;
            unit<access, true>(out + at, in + at);
            done += width;
            size -= width;
        }
    }
    else
    {
        while (size >= width)
        {
            const auto at = backward ? size - width : done;
            if constexpr (access == Access::read_shared)
            {
                store_word(out + at, __atomic_load_n(reinterpret_cast<const Word*>(in + at), __ATOMIC_RELAXED));
            }
            else
            {
                const auto value = load_word(in + at);
                if constexpr (access == Access::write_shared)
                {
                    __atomic_store_n(reinterpret_cast<Word*>(out + at), value, __ATOMIC_RELAXED);
                }
                else
                {
                    *reinterpret_cast<volatile Word*>(out + at) = value;
                }
            }
            done += width;
            size -= width;
        }
    }
    while (size)
    {
        byte();
    }
}

inline void forward(u8* out, const u8* in, usize size)
{
#if defined(__x86_64__) || defined(__i386__)
    if constexpr (strings)
    {
        usize words = size / width;
#if defined(__x86_64__)
        asm volatile("rep movsq" : "+D"(out), "+S"(in), "+c"(words) : : "memory");
#else
        asm volatile("rep movsl" : "+D"(out), "+S"(in), "+c"(words) : : "memory");
#endif
        size %= width;
        if (size)
        {
            asm volatile("rep movsb" : "+D"(out), "+S"(in), "+c"(size) : : "memory");
        }
        return;
    }
#endif
    scalar<Access::plain>(out, in, size);
}

template <bool shared>
inline void set(u8* out, u8 value, usize size)
{
    const Word word = (~Word{0} / 255) * value;
#if defined(__x86_64__) || defined(__i386__)
    if constexpr (!shared && strings)
    {
        usize words = size / width;
#if defined(__x86_64__)
        asm volatile("rep stosq" : "+D"(out), "+c"(words) : "a"(word) : "memory");
#else
        asm volatile("rep stosl" : "+D"(out), "+c"(words) : "a"(word) : "memory");
#endif
        size %= width;
        if (size)
        {
            asm volatile("rep stosb" : "+D"(out), "+c"(size) : "a"(value) : "memory");
        }
        return;
    }
#endif
    auto put = [&](auto data)
    {
        using T [[gnu::may_alias]] = decltype(data);
        if constexpr (shared)
        {
            __atomic_store_n(reinterpret_cast<T*>(out), data, __ATOMIC_RELAXED);
        }
        else
        {
            *reinterpret_cast<volatile T*>(out) = data;
        }
        out += sizeof(T);
        size -= sizeof(T);
    };
    while (size && misalignment(out))
    {
        put(value);
    }
    while (size >= width)
    {
        put(word);
    }
    while (size)
    {
        put(value);
    }
}
} // namespace detail

// Compare a fixed, nonempty run of whole words, stopping at the first mismatch.
template <usize Bytes>
inline bool equal_words(const void* left, const void* right)
{
    static_assert(Bytes && Bytes % detail::width == 0);
#if defined(__x86_64__)
    if constexpr (detail::strings)
    {
        usize words = Bytes / detail::width;
        bool equal;
        asm volatile("repe cmpsq" : "=@cce"(equal), "+S"(left), "+D"(right), "+c"(words) : : "memory");
        return equal;
    }
#endif
    for (usize i = 0; i < Bytes; i += detail::width)
    {
        if (load_word(static_cast<const u8*>(left) + i) != load_word(static_cast<const u8*>(right) + i))
        {
            return false;
        }
    }
    return true;
}

inline void copy(void* destination, const void* source, usize count)
{
    detail::forward(static_cast<u8*>(destination), static_cast<const u8*>(source), count);
}

inline void move(void* destination, const void* source, usize count)
{
    if (destination == source || !count)
    {
        return;
    }
    // Never set DF, even transiently across an interrupt.
    if (reinterpret_cast<uptr>(destination) - reinterpret_cast<uptr>(source) < count)
    {
        detail::scalar<detail::Access::plain, true>(
            static_cast<u8*>(destination),
            static_cast<const u8*>(source),
            count
        );
        return;
    }
    copy(destination, source, count);
}

inline void fill(void* destination, u8 value, usize count)
{
    detail::set<false>(static_cast<u8*>(destination), value, count);
}

// A mapping may change individual bytes concurrently. Only naturally aligned
// full words are atomic units. Publication and exclusion belong to the caller.
inline void read_shared(void* destination, const void* source, usize count)
{
    detail::scalar<detail::Access::read_shared>(static_cast<u8*>(destination), static_cast<const u8*>(source), count);
}

inline void write_shared(void* destination, const void* source, usize count)
{
    detail::scalar<detail::Access::write_shared>(static_cast<u8*>(destination), static_cast<const u8*>(source), count);
}

inline void zero_shared(void* destination, usize count)
{
    detail::set<true>(static_cast<u8*>(destination), 0, count);
}
} // namespace ok::bulk
