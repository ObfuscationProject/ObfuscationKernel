// SPDX-License-Identifier: MIT
#ifndef LIBLINUX_PCI_H
#define LIBLINUX_PCI_H

#include "split_net.h"

// A domain that programs one PCI function by itself. The kernel owns the
// configuration header, the interrupt routing and all page tables.
#define LL_PCI_MINOR 4u

// Bits of offered and required beside LL_SPLIT_BLOCK and LL_SPLIT_NET.
#define LL_PCI 4u
#define LL_ETHERNET 8u
#define LL_GRAPHICS 16u

// The image starts at LL_IMAGE_BASE and may use this much. Its heap lies elsewhere.
#define LL_PCI_IMAGE_PAGES 256u
#define LL_PCI_HEAP_BASE 0x80000000u
#define LL_PCI_HEAP_PAGES 2048u
// Device memory and coherent memory get their addresses from the kernel, inside these ranges.
#define LL_PCI_COHERENT_BASE 0x90000000u
#define LL_PCI_COHERENT_PAGES 2048u
#define LL_PCI_BAR_BASE 0xa0000000u
#define LL_PCI_BAR_PAGES 65536u
// The heap is contiguous for a device within each run. This read-only table
// of little-endian 64-bit words holds the bus address of every run.
#define LL_PCI_RUN 65536u
#define LL_PCI_RUNS_BASE 0x40180000u
#define LL_PCI_VECTORS_MAX 32u

enum ll_pci_operation
{
    // value: nanoseconds, auxiliary: frequency of the CPU's counter in hertz or zero
    LL_CLOCK = 48,
    // offset: BAR index. Reply value: bus address, auxiliary: size, flags: ll_pci_bar_flags
    LL_PCI_BAR,
    // offset, length 1, 2 or 4, flags: zero to read, one to write value
    LL_PCI_CONFIG,
    // offset: BAR index, value: first byte, length: bytes, flags: ll_pci_map_flags. Reply value: address
    LL_PCI_MAP,
    // value: address that LL_PCI_MAP returned
    LL_PCI_UNMAP,
    // length: bytes, value: highest bus address. Reply value: bus address, auxiliary: address
    LL_PCI_COHERENT,
    // value: address that LL_PCI_COHERENT returned
    LL_PCI_COHERENT_FREE,
    // length: vectors or zero to give them back, flags: ll_pci_vector_kinds to choose from.
    // Reply length: vectors, flags: their kind
    LL_PCI_VECTORS,
    // offset: vector, flags: one to mask
    LL_PCI_MASK,
    // flags: one to let the function start transfers
    LL_PCI_MASTER,
    // Function reset. Needs the vectors to be given back first
    LL_PCI_RESET
};

enum ll_pci_bar_flags
{
    LL_PCI_BAR_IO = 1,
    LL_PCI_BAR_WIDE = 2,
    LL_PCI_BAR_PREFETCH = 4
};

enum ll_pci_map_flags
{
    LL_PCI_WRITE_COMBINING = 1
};

// An LL_IRQ event carries one bit per vector in auxiliary. A message vector is
// an edge. An INTx line stays masked after its event until LL_PCI_MASK opens it.
enum ll_pci_vector_kinds
{
    LL_PCI_INTX = 1,
    LL_PCI_MSI = 2,
    LL_PCI_MSIX = 4
};

// Follows the 64-byte manifest of a package. All ones match any subsystem.
typedef struct ll_pci_match
{
    ll_u32 id, subsystem, class_code, class_mask;
} ll_pci_match;

#define LL_PCI_MATCHES 256u

static inline int ll_pci_compatible(const ll_header* h, ll_u32 target)
{
    const ll_u32 required = ll_le32(h->required), heap = ll_le32(h->arena_pages);
    return ll_le32(h->magic) == LL_MAGIC && ll_le16(h->major) == LL_MAJOR && ll_le16(h->minor) >= LL_PCI_MINOR
           && ll_le32(h->size) == sizeof(ll_exchange) && ll_le32(h->target) == target && (required & LL_PCI)
           && !(required & ~(LL_PCI | LL_ETHERNET | LL_GRAPHICS)) && (ll_le32(h->offered) & required) == required && h->generation
           && h->device && ll_le32(h->page_size) == LL_PAGE && ll_le32(h->tick_ns) == LL_TICK_NS
           && ll_le32(h->slots) == LL_SLOTS && heap && heap <= LL_PCI_HEAP_PAGES && !(heap % (LL_PCI_RUN / LL_PAGE))
           && !h->reserved;
}
#endif
