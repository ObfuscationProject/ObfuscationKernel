// SPDX-License-Identifier: MIT
#ifndef LIBLINUX_SPLIT_NET_H
#define LIBLINUX_SPLIT_NET_H

#include "split_block.h"

#define LL_NET_MINOR 3u
#define LL_AARCH64 183u
#define LL_SPLIT_NET 2u
#define LL_NET_SLOT 8u
#define LL_NET_PCI_ID 0x10411af4u
#define LL_NET_COUNT 8u
#define LL_FRAME_MAX 1514u
#define LL_NET_BASE 0x40014000u
#define LL_NET_DMA 0x40020000u
// A driver image is linked for this place. program.ld describes its three loads.
#define LL_IMAGE_BASE 0x40040000u
#define LL_IMAGE_PAGES 64u
// Zeroed memory for the driver to divide, whole from the start of every generation.
#define LL_HEAP_BASE 0x40100000u
#define LL_HEAP_PAGES 256u
#define LL_TEXT_MAX 128u
#define LL_NET_FEATURES ((1ull << 32) | (1u << 16) | (1u << 5))

enum ll_net_operation
{
    LL_NET_FEATURES_READ = 32,
    LL_NET_NEGOTIATE,
    LL_NET_READY,
    LL_NET_CONFIG,
    LL_NET_POLL,
    LL_NET_WAKE,
    LL_SHUTDOWN
};

typedef struct ll_frame
{
    ll_u64 generation;
    ll_u32 sequence;
    ll_u16 length;
    ll_u16 reserved;
    ll_u8 data[LL_FRAME_MAX];
    ll_u8 padding[6];
} ll_frame;

typedef struct ll_frames
{
    ll_u32 head, tail;
    ll_frame slots[LL_NET_COUNT];
} ll_frames;

typedef struct ll_net_stats
{
    ll_u64 tx_packets, tx_bytes, rx_packets, rx_bytes, rx_dropped, tx_busy;
} ll_net_stats;

typedef struct ll_net_link
{
    ll_u64 generation;
    ll_u8 mac[6];
    ll_u8 up, reserved;
    ll_net_stats stats;
} ll_net_link;

// A proposal and completion mirror. Hardware cannot follow worker-owned links.
typedef struct ll_net_queue
{
    ll_descriptor descriptors[LL_NET_COUNT];
    ll_u16 available, heads[LL_NET_COUNT], consumed;
    ll_used used[LL_NET_COUNT];
    ll_u32 reserved;
} ll_net_queue;

typedef struct ll_net
{
    ll_net_link link;
    ll_frames tx, rx;
    ll_net_queue queue[2];
    // The domain's last line of text, for the supervisor's log when the domain ends.
    char text[LL_TEXT_MAX];
} ll_net;

typedef struct ll_net_buffer
{
    ll_u8 flags, segmentation;
    ll_u16 header_length, segment_size, checksum_start, checksum_offset, buffers;
    ll_u8 frame[LL_FRAME_MAX];
} ll_net_buffer;

#if defined(__cplusplus)
#define LL_CHECK static_assert
#else
#define LL_CHECK _Static_assert
#endif
LL_CHECK(sizeof(ll_frame) == 1536 && sizeof(ll_frames) == 12296, "frame ring");
LL_CHECK(sizeof(ll_net_stats) == 48 && sizeof(ll_net_link) == 64, "link");
LL_CHECK(sizeof(ll_net_queue) == 216 && sizeof(ll_net) == 25216, "network");
LL_CHECK(__builtin_offsetof(ll_net_buffer, frame) == 12 && sizeof(ll_net_buffer) == 1526, "modern header");
#undef LL_CHECK

static inline int ll_net_compatible(const ll_header* h, ll_u32 target)
{
    return ll_le32(h->magic) == LL_MAGIC && ll_le16(h->major) == LL_MAJOR && ll_le16(h->minor) >= LL_NET_MINOR
           && ll_le32(h->size) == sizeof(ll_exchange) && ll_le32(h->target) == target
           && (target == LL_X86_64 || target == LL_AARCH64) && (ll_le32(h->offered) & LL_SPLIT_NET)
           && ll_le32(h->required) == LL_SPLIT_NET && h->generation && h->device && ll_le32(h->page_size) == LL_PAGE
           && ll_le32(h->tick_ns) == LL_TICK_NS && ll_le32(h->slots) == LL_SLOTS
           && ll_le32(h->arena_pages) == LL_HEAP_PAGES && !h->reserved;
}

// A peek retains ownership until release. A short destination never consumes a frame.
static inline int ll_frame_peek(ll_frames* ring, ll_u64 generation, ll_frame** frame)
{
    ll_u32 head = ll_le32(__atomic_load_n(&ring->head, __ATOMIC_RELAXED));
    ll_u32 used = ll_le32(__atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE)) - head;
    if (!used || used > LL_NET_COUNT)
    {
        return used ? -1 : 0;
    }
    ll_frame* item = &ring->slots[head & (LL_NET_COUNT - 1)];
    if (!generation || ll_le64(item->generation) != generation || ll_le32(item->sequence) != head || item->reserved
        || ll_le16(item->length) < 14 || ll_le16(item->length) > LL_FRAME_MAX)
    {
        return -1;
    }
    *frame = item;
    return 1;
}

static inline void ll_frame_release(ll_frames* ring)
{
    ll_u32 head = ll_le32(__atomic_load_n(&ring->head, __ATOMIC_RELAXED));
    __atomic_store_n(&ring->head, ll_le32(head + 1), __ATOMIC_RELEASE);
}

static inline int ll_frame_put(ll_frames* ring, ll_u64 generation, const ll_u8* data, ll_u32 length)
{
    ll_u32 tail = ll_le32(__atomic_load_n(&ring->tail, __ATOMIC_RELAXED));
    ll_u32 used = tail - ll_le32(__atomic_load_n(&ring->head, __ATOMIC_ACQUIRE));
    if (!generation || !data || length < 14 || length > LL_FRAME_MAX || used > LL_NET_COUNT)
    {
        return -1;
    }
    if (used == LL_NET_COUNT)
    {
        return 0;
    }
    ll_frame* item = &ring->slots[tail & (LL_NET_COUNT - 1)];
    item->generation = ll_le64(generation);
    item->sequence = ll_le32(tail);
    item->length = ll_le16((ll_u16)length);
    item->reserved = 0;
    for (ll_u32 i = 0; i < length; ++i)
    {
        item->data[i] = data[i];
    }
    __atomic_store_n(&ring->tail, ll_le32(tail + 1), __ATOMIC_RELEASE);
    return 1;
}
#endif
