// SPDX-License-Identifier: MIT
#ifndef LIBLINUX_GRAPHICS_H
#define LIBLINUX_GRAPHICS_H

#include "pci.h"

// A domain that serves the files of a graphics card and shows the picture of the native desktop.
#define LL_GRAPHICS_MINOR 5u

// The region between the exchange and the image: the record below, then the window for copies.
#define LL_GRAPHICS_BASE LL_NET_BASE
#define LL_REQUESTS 64u
#define LL_NODES 8u
#define LL_WINDOW_OFFSET 0x3000u
#define LL_WINDOW 65536u
#define LL_GRAPHICS_BYTES (LL_WINDOW_OFFSET + LL_WINDOW)

// Page sets that the domain asked to see.
#define LL_VIEW_BASE 0x100000000ull
#define LL_VIEW_BYTES 0x100000000ull
#define LL_SET_MAX (1u << 22)
#define LL_SET_PAGES_MAX (1u << 20)
#define LL_NOBODY 0xffffffffu

// offset is always the place of the request that the call belongs to, or LL_NOBODY.
enum ll_graphics_operation
{
    // Ends a request. value: a result or a negative Linux error. For LL_FILE_MAP also flags:
    // ll_map_flags, auxiliary: bus address, or the set above 32 bits and its first page below
    LL_REPLY = 64,
    // value: address in the program, length: bytes, at most the window. LL_DENIED for a bad address
    LL_COPY_IN,
    LL_COPY_OUT,
    // flags: Linux open flags. Reply value: a free descriptor
    LL_FD_RESERVE,
    // value: descriptor. Never refused
    LL_FD_CANCEL,
    // value: descriptor, auxiliary: file, flags: Linux open flags. Never refused. If the program has
    // closed the descriptor or is gone, a release of the file follows
    LL_FD_INSTALL,
    // value: descriptor. Reply auxiliary: file. LL_DENIED for a file of others
    LL_FD_FIND,
    // value: file. Its answer to the last LL_FILE_POLL may have changed
    LL_FILE_WAKE,
    // value: offset, auxiliary: bytes. No program keeps a mapping of this part of the device
    LL_FILE_UNMAP,
    // length: pages. Reply value: set
    LL_PAGES_GET,
    // value: set, auxiliary: first page, length: at most LL_WINDOW / 8. Their bus addresses go to the window
    LL_PAGES_BUS,
    // value: set
    LL_PAGES_PUT,
    // value: set, flags: ll_memory. Reply value: address
    LL_PAGES_MAP,
    // value: set
    LL_PAGES_UNMAP,
    // The record of the screen or the state of the outputs is new
    LL_SCREEN_NEW,
    // Events. offset: place of the request, auxiliary: its number
    LL_REQUEST,
    // The program behind it has a signal
    LL_CANCEL
};

enum ll_request_kind
{
    // argument: major and minor number as Linux packs them, flags: Linux open flags. Result: file
    LL_FILE_OPEN = 1,
    // No reply. length: how often the file was opened or installed. So many references go: it has
    // no descriptor and no mapping any more, unless it was installed again in the meantime
    LL_FILE_RELEASE,
    // command, argument
    LL_FILE_IOCTL,
    // argument: address, length
    LL_FILE_READ,
    // argument: offset, command: 0 for the start, 1 for the position, 2 for the end. Result: position
    LL_FILE_SEEK,
    // command: events that somebody waits for. Result: events that are there
    LL_FILE_POLL,
    // argument: address, length, offset: in the file, flags: PROT bits. Result: number of the mapping
    LL_FILE_MAP,
    // No reply. command: number of a mapping that no program has any more
    LL_MAP_RELEASE,
    // offset: x and y, length: width and height, each in 32 bits, x and width low. The picture is in the screen's set
    LL_SCREEN_SHOW
};

enum ll_request_flags
{
    // The program has the rights of an administrator.
    LL_ADMIN = 0x80000000u
};

enum ll_memory
{
    LL_CACHED,
    LL_COMBINED,
    LL_DEVICE
};

enum ll_map_flags
{
    LL_MAP_MEMORY = 3, // ll_memory
    LL_MAP_SET = 4,
    LL_MAP_WRITE = 8
};

typedef struct ll_request_record
{
    ll_u64 number, argument, offset, length;
    ll_u32 kind, file, command, flags;
    // The process, and its name for messages.
    ll_u32 process, reserved;
    char name[16];
} ll_request_record;

typedef struct ll_node
{
    // Below /dev. Empty when the place is free.
    char name[24];
    ll_u32 device, reserved;
} ll_node;

typedef struct ll_screen
{
    // Zero without a picture. Changes with every new record.
    ll_u32 serial;
    ll_u32 width, height, pitch, format, refresh, set, reserved;
} ll_screen;

typedef struct ll_graphics
{
    // The generation of the domain once everything is there.
    ll_u64 generation;
    ll_node nodes[LL_NODES];
    ll_screen screen;
    char text[LL_TEXT_MAX];
    ll_request_record requests[LL_REQUESTS];
} ll_graphics;

#if defined(__cplusplus)
#define LL_CHECK static_assert
#else
#define LL_CHECK _Static_assert
#endif
LL_CHECK(sizeof(ll_request_record) == 72 && sizeof(ll_node) == 32 && sizeof(ll_screen) == 32, "graphics records");
LL_CHECK(sizeof(ll_graphics) == 424 + 72 * LL_REQUESTS && sizeof(ll_graphics) <= LL_WINDOW_OFFSET, "graphics");
LL_CHECK(LL_GRAPHICS_BASE + LL_GRAPHICS_BYTES <= LL_IMAGE_BASE, "graphics region");
#undef LL_CHECK

static inline int ll_graphics_compatible(const ll_header* h, ll_u32 target)
{
    return ll_le16(h->minor) >= LL_GRAPHICS_MINOR && ll_le32(h->required) == (LL_PCI | LL_GRAPHICS)
           && ll_pci_compatible(h, target);
}
#endif
