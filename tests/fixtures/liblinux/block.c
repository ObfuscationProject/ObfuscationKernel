// SPDX-License-Identifier: MIT
// Virtio 1.2, sections 2.7, 4.1 and 5.2. One read at a time.
#include "liblinux/split_block.h"

#ifdef LL_HOST
extern ll_exchange* ll_host_exchange(void);
extern ll_block_page* ll_host_dma(void);
extern ll_u8* ll_host_arena(void);
extern void ll_host_enter(void);
#define WIRE ll_host_exchange()
#define DMA ll_host_dma()
#define ARENA ll_host_arena()
#else
#define WIRE ((ll_exchange*)LL_SHARED_BASE)
#define DMA ((ll_block_page*)LL_DMA_BASE)
#define ARENA ((ll_u8*)LL_ARENA_BASE)
#endif

struct client
{
    ll_exchange* wire;
    ll_u64 generation, device, sequence, event;
    ll_message reply;
};

static int call(struct client* c, ll_u16 op, ll_u64 handle, ll_u32 offset, ll_u32 length, ll_u64 value)
{
    ll_message r = {0};
    r.size = sizeof(r);
    r.operation = op;
    r.sequence = ++c->sequence;
    r.generation = c->generation;
    r.handle = handle;
    r.offset = offset;
    r.length = length;
    r.value = value;
    if (ll_put(&c->wire->commands, &r) != 1)
    {
        return 0;
    }
#ifdef LL_HOST
    ll_host_enter();
#else
    // Check both integer and SIMD state across the call, including a parked wait.
    ll_u64 marker;
    __asm__ volatile("mov $0x52454144,%%r10d; movq %%r10,%%xmm15; int $0x81; "
                     "movq %%xmm15,%0; add %%r10,%0"
                     : "=r"(marker)::"r10", "xmm15", "memory", "cc");
    if (marker != 2u * 0x52454144u)
    {
        return 0;
    }
#endif
    const ll_message* reply = &c->reply;
    return ll_get(&c->wire->replies, &c->reply) == 1 && reply->size == sizeof(r) && reply->operation == op
           && reply->sequence == r.sequence && reply->generation == c->generation && reply->status == LL_OK;
}

static int write_reg(struct client* c, ll_u32 offset, ll_u32 width, ll_u32 value)
{
    return call(c, LL_MMIO_WRITE, c->device, offset, width, value);
}

static int configure(struct client* c, ll_u64 pin)
{
    const ll_u64 d = c->device;
    if (!call(c, LL_PCI_READ, d, 0, 4, 0) || c->reply.value != LL_PCI_ID || !write_reg(c, 20, 1, 1)
        || !write_reg(c, 20, 1, 3) || !write_reg(c, 0, 4, 0) || !call(c, LL_MMIO_READ, d, 4, 4, 0))
    {
        return 0;
    }
    const ll_u32 readonly = c->reply.value & 32u;
    return readonly && write_reg(c, 8, 4, 0) && write_reg(c, 12, 4, readonly) && write_reg(c, 0, 4, 1)
           && call(c, LL_MMIO_READ, d, 4, 4, 0) && (c->reply.value & 1) && write_reg(c, 8, 4, 1)
           && write_reg(c, 12, 4, 1) && write_reg(c, 20, 1, 11) && call(c, LL_MMIO_READ, d, 20, 1, 0)
           && c->reply.value == 11 && write_reg(c, 22, 2, 0) && call(c, LL_MMIO_READ, d, 24, 2, 0)
           && c->reply.value >= LL_QUEUE_SIZE && call(c, LL_BIND_QUEUE, pin, 0, 0, 0) && write_reg(c, 20, 1, 15);
}

static int wait_event(struct client* c, ll_u16 op, ll_u64 handle)
{
    ll_message event;
    return call(c, LL_WAIT, c->device, 0, 0, 0) && ll_get(&c->wire->events, &event) == 1 && event.size == sizeof(event)
           && event.operation == op && event.generation == c->generation && event.sequence == ++c->event
           && event.handle == handle && !event.status;
}

#ifndef LL_HOST
static void spin(void)
{
    for (;;)
    {
        __asm__ volatile("pause");
    }
}
#endif

static int exercise(struct client* c)
{
    const ll_u64 d = c->device;
    if (!ll_compatible(&c->wire->header) || !call(c, LL_HELLO, d, 0, 0, 0))
    {
        return 0;
    }
#ifndef LL_HOST
    if (c->wire->header.scenario == 1)
    {
        spin();
    }
    if (c->wire->header.scenario == 2)
    {
        __asm__ volatile("mov %0,%%rsp; push %%rax; ud2" ::"r"((ll_u64)LL_STACK_BASE) : "memory");
        __builtin_unreachable();
    }
#endif
    if (!call(c, LL_ALLOC, d, 0, 512, 0))
    {
        return 0;
    }
    const ll_u64 scratch = c->reply.handle;
    const ll_u32 off = c->reply.offset;
    if (off >= LL_PAGE * LL_ARENA_PAGES || off % LL_PAGE || !call(c, LL_ARM, d, 0, 0, 1)
        || !wait_event(c, LL_TIMER, c->reply.handle) || !call(c, LL_DMA, d, 0, LL_PAGE, 0))
    {
        return 0;
    }
    const ll_u64 pin = c->reply.handle;
    const ll_u64 base = c->reply.value;
    if (!configure(c, pin))
    {
        return 0;
    }
    ll_block_page* page = DMA;
    ll_u8* copy = ARENA + off;
    ll_descriptor* table = page->descriptors;
    table[0] = (ll_descriptor){base + LL_REQUEST_OFFSET, 16, 1, 1};
    table[1] = (ll_descriptor){base + LL_DATA_OFFSET, 512, 3, 2};
    table[2] = (ll_descriptor){base + LL_STATUS_OFFSET, 1, 2, 0};
    for (ll_u16 i = 0; i < 2; ++i)
    {
        // The zeroed request header selects read, sector zero.
        page->status = 0xff;
        page->heads[i] = 0;
        __atomic_store_n(&page->available, i + 1, __ATOMIC_RELEASE);
        if (!call(c, LL_NOTIFY, pin, 0, 0, 0))
        {
            return 0;
        }
#ifndef LL_HOST
        if (c->wire->header.scenario == 3)
        {
            spin();
        }
#endif
        if (!wait_event(c, LL_IRQ, d) || __atomic_load_n(&page->consumed, __ATOMIC_ACQUIRE) != i + 1
            || page->used[i].id != 0 || page->used[i].length != 513 || page->status)
        {
            return 0;
        }
        for (ll_u32 j = 0; j < 512; ++j)
        {
            const ll_u8 byte = page->data[j];
            if (byte != (ll_u8)(j ^ 0xa5) || (i && copy[j] != byte))
            {
                return 0;
            }
            copy[j] = byte;
            page->data[j] = 0;
        }
        if (!call(c, LL_IRQ_ACK, d, 0, 0, c->event))
        {
            return 0;
        }
    }
    return call(c, LL_FREE, scratch, off, 0, 0);
}

void ll_entry(void)
{
    ll_exchange* x = WIRE;
    struct client c = {.wire = x, .generation = x->header.generation, .device = x->header.device};
    const ll_u16 end = exercise(&c) ? LL_STOP : LL_ABORT;
    call(&c, end, c.device, 0, 0, 0);
#ifndef LL_HOST
    __asm__ volatile("ud2");
#endif
}
