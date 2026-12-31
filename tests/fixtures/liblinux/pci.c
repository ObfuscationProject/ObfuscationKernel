// SPDX-License-Identifier: MIT
// Drives QEMU's teaching device (docs/specs/edu.rst): registers, both kinds of
// interrupt and a transfer each way. No service, so it stops by itself.
#include "liblinux/pci.h"

#ifdef LL_HOST
extern ll_exchange* ll_pci_wire(void);
extern ll_net* ll_pci_net(void);
extern void ll_pci_enter(void);
extern ll_u64 ll_pci_read(ll_u64 address, unsigned width);
extern void ll_pci_write(ll_u64 address, unsigned width, ll_u64 value);
extern void* ll_pci_memory(ll_u64 address);
#define WIRE ll_pci_wire()
#define NET ll_pci_net()
#define ENTRY ll_pci_entry
#define MEMORY(address) ll_pci_memory(address)
#else
#define WIRE ((ll_exchange*)LL_SHARED_BASE)
#define NET ((ll_net*)LL_NET_BASE)
#define ENTRY ll_entry
#define MEMORY(address) ((void*)(__UINTPTR_TYPE__)(address))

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

static ll_u64 ll_pci_read(ll_u64 address, unsigned width)
{
    (void)width;
    return *(volatile ll_u32*)MEMORY(address);
}

static void ll_pci_write(ll_u64 address, unsigned width, ll_u64 value)
{
    if (width == 8)
    {
        *(volatile ll_u64*)MEMORY(address) = value;
    }
    else
    {
        *(volatile ll_u32*)MEMORY(address) = (ll_u32)value;
    }
}
#endif

enum edu
{
    EDU_ID = 0x00,
    EDU_LIVE = 0x04,
    EDU_IRQ_STATUS = 0x24,
    EDU_IRQ_RAISE = 0x60,
    EDU_IRQ_ACK = 0x64,
    EDU_DMA_SOURCE = 0x80,
    EDU_DMA_TARGET = 0x88,
    EDU_DMA_COUNT = 0x90,
    EDU_DMA_COMMAND = 0x98,
    EDU_BUFFER = 0x40000,
    EDU_DMA_DONE = 0x100
};

struct driver
{
    ll_exchange* wire;
    ll_net* net;
    ll_u64 generation, device, sequence, event, registers;
    ll_message reply;
    ll_u32 interrupts, transfers, messages;
};

static ll_u32 request(struct driver* d, ll_message r)
{
    r.size = sizeof(r);
    r.generation = d->generation;
    r.sequence = ++d->sequence;
    r.handle = d->device;
    if (ll_put(&d->wire->commands, &r) != 1)
    {
        return ~0u;
    }
#ifdef LL_HOST
    ll_pci_enter();
#elif defined(__aarch64__)
    __asm__ volatile("svc #0x81" ::: "memory", "cc");
#else
    __asm__ volatile("int $0x81" ::: "memory", "cc");
#endif
    if (ll_get(&d->wire->replies, &d->reply) != 1 || d->reply.operation != r.operation
        || d->reply.sequence != r.sequence || d->reply.generation != d->generation)
    {
        return ~0u;
    }
    return d->reply.status;
}

#define CALL(d, ...) request((d), (ll_message){__VA_ARGS__})

// Waits for an interrupt and returns the device's reasons, or zero after half a second without one.
static ll_u32 interrupt(struct driver* d)
{
    ll_message event;
    if (CALL(d, .operation = LL_ARM, .value = 50) || CALL(d, .operation = LL_WAIT)
        || ll_get(&d->wire->events, &event) != 1 || event.generation != d->generation || event.sequence != ++d->event
        || event.operation != LL_IRQ || event.auxiliary != 1)
    {
        return 0;
    }
    const ll_u32 status = (ll_u32)ll_pci_read(d->registers + EDU_IRQ_STATUS, 4);
    ll_pci_write(d->registers + EDU_IRQ_ACK, 4, status);
    return CALL(d, .operation = LL_PCI_MASK, .flags = 0) ? 0 : status;
}

static int raise(struct driver* d, ll_u32 reason)
{
    ll_pci_write(d->registers + EDU_IRQ_RAISE, 4, reason);
    return interrupt(d) == reason;
}

static void transfer(struct driver* d, ll_u64 bus, ll_u32 count, int to_memory)
{
    ll_pci_write(d->registers + EDU_DMA_SOURCE, 8, to_memory ? EDU_BUFFER : bus);
    ll_pci_write(d->registers + EDU_DMA_TARGET, 8, to_memory ? bus : EDU_BUFFER);
    ll_pci_write(d->registers + EDU_DMA_COUNT, 8, count);
    ll_pci_write(d->registers + EDU_DMA_COMMAND, 8, to_memory ? 7 : 5);
}

static ll_u32 config(struct driver* d, ll_u32 offset, ll_u32 length)
{
    return CALL(d, .operation = LL_PCI_CONFIG, .offset = offset, .length = length) ? ~0u : (ll_u32)d->reply.value;
}

// The kernel's registers stay as they are. Writing back what is there is allowed.
static int refusals(struct driver* d)
{
    const ll_u32 bar = config(d, 0x10, 4);
    return CALL(d, .operation = LL_PCI_CONFIG, .offset = 0x10, .length = 4, .flags = 1, .value = bar ^ 0x100000u)
               == LL_DENIED
           && CALL(d, .operation = LL_PCI_CONFIG, .offset = 4, .length = 2, .flags = 1, .value = 0) == LL_DENIED
           && !CALL(d, .operation = LL_PCI_CONFIG, .offset = 0x10, .length = 4, .flags = 1, .value = bar)
           && config(d, 0x10, 4) == bar && !(config(d, 4, 2) & 4);
}

static int vectors(struct driver* d, ll_u32 kinds)
{
    return !CALL(d, .operation = LL_PCI_VECTORS, .length = 1, .flags = kinds) && d->reply.length == 1
           && d->reply.flags == kinds && raise(d, 1) && raise(d, 6);
}

static const char* serve(struct driver* d)
{
#ifdef LL_HOST
    const ll_u32 target = d->wire->header.target;
#elif defined(__aarch64__)
    const ll_u32 target = LL_AARCH64;
#else
    const ll_u32 target = LL_X86_64;
#endif
    if (!ll_pci_compatible(&d->wire->header, target) || CALL(d, .operation = LL_HELLO))
    {
        return "hello";
    }
    if (config(d, 0, 4) != 0x11e81234u || CALL(d, .operation = LL_PCI_BAR) || d->reply.auxiliary != 0x100000
        || d->reply.flags || CALL(d, .operation = LL_PCI_MAP, .length = LL_PAGE))
    {
        return "registers";
    }
    d->registers = d->reply.value;
    ll_pci_write(d->registers + EDU_LIVE, 4, 0x5aa50ff0);
    if (ll_pci_read(d->registers + EDU_ID, 4) != 0x010000ed
        || (ll_u32)ll_pci_read(d->registers + EDU_LIVE, 4) != ~0x5aa50ff0u)
    {
        return "identity";
    }
    if (!refusals(d))
    {
        return "configuration";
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
        return "guard";
    }
#endif
    if (CALL(d, .operation = LL_CLOCK) || !d->reply.value)
    {
        return "clock";
    }
    if (CALL(d, .operation = LL_PCI_COHERENT, .length = 2 * LL_PAGE, .value = 0xffffffffu) || !d->reply.value)
    {
        return "memory";
    }
    const ll_u64 bus = d->reply.value, address = d->reply.auxiliary;
    volatile ll_u8* memory = MEMORY(address);
    if (CALL(d, .operation = LL_PCI_MASTER, .flags = 1) || !vectors(d, LL_PCI_INTX))
    {
        return "line interrupt";
    }
    d->interrupts = 2;
    for (ll_u32 i = 0; i < 1024; ++i)
    {
        memory[i] = (ll_u8)(i * 7 + 3);
    }
    transfer(d, bus, 1024, 0);
    if (d->wire->header.scenario == 3)
    {
        transfer(d, bus + LL_PAGE, 1024, 1);
        return "stopped during a transfer";
    }
    if (interrupt(d) != EDU_DMA_DONE)
    {
        return "transfer to the device";
    }
    transfer(d, bus + LL_PAGE, 1024, 1);
    // The heap's second run has its own bus address.
    const ll_u64 run = ((const volatile ll_u64*)MEMORY(LL_PCI_RUNS_BASE))[1];
    volatile ll_u8* heap = MEMORY(LL_PCI_HEAP_BASE + LL_PCI_RUN);
    if (interrupt(d) != EDU_DMA_DONE || heap[100])
    {
        return "transfer from the device";
    }
    transfer(d, run, 512, 1);
    if (interrupt(d) != EDU_DMA_DONE)
    {
        return "transfer to the heap";
    }
    for (ll_u32 i = 0; i < 1024; ++i)
    {
        if (memory[LL_PAGE + i] != (ll_u8)(i * 7 + 3) || heap[i] != (i < 512 ? (ll_u8)(i * 7 + 3) : 0))
        {
            return "transferred data";
        }
    }
    d->transfers = 3;
    if (CALL(d, .operation = LL_PCI_VECTORS))
    {
        return "vectors";
    }
    // Not every machine routes messages. Without them the line has to do.
    const ll_u32 granted = CALL(d, .operation = LL_PCI_VECTORS, .length = 1, .flags = LL_PCI_MSI);
    if (granted != LL_UNSUPPORTED && (granted || !raise(d, 9) || CALL(d, .operation = LL_PCI_VECTORS)))
    {
        return "message interrupt";
    }
    d->messages = granted ? 0 : 1;
    if (CALL(d, .operation = LL_PCI_MASTER) || CALL(d, .operation = LL_PCI_COHERENT_FREE, .value = address)
        || CALL(d, .operation = LL_PCI_UNMAP, .value = d->registers))
    {
        return "release";
    }
    return 0;
}

static ll_u32 append(char* text, ll_u32 at, const char* from)
{
    while (*from && at + 1 < LL_TEXT_MAX)
    {
        text[at++] = *from++;
    }
    text[at] = 0;
    return at;
}

void ENTRY(void)
{
    struct driver d = {0};
    d.wire = WIRE;
    d.net = NET;
    d.generation = d.wire->header.generation;
    d.device = d.wire->header.device;
    const char* failure = serve(&d);
    char* text = d.net->text;
    if (failure)
    {
        (void)append(text, append(text, 0, "failed: "), failure);
    }
    else
    {
        const char counts[] =
            {(char)('0' + d.interrupts), 0, (char)('0' + d.transfers), 0, (char)('0' + d.messages), 0};
        ll_u32 at = append(text, append(text, 0, "line="), counts);
        at = append(text, append(text, at, " transfers="), counts + 2);
        (void)append(text, append(text, at, " messages="), counts + 4);
    }
    (void)CALL(&d, .operation = failure ? LL_ABORT : LL_STOP);
#ifndef LL_HOST
    __builtin_trap();
#endif
}
