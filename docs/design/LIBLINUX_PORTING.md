# Porting a Linux network driver to liblinux

The first external target is one unchanged virtio-net driver, one CPU,
one split queue pair, MTU 1500 and complete checksummed Ethernet frames.
Use the [interface inventory](../modules/liblinux-virtio-net.md) to plan
the build. The [kernel contract](../modules/liblinux.md) describes the
smaller MIT C fixture that the kernel's own tests run. Passing its tests
proves neither Linux source compatibility nor correct behavior of the
external driver.

The kernel supervisor stays GPL-3.0. Only the MIT C exchange headers and
the independently written MIT fixtures cross the repository boundary.
Implement Linux-facing types, semantics and wrappers in the separate
MIT liblinux project. Keep the owner-supplied Linux tree, build inputs,
driver objects and their licences outside this repository. ObfuscationOS
selects packages and distribution policy through its matching SDK.
Never link kernel C++ objects or expose a native function pointer to
a driver. Keep the driver licence and the runtime licence distinct.
Drivers that program their own card follow the
[PCI function design](LIBLINUX_PCI.md). The next one is
[graphics](LIBLINUX_GRAPHICS.md).

## Bring-up order

Each row depends on the earlier ones. An entry marked **local** must
work inside the domain without a new native kernel call. **Gap** means
the current exchange or admission profile needs an extension before that
operation can be offered to an external driver.

| Stage | Facilities the MIT layer must supply | Exchange mapping and exit check |
| --- | --- | --- |
| 1. Build and admission | Compiler annotations, fixed-width and endian types, configuration, constants, error pointers, module tables, strings and diagnostics | **Local** declarations and an audited link map. Match machine, digest pair and layout before `LL_HELLO`. An image has code, constants, data and zeroed memory at a fixed place, at most 256 KiB, without relocations. A package file is trusted like a native module. **Gap** for signatures. Reject unexpected imports. |
| 2. Execution | One logical CPU, lists, atomics, barriers, reference counts, spin/IRQ-save pairs, mutexes, completions, per-CPU state and RCU | **Local** serialization and deferred callbacks on the single worker. Use acquire/release on shared indices. A logical interrupt disable defers a callback. It must leave physical watchdog interrupts enabled. Test nested masks, no sleeping in atomic sections and a suspended reader. |
| 3. Memory | Checked allocation, zeroing, pages, page fragments, scatterlists, DMA direction, mapping errors, coherent allocation and sync | **Local** allocator with accounting over the 1 MiB at `LL_HEAP_BASE`. `LL_DMA` grants eight page buffers per direction. Map or bounce a fragment into the correct lease, withhold CPU access after submission and unwind pins only after completion or a verified fence. |
| 4. Time and interrupts | Monotonic ticks, jiffies conversion, timer lists, delayed work, queue flush/cancel, IRQ registration, synchronization and affinity | Multiplex the earliest deadline onto `LL_ARM` and `LL_WAIT`. Dispatch `LL_TIMER`, `LL_NET_WAKE` or a generation-checked `LL_IRQ`. Match `LL_IRQ_ACK` before another call. **Local** pending bits survive disabled callbacks. Recheck both queues after enabling callbacks. Test coalescing, early wake, cancellation and peer silence. |
| 5. Virtio core | Device and driver registration, matching, feature tests, probe, config access, reset and removal | Read `LL_NET_FEATURES_READ`, require VERSION_1, MAC and STATUS, then `LL_NET_NEGOTIATE`. The supervisor owns PCI or MMIO access and reset. Snapshot MAC and carrier with `LL_NET_CONFIG`. Refuse an unstable snapshot or changed device identity. |
| 6. Virtqueues | Split descriptors, add/get/detach buffer, queue contexts, kick preparation, notification, used-index polling, broken queues | `LL_BIND_QUEUE` binds RX 0 and TX 1 by lease. `LL_NET_READY` completes setup. Publish checked proposals to `ll_net_queue`, then `LL_NOTIFY`. `LL_NET_POLL` returns completions and CPU ownership. **Local** cookies map heads to buffer owners. Test wrap, reordered heads, duplicate completion and rollback after each partial bind. |
| 7. Ethernet registration | Allocate net_device and private data, register/open/stop/unregister callbacks, RTNL, queue counts, MTU, MAC and carrier | Publish `ll_net_link` only after open and RX refill. Attach the native interface once. Keep MAC stable across restart, return zero credit during carrier loss and keep loopback usable. **Gap** for live MAC replacement or queue resizing. |
| 8. Packet paths | sk_buff lifetime, headroom, fragments, checksum handling, ndo_start_xmit, queue stop/wake, TX completion, NAPI polling, refill and statistics | Copy whole frames in `ll_net.tx` and `ll_net.rx`. Translate to the modern 12-byte device header in leased buffers. Count bytes without this header in `ll_net_stats`. Test the ownership rules below before enabling traffic. |
| 9. Teardown | Stop admission, disable polling, synchronize IRQ work, cancel timers, drain queues, remove, deferred frees and RCU barrier | On `LL_SHUTDOWN` unwind locally and issue `LL_STOP`. Use `LL_ABORT` on fatal failure. The kernel owns route removal, reset, translation retirement and zeroing. A fault must not require another callback. Test a crash with outstanding DMA and a refused reset. |

## Packet ownership

A native TX success means one complete frame has been copied. Returning
busy retains the original frame for retry. Once the Linux transmit
callback consumes a packet, keep a distinct token until local drop or
device completion. The fixture can submit every accepted frame and uses
hardware completion as the only normal credit return. **Gap** for an
explicit, generation-bound local-drop completion in a general port.
Never fabricate a device completion. Cap outstanding native credit at
eight and make the driver's own queue large enough for its wake threshold.
Reap the last short batch without waiting for an incoming packet.

On RX, validate the used size before looking at the header or packet.
Preserve the Ethernet header even when the driver pulls it into saved
headroom. Finish the copy before releasing the last fragment or recycling
a DMA buffer. A full RX exchange must not block TX reclaim. Record drops
and refill. A zero NAPI budget may reclaim TX only. Repoll on exact
budget exhaustion and recheck the used index after rearming to close
the notification race.

## External acceptance

Audit every included header, undefined reference and reachable callback
of the selected source and configuration. Disabled features can still
leave references. Refuse unsupported control queues, offloads, merged
buffers, multiqueue, XDP, suspend or migration explicitly. A success
stub cannot satisfy a reachable dependency.

Run the hosted ownership and fault cases on both target descriptions.
Then qualify each real target using the [guest procedure](../qualification/LIBLINUX.md),
an external peer, packet counters and payload comparisons. Include
interrupt suppression, carrier loss, stale completions, loopback traffic
through recovery, and bounded shutdown. Preserve evidence in
ObfuscationEvidence. The device protocol reference is
[Virtio 1.2, sections 2.7, 4.1, 4.2 and 5.1](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html).
