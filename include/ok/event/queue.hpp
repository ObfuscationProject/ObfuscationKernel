#pragma once
// The operations of one event queue (docs/modules/event-queue.md): admission,
// the ready and answer lists, cancellation and expiry. A plain table. It takes
// no lock, wakes nobody and moves no data: src/user/runtime/event_queue.cpp
// holds the queue's lock around every call and runs the attempts outside it.
#include "ok/core/types.hpp"
#include "ok/sched/file_pages.hpp"
#include "ok/uapi/event_queue.h"
#include "ok/uapi/syscall.h"

#include <array>
#include <span>
#include <utility>

namespace ok::event
{
static_assert(sizeof(eq_op) == 64 && sizeof(eq_result) == 32 && sizeof(eq_batch) == 40);
static_assert(sizeof(eq_setup) == 16 && sizeof(eq_value) == 16 && sizeof(eq_info) == 40);

inline constexpr u64 supported_operations = 1U << EQ_WATCH | 1U << EQ_ACCEPT | 1U << EQ_RECV | 1U << EQ_SEND;

enum class OperationState : u8
{
    free,
    reserved, // Taken by a submission that has not been admitted.
    ready,    // Due for an attempt.
    active,   // One attempt runs outside the lock.
    waiting,  // Its source announces the next attempt.
    done,     // Answered, not taken yet.
};

struct Operation
{
    static constexpr u16 none = 0xffff;

    eq_op request{};
    i64 result{};
    u32 result_flags{};
    u16 index{}, previous{none}, next{none}, chain{none};
    u16 before{none}, after{none}; // Operations on the same target, oldest first.
    u16 description{none};         // The target's open description, or none: `result` says why.
    OperationState state{OperationState::free};
    bool watched{}; // Registered with the queue's interest set. The driver's.
    bool woken{};   // Announced during its attempt.
    i16 stop{};     // The errno of the first stop decision.
    u64 installation{};
    u64 retry_at{};
};

static_assert(sizeof(Operation) <= 128);

class OperationQueue final
{
    static constexpr usize width = sched::FilePages::page_size / 128;
    using Page = std::array<Operation, width>;
    static constexpr u16 none = Operation::none;

public:
    struct List
    {
        u16 first{none}, last{none};

        [[nodiscard]] bool empty() const
        {
            return first == none;
        }
    };

    OperationQueue() = default;
    OperationQueue(const OperationQueue&) = delete;
    OperationQueue& operator=(const OperationQueue&) = delete;

    ~OperationQueue()
    {
        clear();
    }

    [[nodiscard]] u32 depth() const
    {
        return depth_;
    }

    [[nodiscard]] bool closed() const
    {
        return closed_;
    }

    // Every operation answered and every answer taken.
    [[nodiscard]] bool drained() const
    {
        return closed_ && !live_;
    }

    [[nodiscard]] u32 live() const
    {
        return live_;
    }

    [[nodiscard]] bool has_ready() const
    {
        return !ready_.empty();
    }

    [[nodiscard]] bool has_accepts() const
    {
        return !accepts_.empty();
    }

    [[nodiscard]] bool has_answers() const
    {
        return !done_.empty();
    }

    [[nodiscard]] bool kicked() const
    {
        return kicked_;
    }

    void kick()
    {
        kicked_ = true;
    }

    bool take_kick()
    {
        return std::exchange(kicked_, false);
    }

    // The earliest time an operation needs a turn without an announcement.
    // Never late, sometimes early.
    [[nodiscard]] u64 due() const
    {
        return due_;
    }

    // Before the queue is visible: allocates for `depth` operations.
    Status open(sched::FilePages* pool, u32 depth)
    {
        if (depth_)
        {
            return Status::busy("event queue is set up");
        }
        if (!depth || depth > EQ_MAX_DEPTH)
        {
            return Status::invalid_argument("event queue depth");
        }
        pool_ = pool;
        chains_.fill(none);
        targets_.fill({});
        for (usize i = 0; i * width < depth; ++i)
        {
            pages_[i] = sched::acquire_file_page<Page>(pool);
            if (!pages_[i])
            {
                clear();
                return Status::no_memory("event queue storage");
            }
        }
        depth_ = depth;
        for (u32 i = 0; i < depth; ++i)
        {
            auto& item = at(static_cast<u16>(i));
            item.index = static_cast<u16>(i);
            append(free_, item);
        }
        return {};
    }

    [[nodiscard]] Operation& at(u16 index)
    {
        return (*pages_[index / width])[index % width];
    }

    // The operation with this id that has not been taken, or null.
    [[nodiscard]] Operation* find(u64 id)
    {
        for (u16 i = depth_ ? chains_[id % chains_.size()] : none; i != none; i = at(i).chain)
        {
            if (at(i).request.id == id)
            {
                return &at(i);
            }
        }
        return nullptr;
    }

    // Takes one slot for each of `slots`, or none.
    Status reserve(std::span<u16> slots)
    {
        if (closed_)
        {
            return Status::broken_pipe("event queue is shut down");
        }
        if (slots.size() > depth_)
        {
            return Status::argument_list_too_long("event batch exceeds the queue depth");
        }
        if (slots.size() > depth_ - live_)
        {
            return Status::would_block("event queue has no free operation");
        }
        for (auto& slot : slots)
        {
            auto& item = at(free_.first);
            remove(free_, item);
            item.state = OperationState::reserved;
            slot = item.index;
            ++live_;
        }
        return {};
    }

    void withdraw(std::span<const u16> slots)
    {
        for (const auto slot : slots)
        {
            recycle(at(slot));
        }
    }

    // Publishes a reserved batch in order, or nothing of it.
    Status admit(std::span<const u16> slots)
    {
        if (closed_)
        {
            return Status::broken_pipe("event queue is shut down");
        }
        u64 last = last_id_;
        for (const auto slot : slots)
        {
            const auto id = at(slot).request.id;
            if (id <= last)
            {
                return Status::invalid_argument("event ids must increase");
            }
            last = id;
        }
        last_id_ = last;
        for (const auto slot : slots)
        {
            auto& item = at(slot);
            auto& chain = chains_[item.request.id % chains_.size()];
            item.chain = std::exchange(chain, item.index);
            if (item.description == none)
            {
                answer(item, item.result);
                continue;
            }
            auto& target = targets_[item.description % targets_.size()];
            item.before = target.last;
            (target.last == none ? target.first : at(target.last).after) = item.index;
            target.last = item.index;
            note(item.request.deadline);
            make_ready(item);
        }
        return {};
    }

    // ---- The driver ------------------------------------------------------

    // The next due operation, now active. An already expired one is answered
    // instead, and one behind an older operation of its kind on the same target
    // waits for that one's answer. Accepts wait for a reader with room.
    Operation* begin(u64 now, bool accepts)
    {
        auto& list = accepts ? accepts_ : ready_;
        while (!list.empty())
        {
            auto& item = at(list.first);
            remove(list, item);
            if (expired(item, now))
            {
                answer(item, -OK_ETIMEDOUT);
                continue;
            }
            if (preceded(item))
            {
                item.state = OperationState::waiting;
                item.retry_at = 0;
                continue;
            }
            item.state = OperationState::active;
            item.woken = false;
            return &item;
        }
        return nullptr;
    }

    // The attempt answered the operation. A stop decided meanwhile lost.
    void finish(Operation& item, i64 result, u32 flags = 0)
    {
        item.result_flags = flags;
        answer(item, result);
    }

    // The attempt found nothing to do.
    void park(Operation& item, u64 now, u64 retry_at = 0)
    {
        if (item.stop)
        {
            answer(item, -item.stop);
            return;
        }
        if (item.woken || expired(item, now))
        {
            make_ready(item);
            return;
        }
        item.state = OperationState::waiting;
        item.retry_at = retry_at;
        note(retry_at);
    }

    // The driver gives the operation back unattempted.
    void defer(Operation& item)
    {
        if (item.stop)
        {
            answer(item, -item.stop);
            return;
        }
        make_ready(item);
    }

    // Whether the operation of `slot` waits for a retry time.
    [[nodiscard]] bool retries(u16 slot)
    {
        return slot < depth_ && at(slot).retry_at;
    }

    // The source of `id` announced a change. False if nothing waits for it.
    bool announce(u16 slot, u64 id)
    {
        if (slot >= depth_)
        {
            return false;
        }
        auto& item = at(slot);
        if (item.request.id != id)
        {
            return false;
        }
        switch (item.state)
        {
            case OperationState::waiting:
                make_ready(item);
                return true;
            case OperationState::active:
                item.woken = true;
                return true;
            case OperationState::ready:
                return true;
            default:
                return false;
        }
    }

    // Answers expired operations and readies the ones whose retry time came.
    void expire(u64 now)
    {
        if (now < due_)
        {
            return;
        }
        due_ = ~u64{0};
        for (u32 i = 0; i < depth_; ++i)
        {
            auto& item = at(static_cast<u16>(i));
            if (item.state != OperationState::waiting && item.state != OperationState::ready
                && item.state != OperationState::active)
            {
                continue;
            }
            if (item.state != OperationState::active && expired(item, now))
            {
                if (item.state == OperationState::ready)
                {
                    remove(list_of(item), item);
                }
                answer(item, -OK_ETIMEDOUT);
                continue;
            }
            note(item.request.deadline);
            if (item.state == OperationState::waiting)
            {
                if (item.retry_at && item.retry_at <= now)
                {
                    make_ready(item);
                }
                else
                {
                    note(item.retry_at);
                }
            }
        }
    }

    // ---- Control -----------------------------------------------------------

    // 0: cancelled, its answer says so. Otherwise a negative error: unknown or
    // taken, an attempt under way whose outcome stands, or already decided.
    i64 cancel(u64 id)
    {
        auto* item = find(id);
        return item ? stop(*item) : -OK_ENOENT;
    }

    void shutdown()
    {
        closed_ = true;
        for (u32 i = 0; i < depth_; ++i)
        {
            auto& item = at(static_cast<u16>(i));
            if (item.state == OperationState::ready || item.state == OperationState::waiting
                || item.state == OperationState::active)
            {
                static_cast<void>(stop(item));
            }
        }
    }

    // A descriptor went. The next attempt of its operations finds out. True
    // if there is one.
    bool descriptor_closed(i32 fd, u16 description)
    {
        bool found = false;
        for (u16 i = depth_ ? targets_[description % targets_.size()].first : none; i != none; i = at(i).after)
        {
            const auto& item = at(i);
            if (item.description == description && item.request.fd == fd)
            {
                found |= announce(i, item.request.id);
            }
        }
        return found;
    }

    // ---- Answers -------------------------------------------------------------

    // Copies answers without taking them: those after the slot `last`, or the
    // oldest ones. Leaves the last one copied in `last`.
    usize peek(std::span<eq_result> output, u16& last)
    {
        usize count = 0;
        for (u16 i = last == none ? done_.first : at(last).next; i != none && count < output.size(); i = at(i).next)
        {
            const auto& item = at(i);
            last = i;
            output[count++] = {item.request.id, item.request.user_data, item.result, item.result_flags, 0};
        }
        return count;
    }

    // The oldest answer, for the driver to unwatch before take().
    [[nodiscard]] Operation* oldest()
    {
        return done_.empty() ? nullptr : &at(done_.first);
    }

    void take(Operation& item)
    {
        remove(done_, item);
        unchain(item);
        recycle(item);
    }

private:
    static bool expired(const Operation& item, u64 now)
    {
        return item.request.deadline && item.request.deadline <= now;
    }

    void note(u64 time)
    {
        if (time && time < due_)
        {
            due_ = time;
        }
    }

    // One stream direction or accept queue answers in submission order.
    static bool same_lane(const Operation& a, const Operation& b)
    {
        return a.description == b.description && a.request.op == b.request.op && a.request.op != EQ_WATCH;
    }

    bool preceded(const Operation& item)
    {
        for (u16 i = item.before; i != none; i = at(i).before)
        {
            if (same_lane(at(i), item))
            {
                return true;
            }
        }
        return false;
    }

    // An answered operation lets the next one of its lane try.
    void leave_target(Operation& item)
    {
        if (item.description == none)
        {
            return;
        }
        auto& target = targets_[item.description % targets_.size()];
        (item.before == none ? target.first : at(item.before).after) = item.after;
        (item.after == none ? target.last : at(item.after).before) = item.before;
        // A watch has no lane, and one target may have a thousand of them.
        for (u16 i = item.request.op == EQ_WATCH ? none : item.after; i != none; i = at(i).after)
        {
            if (same_lane(at(i), item))
            {
                static_cast<void>(announce(i, at(i).request.id));
                break;
            }
        }
        item.before = item.after = none;
    }

    List& list_of(const Operation& item)
    {
        return item.request.op == EQ_ACCEPT ? accepts_ : ready_;
    }

    void make_ready(Operation& item)
    {
        item.state = OperationState::ready;
        append(list_of(item), item);
    }

    void answer(Operation& item, i64 result)
    {
        item.result = result;
        item.state = OperationState::done;
        append(done_, item);
        leave_target(item);
    }

    i64 stop(Operation& item)
    {
        switch (item.state)
        {
            case OperationState::ready:
                remove(list_of(item), item);
                [[fallthrough]];
            case OperationState::waiting:
                answer(item, -OK_ECANCELED);
                return 0;
            case OperationState::active:
                if (item.stop)
                {
                    return -OK_EALREADY;
                }
                item.stop = OK_ECANCELED;
                return -OK_EINPROGRESS;
            default:
                return -OK_EALREADY;
        }
    }

    void append(List& list, Operation& item)
    {
        item.previous = list.last;
        item.next = none;
        (list.last == none ? list.first : at(list.last).next) = item.index;
        list.last = item.index;
    }

    void remove(List& list, Operation& item)
    {
        (item.previous == none ? list.first : at(item.previous).next) = item.next;
        (item.next == none ? list.last : at(item.next).previous) = item.previous;
        item.previous = item.next = none;
    }

    void unchain(Operation& item)
    {
        auto* link = &chains_[item.request.id % chains_.size()];
        while (*link != item.index)
        {
            link = &at(*link).chain;
        }
        *link = item.chain;
    }

    void recycle(Operation& item)
    {
        const auto index = item.index;
        item = {};
        item.index = index;
        append(free_, item);
        --live_;
    }

    void clear()
    {
        for (auto*& page : pages_)
        {
            sched::release_file_page(pool_, page);
            page = nullptr;
        }
        depth_ = 0;
    }

    sched::FilePages* pool_{};
    std::array<Page*, (EQ_MAX_DEPTH + width - 1) / width> pages_{};
    std::array<u16, 256> chains_{};
    std::array<List, 128> targets_{};
    List free_{}, ready_{}, accepts_{}, done_{};
    u64 last_id_{};
    u64 due_{~u64{0}};
    u32 depth_{}, live_{};
    bool closed_{}, kicked_{};
};
} // namespace ok::event
