// SPDX-License-Identifier: MIT
#ifndef LIBLINUX_EXCHANGE_H
#define LIBLINUX_EXCHANGE_H

// Wire integers are little endian. No native or driver headers required.
typedef __UINT8_TYPE__ ll_u8;
typedef __UINT16_TYPE__ ll_u16;
typedef __UINT32_TYPE__ ll_u32;
typedef __UINT64_TYPE__ ll_u64;

#define LL_MAGIC 0x58454c4cu
#define LL_MAJOR 1u
#define LL_MINOR 0u
#define LL_X86_64 62u
#define LL_PAGE 4096u
#define LL_SLOTS 4u
#define LL_TICK_NS 10000000u
#define LL_SPLIT_BLOCK 1u
#define LL_ARENA_PAGES 4u
#define LL_CODE_BASE 0x40000000u
#define LL_SHARED_BASE 0x40004000u
#define LL_ARENA_BASE 0x40008000u
#define LL_DMA_BASE 0x4000c000u
#define LL_STACK_BASE 0x40010000u
#define LL_STACK_TOP 0x40014000u

enum ll_operation
{
    LL_HELLO = 1,
    LL_ALLOC,
    LL_FREE,
    LL_PCI_READ,
    LL_MMIO_READ,
    LL_MMIO_WRITE,
    LL_DMA,
    LL_BIND_QUEUE,
    LL_NOTIFY,
    LL_ARM,
    LL_WAIT,
    LL_IRQ_ACK,
    LL_STOP,
    LL_ABORT,
    LL_IRQ,
    LL_TIMER
};

enum ll_result
{
    LL_OK,
    LL_NO_MEMORY,
    LL_DENIED,
    LL_INVALID,
    LL_UNSUPPORTED
};

typedef struct ll_header
{
    ll_u32 magic;
    ll_u16 major;
    ll_u16 minor;
    ll_u32 size;
    ll_u32 target;
    ll_u32 offered;
    ll_u32 required;
    ll_u64 generation;
    ll_u64 device;
    ll_u32 page_size;
    ll_u32 tick_ns;
    ll_u32 slots;
    ll_u32 arena_pages;
    ll_u32 scenario;
    ll_u32 reserved;
} ll_header;

typedef struct ll_message
{
    ll_u16 size;
    ll_u16 operation;
    ll_u32 status;
    ll_u64 generation;
    ll_u64 sequence;
    ll_u64 handle;
    ll_u64 value;
    ll_u64 auxiliary;
    ll_u32 offset;
    ll_u32 length;
    ll_u32 flags;
    ll_u32 reserved;
} ll_message;

typedef struct ll_ring
{
    ll_u32 head;
    ll_u32 tail;
    ll_message slot[LL_SLOTS];
} ll_ring;

typedef struct ll_exchange
{
    ll_header header;
    ll_ring commands;
    ll_ring replies;
    ll_ring events;
} ll_exchange;

#if defined(__cplusplus)
#define LL_CHECK static_assert
#else
#define LL_CHECK _Static_assert
#endif
LL_CHECK(sizeof(ll_header) == 64 && __builtin_offsetof(ll_header, generation) == 24, "header");
LL_CHECK(sizeof(ll_message) == 64 && __builtin_offsetof(ll_message, offset) == 48, "message");
LL_CHECK(sizeof(ll_ring) == 264 && (LL_SLOTS & (LL_SLOTS - 1)) == 0, "ring");
LL_CHECK(sizeof(ll_exchange) == 856 && __builtin_offsetof(ll_exchange, events) == 592, "exchange");
#undef LL_CHECK

static inline ll_u16 ll_le16(ll_u16 n)
{
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_bswap16(n);
#else
    return n;
#endif
}

static inline ll_u32 ll_le32(ll_u32 n)
{
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_bswap32(n);
#else
    return n;
#endif
}

static inline ll_u64 ll_le64(ll_u64 n)
{
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_bswap64(n);
#else
    return n;
#endif
}

static inline int ll_compatible(const ll_header* h)
{
    return ll_le32(h->magic) == LL_MAGIC && ll_le16(h->major) == LL_MAJOR && ll_le32(h->size) == sizeof(ll_exchange)
           && ll_le32(h->target) == LL_X86_64 && (ll_le32(h->offered) & LL_SPLIT_BLOCK)
           && !(ll_le32(h->required) & ~LL_SPLIT_BLOCK) && h->generation && h->device
           && ll_le32(h->page_size) == LL_PAGE && ll_le32(h->tick_ns) == LL_TICK_NS && ll_le32(h->slots) == LL_SLOTS
           && ll_le32(h->arena_pages) == LL_ARENA_PAGES && !h->reserved;
}

// Single writer per index. Messages passed to these helpers are wire snapshots.
// 1 transfers ownership, 0 means full/empty, -1 means corrupt distance.
static inline int ll_put(ll_ring* ring, const ll_message* message)
{
    ll_u32 tail = ll_le32(__atomic_load_n(&ring->tail, __ATOMIC_RELAXED));
    ll_u32 used = tail - ll_le32(__atomic_load_n(&ring->head, __ATOMIC_ACQUIRE));
    if (used >= LL_SLOTS)
    {
        return used == LL_SLOTS ? 0 : -1;
    }
    ring->slot[tail & (LL_SLOTS - 1)] = *message;
    __atomic_store_n(&ring->tail, ll_le32(tail + 1), __ATOMIC_RELEASE);
    return 1;
}

static inline int ll_get(ll_ring* ring, ll_message* message)
{
    ll_u32 head = ll_le32(__atomic_load_n(&ring->head, __ATOMIC_RELAXED));
    ll_u32 used = ll_le32(__atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE)) - head;
    if (!used || used > LL_SLOTS)
    {
        return used ? -1 : 0;
    }
    *message = ring->slot[head & (LL_SLOTS - 1)];
    __atomic_store_n(&ring->head, ll_le32(head + 1), __ATOMIC_RELEASE);
    return 1;
}
#endif
