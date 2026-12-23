#pragma once
#include "ok/sched/resources.hpp"
#include "ok/user/native_poll.hpp"

namespace ok::user::native
{
// Target wire shape is copied on admission. One bit per local descriptor, in
// words of word_bytes (bit fd % word bits of word fd / word bits);
// duplicated membership in different sets does not duplicate its lifetime pin.
struct SelectSets
{
    std::array<uptr, 3> output{};
    std::array<u64, 3> interests{};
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
