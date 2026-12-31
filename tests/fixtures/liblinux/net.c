// SPDX-License-Identifier: MIT
// Virtio 1.2 sections 2.7 and 5.1. One split pair, no offloads.
#include "liblinux/split_net.h"

#ifdef LL_HOST
extern ll_exchange* ll_net_wire(void);
extern ll_net* ll_net_data(void);
extern ll_net_buffer* ll_net_dma(ll_u32 id);
extern void ll_net_enter(void);
#define WIRE ll_net_wire()
#define NET ll_net_data()
#define BUFFER(i) ll_net_dma(i)
#define ENTRY ll_net_entry
#else
#define WIRE ((ll_exchange*)LL_SHARED_BASE)
#define NET ((ll_net*)LL_NET_BASE)
#define BUFFER(i) ((ll_net_buffer*)(__UINTPTR_TYPE__)(LL_NET_DMA + (i) * LL_PAGE))
#define ENTRY ll_entry

// Some targets lower aggregate initialization to freestanding calls.
void* memset(void* dst, int byte, __SIZE_TYPE__ count)
{
    volatile ll_u8* out = dst;
    while (count--)
    {
        *out++ = (ll_u8)byte;
    }
    return dst;
}

void* memcpy(void* dst, const void* src, __SIZE_TYPE__ count)
{
    volatile ll_u8* out = dst;
    const ll_u8* in = src;
    while (count--)
    {
        *out++ = *in++;
    }
    return dst;
}
#endif

struct queue
{
    ll_u64 lease, address;
    ll_u16 next, busy;
};

struct driver
{
    ll_exchange* wire;
    ll_net* net;
    ll_u64 generation, device, sequence, event;
    ll_message reply;
    struct queue queues[2];
};

static int call(struct driver* d, ll_u16 op, ll_u64 handle, ll_u32 offset, ll_u64 value)
{
    ll_message r = {0};
    r.size = sizeof(r);
    r.operation = op;
    r.generation = d->generation;
    r.sequence = ++d->sequence;
    r.handle = handle;
    r.offset = offset;
    r.value = value;
    if (ll_put(&d->wire->commands, &r) != 1)
    {
        return 0;
    }
#ifdef LL_HOST
    ll_net_enter();
#elif defined(__aarch64__)
    __asm__ volatile("svc #0x81" ::: "memory", "cc");
#else
    __asm__ volatile("int $0x81" ::: "memory", "cc");
#endif
    return ll_get(&d->wire->replies, &d->reply) == 1 && d->reply.size == sizeof(r) && d->reply.operation == op
           && d->reply.generation == d->generation && d->reply.sequence == r.sequence && !d->reply.status;
}

static int config(struct driver* d)
{
    if (!call(d, LL_NET_CONFIG, d->device, 0, 0))
    {
        return 0;
    }
    ll_net_link* link = &d->net->link;
    link->generation = d->generation;
    for (unsigned i = 0; i < 6; ++i)
    {
        link->mac[i] = (ll_u8)(d->reply.value >> (8 * i));
    }
    link->up = (d->reply.value >> 48) & 1;
    return 1;
}

static int pump(struct driver* d, unsigned tx)
{
    struct queue* q = &d->queues[tx];
    ll_net_queue* ring = &d->net->queue[tx];
    ll_net_stats* stats = &d->net->link.stats;
    if (!call(d, LL_NET_POLL, q->lease, tx, 0))
    {
        return 0;
    }
    const ll_u16 used = __atomic_load_n(&ring->consumed, __ATOMIC_ACQUIRE);
    if ((ll_u16)(used - q->next) > LL_NET_COUNT)
    {
        return 0;
    }
    while (q->next != used)
    {
        const ll_used item = ring->used[q->next++ % LL_NET_COUNT];
        if (item.id >= LL_NET_COUNT || !(q->busy & (1u << item.id)))
        {
            return 0;
        }
        q->busy &= ~(1u << item.id);
        if (tx)
        {
            if (item.length)
            {
                return 0;
            }
            ++stats->tx_packets;
            stats->tx_bytes += ring->descriptors[item.id].length - 12;
        }
        else
        {
            const ll_net_buffer* b = BUFFER(item.id);
            // The number of buffers means nothing without merged buffers. Some devices leave it zero.
            if (item.length < 26 || item.length > sizeof(*b) || b->flags || b->segmentation)
            {
                return 0;
            }
            int sent = ll_frame_put(&d->net->rx, d->generation, b->frame, item.length - 12);
            if (sent < 0)
            {
                return 0;
            }
            if (sent)
            {
                ++stats->rx_packets;
                stats->rx_bytes += item.length - 12;
            }
            else
            {
                ++stats->rx_dropped;
            }
        }
    }
    ll_u16 available = ring->available;
    for (ll_u16 i = 0; i < LL_NET_COUNT; ++i)
    {
        if (q->busy & (1u << i))
        {
            continue;
        }
        ll_u32 length = sizeof(ll_net_buffer);
        if (tx)
        {
            ll_frame* frame;
            const int found = ll_frame_peek(&d->net->tx, d->generation, &frame);
            if (found < 0)
            {
                return 0;
            }
            if (!found)
            {
                break;
            }
            ll_net_buffer* b = BUFFER(LL_NET_COUNT + i);
            for (unsigned j = 0; j < 12; ++j)
            {
                ((ll_u8*)b)[j] = 0;
            }
            length = 12 + frame->length;
            for (unsigned j = 0; j < frame->length; ++j)
            {
                b->frame[j] = frame->data[j];
            }
            ll_frame_release(&d->net->tx);
        }
        ring->descriptors[i] = (ll_descriptor){q->address + i * LL_PAGE, length, tx ? 0 : 2, 0};
        ring->heads[available++ % LL_NET_COUNT] = i;
        q->busy |= 1u << i;
    }
    if (ring->available == available)
    {
        return 1;
    }
    __atomic_store_n(&ring->available, available, __ATOMIC_RELEASE);
    return call(d, LL_NOTIFY, q->lease, tx, 0);
}

static int serve(struct driver* d)
{
#ifdef LL_HOST
    const ll_u32 target = d->wire->header.target;
#elif defined(__aarch64__)
    const ll_u32 target = LL_AARCH64;
#else
    const ll_u32 target = LL_X86_64;
#endif
    if (!ll_net_compatible(&d->wire->header, target) || !call(d, LL_HELLO, d->device, 0, 0)
        || !call(d, LL_NET_FEATURES_READ, d->device, 0, 0) || (d->reply.value & LL_NET_FEATURES) != LL_NET_FEATURES
        || !call(d, LL_NET_NEGOTIATE, d->device, 0, LL_NET_FEATURES))
    {
        return 0;
    }
    for (unsigned i = 0; i < 2; ++i)
    {
        if (!call(d, LL_DMA, d->device, i, LL_NET_COUNT))
        {
            return 0;
        }
        d->queues[i].lease = d->reply.handle;
        d->queues[i].address = d->reply.value;
        if (!call(d, LL_BIND_QUEUE, d->reply.handle, i, 0))
        {
            return 0;
        }
    }
    if (!call(d, LL_NET_READY, d->device, 0, 0) || !config(d))
    {
        return 0;
    }
    for (;;)
    {
        if (!pump(d, 0) || !pump(d, 1))
        {
            return 0;
        }
#ifndef LL_HOST
        if (d->wire->header.scenario == 1)
        {
            for (;;)
            {
                __asm__ volatile("" ::: "memory");
            }
        }
        if (d->wire->header.scenario == 2)
        {
            *(volatile ll_u8*)(LL_STACK_BASE - 8) = 1;
            return 0;
        }
#endif
        ll_message event;
        if (!call(d, LL_ARM, d->device, 0, 1) || !call(d, LL_WAIT, d->device, 0, 0)
            || ll_get(&d->wire->events, &event) != 1 || event.size != sizeof(event) || event.generation != d->generation
            || event.sequence != ++d->event || event.status || event.handle != d->device)
        {
            return 0;
        }
        if (event.operation == LL_SHUTDOWN)
        {
            return 1;
        }
        if (event.operation == LL_IRQ)
        {
            if (!call(d, LL_IRQ_ACK, d->device, 0, event.sequence))
            {
                return 0;
            }
        }
        else if (event.operation != LL_TIMER && event.operation != LL_NET_WAKE)
        {
            return 0;
        }
        if (!config(d))
        {
            return 0;
        }
    }
}

void ENTRY(void)
{
    struct driver d = {0};
    d.wire = WIRE;
    d.net = NET;
    d.generation = d.wire->header.generation;
    d.device = d.wire->header.device;
    const int clean = serve(&d);
    (void)call(&d, clean ? LL_STOP : LL_ABORT, d.device, 0, 0);
#ifndef LL_HOST
    __builtin_trap();
#endif
}
