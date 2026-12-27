#pragma once
#include "ok/sched/resources.hpp"
#include "ok/user/native_poll.hpp"

namespace ok::user::native
{
struct SelectMask
{
    static constexpr usize bytes = sched::descriptor_ceiling / 8;
    std::array<u32, bytes / 4> words{};

    constexpr SelectMask(u64 low = 0)
    {
        words[0] = static_cast<u32>(low);
        words[1] = static_cast<u32>(low >> 32);
    }

    void set(usize fd)
    {
        if (fd < sched::descriptor_ceiling)
        {
            words[fd / 32] |= 1u << (fd % 32);
        }
    }

    bool test(usize fd) const
    {
        return fd < sched::descriptor_ceiling && (words[fd / 32] & (1u << (fd % 32)));
    }

    u8 byte(usize index) const
    {
        return static_cast<u8>(words[index / 4] >> (8 * (index % 4)));
    }

    bool valid(usize count) const
    {
        if (count > sched::descriptor_ceiling)
        {
            return false;
        }
        if (count % 32 && (words[count / 32] >> (count % 32)))
        {
            return false;
        }
        for (usize i = (count + 31) / 32; i < words.size(); ++i)
        {
            if (words[i])
            {
                return false;
            }
        }
        return true;
    }
};

// Target wire shape is copied on admission. One bit per local descriptor, in
// words of word_bytes (bit fd % word bits of word fd / word bits);
// duplicated membership in different sets does not duplicate its lifetime pin.
struct SelectSets
{
    std::array<uptr, 3> output{};
    std::array<SelectMask, 3> interests{};
    usize count{};
    u8 word_bytes{};
};

struct SelectRequest
{
    SelectSets sets{};
    // Carries deadline and timeout output only. Admission supplies the dense
    // descriptors, Linux provider policy and set-output representation.
    PollRequest readiness{};
};

i64 begin_select(Kernel& kernel, sched::ProcessId pid, const SelectRequest& request, bool& complete);
} // namespace ok::user::native
