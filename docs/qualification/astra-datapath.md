# Alpha 2 kernel data paths

## Scope and counts

The input profiles are the caller's x86-64 release runs on one CPU with
icount, in `whole-e414249c/{pread4k,pipe4k,udp64}.txt`. The starting
costs per operation, including the syscall path, are 83,900 for pread,
59,800 for pwrite, 203,400 for a pipe round, 195,200 for a UNIX socket
round, 441,500 for UDP and 367,700 for TCP. The file, pipe and UNIX
payloads are 4 KiB and the IP payloads are 64 bytes.

The right column below is a **hosted instruction model** for the aligned
body of a contiguous 4 KiB run. It excludes setup, tails, page walks,
locks, dispatch and waits. It counts one repeated string iteration per
native word. The caller must measure the new guest costs separately.

| Path | Prior instructions per byte from the supplied profiles | New loop instructions per byte |
| --- | ---: | ---: |
| Shared file read through `settled` | about 9 | 0.375 |
| Shared file write to an allocated page | no separate sample | 0.375 |
| `copy_to_user` and `copy_from_user`, each | about 4 | 0.125 |
| `write_pipe_fragment` ring copy | about 16 | 0.125 |
| `read_pipe` ring copy | about 13 | 0.125 |
| Runtime `copy_bytes`, forward | about 4 | 0.125 |
| Private RAM fill | no separate sample | 0.125 |

The host probe wrapped `bulk::copy`, `move`, `fill`, `read_shared` and
`write_shared` with runtime sizes. GCC used C++23, `-O2 -ffreestanding
-fno-tree-vectorize -mgeneral-regs-only` and `OK_ARCH_TARGET_X86_64`.
In the disassembly both shared loops have four loads, four stores, two
pointer increments, a compare and a branch per 32 bytes. Forward RAM
copies use `rep movsq` and fills use `rep stosq`. The x86 and strict
selection objects have no unresolved helpers or recursive memory calls.

For pread and pwrite the aligned bodies cost 1,536 + 512 = 2,048
instructions per 4 KiB. The four pipe transfers also cost 2,048 in
this model. That leaves 3,952 and 12,952 instructions respectively
for the rest of the work up to the 6,000 and 15,000 thresholds.
These budgets do not establish a passing guest result.

## One direction of each transfer

| Operation | Payload copies in order | Why they remain |
| --- | --- | --- |
| pread | Shared frame to kernel chunk, chunk to user | The file lock protects the published interval. User publication may fault. RAM and ext4 fill the chunk directly, bypassing the provider's by-value file buffer. |
| pwrite | User to kernel chunk, chunk to shared frame | The input must be complete before an overwrite or extension can commit. The file can also be mapped into the caller. |
| Pipe | User to write scratch, scratch to ring, ring to read scratch, scratch to user | A fault must precede a write commitment. A reader releases the queue lock before user copyout and a writer may already reuse the consumed range. |
| UNIX stream | Same four transfers through the stream ring | Plain reads and writes use the pipe machinery. A receive with rights holds a preview until descriptor and byte publication can commit. |
| UNIX datagram | User vectors to scratch, scratch to record, record to preview, preview to user vectors | Record limits, credentials, rights, peek, truncation and publication are one transaction. |
| UDP loopback | User directly to spare datagram slot, detached slot directly to user | Two index exchanges replace the queue insertion and dequeue snapshots. Linux consumes before copyout. A peek or a nested transfer needs private storage. Native receive keeps the head until publication succeeds. |
| TCP loopback | User directly to TX ring, ring to packet, packet to RX ring, ring directly to user | TX bytes survive until ACK. The packet carries sequence, options and checksum through completion and validation. RX owns accepted and out-of-order data. Wrapped vectors use two spans. |

UDP and TCP wire builders include each payload word in the one's
complement sum as they store it. An odd first fragment swaps the byte
lanes of the next contribution. Ingress validates borrowed packets before
queue mutation. UDP loopback has no wire packet to build or checksum.

## UDP work per datagram

The old UDP recording has 22,474,088 instructions in 169 traps, or
132,983 per trap. Inactive stack checks (12.01 calls) and comparisons
(1,182.63 calls) account for 75,039 and 18,631 instructions per trap.
That leaves about 39,313 **per trap**, including the rest of the syscall
path. Poll object creation and cancellation cost 5,000 and 2,012 per trap
at 0.28 calls each, roughly 25,000 per poll pair. Immediate resolution
accounts for another 2,643 and wait snapshots 1,233 per trap. These
averages mix setup, sends, polls and receives.

For an already-bound IPv4 sendto, the binding supplies the family. After
copying the address and payload, send checks the endpoint generation again,
takes any pending error on that socket, selects the receiver and publishes
one slot. An exclusive match ends the search. Reuse groups still select
by specificity and hash. Notification visits changed slots and skips
receive ticket scans when there are no receivers. Poll channels still get
their wake. A ready single-socket poll or an immediate miss needs one probe
and zero wait allocations. A sleeping poll rechecks after linking.

Linux receive resolves the handle once for error, front and removal. It
only encodes a requested source address. Image validation still brackets
faultable copies and guards publication. On the ordinary destructive
path, one 64-byte datagram therefore moves 128 payload bytes across two
user copies, with no payload clear or kernel-to-kernel payload copy.
The entry-stack and wait-comparison work belongs to the syscall lane.

## Verification boundary

`scripts/test_bytes.py` checks the freestanding assembly for unexpected
memory or atomic helpers and the x86 selection for repeated word moves
and stores. It runs the host string and strict scalar selections
with alignment and undefined-behaviour sanitizers. It compares every pair
of host word offsets at lengths 0–300 and 4 KiB ± one word, checks both
directions of overlap, uses inaccessible guard pages, models both checksum
byte orders and wraps a ring over non-contiguous backing pages. The strict
selection still uses the host word width. The positional model injects a
fault 37 bytes into the second page of an 8 KiB request and checks the
4 KiB committed prefix in both directions on all ten Linux profiles.
The UDP models check slot identity, nested queue reuse, failed sends,
destructive and peek ordering, and wait object allocation counts.

The hosted checks passed with GCC. The byte models also passed with
Clang using `-Wno-constant-logical-operand` for an existing assertion in
`native_mapping_pages.hpp`. The shared-file sanitizer suite passed all
ten profile selections with the spin lock and the x86-64 UP model.
The runtime models covered positional and vectored file I/O, pipes,
UNIX messages and rights, PTY I/O, UDP dispatch and waits, and TCP
streams. Both UDP pool configurations passed the slot exchange test.
The poll pressure test linked the existing hosted clock provider
`tests/host/ext4_realtime_model.cpp` for `realtime_sample`.
Mapped-file tests included journal recovery and e2fsck. None of these
models runs a target kernel.

The concurrent VM lane owns the explicit image padding and anonymous
zeroing loops in `demand.inc` and the withheld-page copy in `vm.cpp`.
Those loops remain in place. Calls to runtime `copy_bytes` there already
use the new implementation.

Build and boot all ten profiles. Exercise real user faults at page
boundaries, unaligned accesses, COW, shared and mapped writers, ring
wrap and TCP/UDP wire checksums on both byte orders. Re-run the six
benchmarks on the same x86-64 configuration and subtract the matched
syscall baseline before comparing to the targets. Record the guest
receipts in ObfuscationEvidence. The exported node interface and UDP
service layout changed. Apply the worktree's single module ABI bump at
merge, regenerate the SDK and verify the paired ObfuscationOS consumer.
