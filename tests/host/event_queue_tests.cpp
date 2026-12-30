// The operation table of an event queue (ok/event/queue.hpp), scope=model:
// no attempt, wait or copy runs here.
#include "ok/event/queue.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <random>
#include <vector>

using namespace ok;
using namespace ok::event;

#define CHECK(value)                                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(value))                                                                                                  \
        {                                                                                                              \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #value);                                                \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{
constexpr u64 forever = ~u64{0};

u16 submit(OperationQueue& queue, u64 id, u16 op = EQ_RECV, u64 deadline = 0, i32 fd = 3)
{
    std::array<u16, 1> slot{};
    CHECK(queue.reserve(slot));
    auto& item = queue.at(slot[0]);
    item.request.id = id;
    item.request.user_data = id * 7;
    item.request.op = op;
    item.request.deadline = deadline;
    item.request.fd = fd;
    item.description = static_cast<u16>(fd);
    CHECK(queue.admit(slot));
    return slot[0];
}

eq_result take(OperationQueue& queue)
{
    std::array<eq_result, 1> answer{};
    u16 last = Operation::none;
    CHECK(queue.peek(answer, last) == 1);
    CHECK(queue.oldest()->request.id == answer[0].id);
    queue.take(*queue.oldest());
    return answer[0];
}

void admission()
{
    OperationQueue queue;
    CHECK(queue.open(nullptr, 0).code() == StatusCode::invalid_argument);
    CHECK(queue.open(nullptr, EQ_MAX_DEPTH + 1).code() == StatusCode::invalid_argument);
    CHECK(queue.open(nullptr, 3));
    CHECK(queue.open(nullptr, 3).code() == StatusCode::busy);
    CHECK(queue.due() == forever);

    std::array<u16, 4> many{};
    CHECK(queue.reserve(many).code() == StatusCode::argument_list_too_long);
    std::array<u16, 2> pair{};
    CHECK(queue.reserve(pair));
    queue.at(pair[0]).request.id = 5;
    queue.at(pair[1]).request.id = 5;
    CHECK(queue.admit(pair).code() == StatusCode::invalid_argument);
    CHECK(!queue.has_ready() && !queue.find(5));
    queue.withdraw(pair);
    CHECK(queue.live() == 0);

    submit(queue, 5);
    std::array<u16, 1> one{};
    CHECK(queue.reserve(one));
    queue.at(one[0]).request.id = 4; // Stale, though never used.
    CHECK(queue.admit(one).code() == StatusCode::invalid_argument);
    queue.withdraw(one);
    submit(queue, 6);
    submit(queue, 1000);
    CHECK(queue.reserve(one).code() == StatusCode::would_block);
    // An answer keeps its place until it is taken.
    CHECK(queue.cancel(6) == 0);
    CHECK(queue.reserve(one).code() == StatusCode::would_block);
    CHECK(take(queue).result == -OK_ECANCELED);
    CHECK(queue.cancel(6) == -OK_ENOENT);
    CHECK(queue.reserve(one));
    // A bad target answers at once with its saved error.
    queue.at(one[0]).request.id = 1001;
    queue.at(one[0]).result = -OK_EBADF;
    CHECK(queue.admit(one));
    const auto bad = take(queue);
    CHECK(bad.id == 1001 && bad.result == -OK_EBADF);
}

void attempts()
{
    OperationQueue queue;
    CHECK(queue.open(nullptr, 64));
    const auto first = submit(queue, 1);
    submit(queue, 2, EQ_ACCEPT);
    submit(queue, 3, EQ_SEND);
    auto* item = queue.begin(0, false);
    CHECK(item && item->request.id == 1);
    // An announcement during the attempt is not lost.
    CHECK(queue.announce(first, 1));
    queue.park(*item, 0);
    CHECK(item->state == OperationState::ready);
    CHECK(queue.begin(0, false)->request.id == 3);
    CHECK(queue.begin(0, false) == item);
    queue.park(*item, 0);
    CHECK(item->state == OperationState::waiting);
    CHECK(!queue.has_ready() && queue.has_accepts());
    CHECK(!queue.announce(first, 9) && !queue.announce(60, 1) && !queue.announce(0xfff0, 1));
    CHECK(queue.announce(first, 1) && queue.announce(first, 1));
    CHECK(queue.begin(0, false) == item);
    queue.finish(*item, 320);
    CHECK(!queue.announce(first, 1));
    CHECK(queue.cancel(1) == -OK_EALREADY);
    const auto answer = take(queue);
    CHECK(answer.id == 1 && answer.user_data == 7 && answer.result == 320);

    item = queue.begin(0, true);
    CHECK(item && item->request.id == 2);
    queue.defer(*item);
    CHECK(queue.has_accepts());
    // A closed descriptor sends its operations to an attempt.
    item = queue.begin(0, true);
    queue.park(*item, 0);
    CHECK(!queue.descriptor_closed(4, 3) && !queue.has_accepts());
    CHECK(queue.descriptor_closed(3, 3) && queue.has_accepts());
}

void stops()
{
    OperationQueue queue;
    CHECK(queue.open(nullptr, 8));
    submit(queue, 1);
    auto* item = queue.begin(0, false);
    CHECK(queue.cancel(1) == -OK_EINPROGRESS);
    CHECK(queue.cancel(1) == -OK_EALREADY);
    queue.finish(*item, 12); // The transfer happened: it is the answer.
    CHECK(take(queue).result == 12);

    submit(queue, 2);
    item = queue.begin(0, false);
    CHECK(queue.cancel(2) == -OK_EINPROGRESS);
    queue.park(*item, 0);
    CHECK(take(queue).result == -OK_ECANCELED);

    submit(queue, 3);
    item = queue.begin(0, false);
    CHECK(queue.cancel(3) == -OK_EINPROGRESS);
    queue.defer(*item);
    CHECK(take(queue).result == -OK_ECANCELED);

    submit(queue, 4, EQ_RECV, 100);
    submit(queue, 5, EQ_ACCEPT, 50);
    submit(queue, 6, EQ_RECV, 200);
    CHECK(queue.due() == 50);
    CHECK(queue.begin(100, false)->request.id == 6);
    CHECK(take(queue).result == -OK_ETIMEDOUT);
    queue.expire(100);
    CHECK(take(queue).id == 5);
    CHECK(queue.due() == 200);
    queue.park(*queue.find(6), 150);
    CHECK(queue.find(6)->state == OperationState::waiting);
    queue.expire(200);
    CHECK(take(queue).result == -OK_ETIMEDOUT);

    // A watch without a channel comes back at its retry time.
    submit(queue, 7, EQ_WATCH);
    item = queue.begin(200, false);
    queue.park(*item, 200, 300);
    CHECK(queue.due() == 300);
    queue.expire(250);
    CHECK(!queue.has_ready());
    queue.expire(300);
    CHECK(queue.begin(300, false) == item);

    submit(queue, 8);
    submit(queue, 9, EQ_ACCEPT);
    queue.shutdown();
    std::array<u16, 1> one{};
    CHECK(queue.reserve(one).code() == StatusCode::broken_pipe);
    CHECK(take(queue).result == -OK_ECANCELED && take(queue).result == -OK_ECANCELED);
    CHECK(!queue.drained());
    queue.park(*item, 300);
    CHECK(take(queue).id == 7);
    CHECK(queue.drained());
}

// One direction of one stream is answered in submission order.
void lanes()
{
    OperationQueue queue;
    CHECK(queue.open(nullptr, 8));
    submit(queue, 1);
    submit(queue, 2);
    submit(queue, 3, EQ_SEND);
    submit(queue, 4, EQ_RECV, 0, 3 + 128); // Another target in the same bucket.
    submit(queue, 5, EQ_WATCH);
    submit(queue, 6);
    auto* first = queue.begin(0, false);
    CHECK(first->request.id == 1);
    CHECK(queue.begin(0, false)->request.id == 3);
    CHECK(queue.begin(0, false)->request.id == 4);
    CHECK(queue.begin(0, false)->request.id == 5);
    CHECK(!queue.begin(0, false));
    queue.park(*first, 0);
    // Announcing the second cannot overtake the first.
    CHECK(queue.announce(queue.find(2)->index, 2));
    CHECK(!queue.begin(0, false));
    CHECK(queue.cancel(2) == 0);
    CHECK(!queue.begin(0, false));
    CHECK(queue.announce(first->index, 1));
    CHECK(queue.begin(0, false) == first);
    queue.finish(*first, 10);
    CHECK(queue.begin(0, false)->request.id == 6);
    CHECK(queue.descriptor_closed(3, 3));
}

// Random schedules against a small oracle: one answer for each accepted id,
// in the order they were decided, and no slot is lost.
void schedules(u32 seed)
{
    std::mt19937 random(seed);
    OperationQueue queue;
    const u32 depth = 1 + random() % 70;
    CHECK(queue.open(nullptr, depth));
    std::map<u64, i64> expected; // Decided, not taken.
    std::deque<u64> order;
    std::vector<Operation*> active;
    std::map<u64, bool> stopped; // Active ids and whether a stop is latched.
    std::vector<u64> open_ids;
    u64 id = 0, now = 1;
    const auto decide = [&](u64 which, i64 result)
    {
        CHECK(!expected.contains(which));
        expected[which] = result;
        order.push_back(which);
        std::erase(open_ids, which);
    };
    for (int step = 0; step < 4000; ++step)
    {
        switch (random() % 8)
        {
            case 0:
            case 1:
            {
                std::array<u16, 1> slot{};
                if (queue.reserve(slot))
                {
                    auto& item = queue.at(slot[0]);
                    CHECK(!item.request.id && item.state == OperationState::reserved && !item.stop && !item.watched);
                    if (random() % 8 == 0)
                    {
                        queue.withdraw(slot);
                        break;
                    }
                    item.request.id = id += 1 + random() % 300;
                    item.request.op = random() % 3 ? EQ_RECV : EQ_ACCEPT;
                    item.description = static_cast<u16>(random() % 3 + (random() % 2) * 128);
                    CHECK(queue.admit(slot));
                    open_ids.push_back(id);
                }
                else
                {
                    CHECK(open_ids.size() + expected.size() == depth);
                }
                break;
            }
            case 2:
                if (auto* item = queue.begin(now, random() % 2))
                {
                    for (const auto* other : active)
                    {
                        CHECK(other->description != item->description || other->request.op != item->request.op);
                    }
                    active.push_back(item);
                    stopped[item->request.id] = false;
                }
                break;
            case 3:
            case 4:
                if (!active.empty())
                {
                    const auto at = random() % active.size();
                    auto* item = active[at];
                    active.erase(active.begin() + static_cast<long>(at));
                    const auto which = item->request.id;
                    const bool stop = stopped[which];
                    stopped.erase(which);
                    if (random() % 2)
                    {
                        queue.finish(*item, static_cast<i64>(which));
                        decide(which, static_cast<i64>(which));
                    }
                    else
                    {
                        queue.park(*item, now);
                        if (stop)
                        {
                            decide(which, -OK_ECANCELED);
                        }
                    }
                }
                break;
            case 5:
                if (!open_ids.empty())
                {
                    const auto which = open_ids[random() % open_ids.size()];
                    const auto held = stopped.find(which);
                    const auto answer = queue.cancel(which);
                    if (held == stopped.end())
                    {
                        CHECK(answer == 0);
                        decide(which, -OK_ECANCELED);
                    }
                    else
                    {
                        CHECK(answer == (held->second ? -OK_EALREADY : -OK_EINPROGRESS));
                        held->second = true;
                    }
                }
                break;
            case 6:
                for (u16 i = 0; i < depth; ++i)
                {
                    if (random() % 4 == 0 && queue.at(i).request.id)
                    {
                        static_cast<void>(queue.announce(i, queue.at(i).request.id));
                    }
                }
                break;
            default:
            {
                std::array<eq_result, 5> answers{};
                u16 last = Operation::none;
                usize count = queue.peek(std::span{answers}.first(1 + random() % 2), last);
                count += queue.peek(std::span{answers}.subspan(count, random() % 3), last);
                CHECK(count == std::min(order.size(), count) && (count || order.empty()));
                for (usize i = 0; i < count; ++i)
                {
                    CHECK(answers[i].id == order.front() && answers[i].result == expected[order.front()]);
                    expected.erase(order.front());
                    order.pop_front();
                    queue.take(*queue.oldest());
                    CHECK(!queue.find(answers[i].id));
                }
                break;
            }
        }
        CHECK(queue.live() == open_ids.size() + expected.size());
        CHECK(queue.has_answers() == !order.empty());
    }
}
} // namespace

int main()
{
    admission();
    attempts();
    stops();
    lanes();
    for (u32 seed = 1; seed <= 200; ++seed)
    {
        schedules(seed);
    }
    std::puts("PASS event queue operation table scope=model");
}
