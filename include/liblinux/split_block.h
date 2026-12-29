// SPDX-License-Identifier: MIT
#ifndef LIBLINUX_SPLIT_BLOCK_H
#define LIBLINUX_SPLIT_BLOCK_H

#include "exchange.h"

// Split block profile. The device sees a separate, supervisor-owned queue.
#define LL_PCI_ID 0x10421af4u
#define LL_SLOT 6u
#define LL_QUEUE_SIZE 8u
#define LL_REQUEST_OFFSET 512u
#define LL_DATA_OFFSET 1024u
#define LL_STATUS_OFFSET 1536u

typedef struct ll_descriptor
{
    ll_u64 address;
    ll_u32 length;
    ll_u16 flags;
    ll_u16 next;
} ll_descriptor;

typedef struct ll_used
{
    ll_u32 id;
    ll_u32 length;
} ll_used;

typedef struct ll_block_page
{
    ll_descriptor descriptors[LL_QUEUE_SIZE];
    ll_u16 flags;
    ll_u16 available;
    ll_u16 heads[LL_QUEUE_SIZE];
    ll_u8 reserved0[44];
    ll_u16 device_flags;
    ll_u16 consumed;
    ll_used used[LL_QUEUE_SIZE];
    ll_u8 reserved1[252];
    ll_u8 request[16];
    ll_u8 reserved2[496];
    ll_u8 data[512];
    ll_u8 status;
    ll_u8 reserved3[2559];
} ll_block_page;

#if defined(__cplusplus)
#define LL_CHECK static_assert
#else
#define LL_CHECK _Static_assert
#endif
LL_CHECK(sizeof(ll_descriptor) == 16 && sizeof(ll_used) == 8, "split queue");
LL_CHECK(
    __builtin_offsetof(ll_block_page, available) == 130 && __builtin_offsetof(ll_block_page, consumed) == 194,
    "indices"
);
LL_CHECK(__builtin_offsetof(ll_block_page, request) == LL_REQUEST_OFFSET, "request");
LL_CHECK(__builtin_offsetof(ll_block_page, data) == LL_DATA_OFFSET, "data");
LL_CHECK(
    __builtin_offsetof(ll_block_page, status) == LL_STATUS_OFFSET && sizeof(ll_block_page) == LL_PAGE,
    "block page"
);
#undef LL_CHECK
#endif
