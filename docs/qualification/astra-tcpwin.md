# TCP windows and selective recovery

## Hosted scope

The models run the kernel TCP codecs, transport, stream service and socket
adapters. Their clocks, RAM and packet delivery are synthetic. The figures
below describe those models only.

### Throughput

`delayed_path` in `tests/host/tcp_window_tests.cpp` connects two native
stream endpoints through independent FIFO queues. The model assigns
distinct UIDs to the two hosts so each can grow a full window.
Each direction serializes
one IP byte every 80 ns and adds 25 ms propagation. The sender keeps filling
the available ring and the receiver drains and checks each byte. The
sequence crosses zero. The transport clock advances in milliseconds.
The link has no loss, no Ethernet overhead and no CPU cost. The first
two seconds include setup and slow start. The next eight measure delivered
payload.

| Implementation | Payload in 8 s | Mbit/s |
| --- | ---: | ---: |
| Original 16 KiB rings, no options beyond MSS | 2,605,056 bytes | 2.605 |
| Automatic rings with scaled windows and a 4 KiB SYN-ACK window | 97,327,576 bytes | 97.328 |

At 50 ms RTT a 100 Mbit/s path holds 625,000 bytes. The original window
allowed about 2.62 Mbit/s. A 1 MiB ring covers the path with room for
ACK timing. At MTU 1500 the IPv4 payload ceiling in this model is about
97.33 Mbit/s. This comparison measures the window change. Separate loss
tests check retransmission choices.

### Allocator budget

`small_memory` in `tests/host/tcp_immediate_runtime_tests.cpp` gives the
kernel memory manager 16,384 usable 4 KiB frames. After carving out
frame metadata, the hosted x86-64 model manages 16,287 frames. Kernel
objects have a 4,071-page allowance and leave 127 frames in reserve.
This model does not deduct the kernel image, firmware, boot reservations
or other kernel users.

| Scenario | Slab pages held |
| --- | ---: |
| Attached, no connections yet | 0 |
| All 160 connections at default sizes | 1,334 |
| Three connections with both rings at 1 MiB, after a refused fourth | 1,538 |
| All released | 1 empty control-block slab |

Default rings use 1,280 pages with 54 more for control blocks. The previous
single allocation took nine pages per connection, or 1,440 pages for a
full table. The native service object on hosted x86-64 occupies 99,032
bytes including the owner accounts and slot records.

The 4 MiB UID and 6 MiB table base accounts cover default pairs and
pinned sizes. Automatic excess shares a 2 MiB allowance with a 1 MiB
cap per UID. The model fills all 160 slots with two receive rings at
1 MiB for distinct UIDs, including 128 connections for the first UID. See [TCP buffer accounting](../modules/network.md#tcp-buffers-and-wire-options)
for the commitment and replacement limits. The slab may refuse a
contiguous request much earlier.

Tests inject second-ring failure and growth failures with live wrapped
data, then check the bytes, remaining capacity and release. Under memory
pressure an empty grown ring yields first. A UID at its limit then gives
up its oldest eligible FIN-WAIT-2 orphan. The model checks that a failed
restore leaves the far edge of the previous offer unacknowledged and a
retransmission completes the original stream. Additional cases cover
allocation-free data and FIN, partial restoration with a retained hole,
reuse of idle growth charges and competition between UIDs. A UID blocked
by its own growth cap leaves another UID's idle ring intact. The test
counts visits on a repeat refusal and direct loopback transfers after trim.

With another connection holding the same UID's growth budget, the
loopback model verifies 200,000 bytes with an immediate reader and after
pauses of one and 200 seconds. It checks zero-window persist and allows
less than 100 ms of model time to finish after reads resume. Separate
packet checks verify updates on two successive 64-byte reads and delivery
of bytes sent under the previous offer. TIME-WAIT still answers duplicate
FINs after returning the rings. An open reader can drain the bytes
preceding FIN.

### Transport checks

- [RFC 7323](https://www.rfc-editor.org/rfc/rfc7323.html) negotiation
  covers asymmetric shifts, shift zero, values above 14, unscaled SYNs
  and retries, late options, old advertised credit, zero-window probes
  and an option-free peer. Scaling does not require timestamps. Karn's
  rule excludes ambiguous RTT samples. At the target rate the 32-bit
  sequence cycle exceeds the 120 s MSL. This leaves PAWS for faster paths
  where stale packets could survive an entire cycle.
- [RFC 2018](https://www.rfc-editor.org/rfc/rfc2018.html) reports cover
  merged ranges, duplicates, clipping, a kept FIN, sequence wrap and
  piggybacked ACKs. Only contiguous bytes are readable. The snapshot's
  `out_of_order` counts the other occupied bytes separately.
- [RFC 6675](https://www.rfc-editor.org/rfc/rfc6675.html) recovery uses
  a bounded scoreboard. Three disjoint ranges or more than two MSS
  above a hole indicate loss. New reports also count toward the
  duplicate threshold. The sender estimates bytes still in flight,
  retransmits lost holes, sends new data within credit and can retransmit
  other gaps or rescue a tail once per recovery. Tests lose two segments
  in one window, reject a submission, repeat a report, include a block
  beyond transmitted data and simulate reneging at timeout. The duplex
  model drops, duplicates and reorders data and ACKs in both directions.
- Listener tests select a reuse group in turn and check that each child
  retains the sizes in force at its SYN. Five half-open children of a
  listener with two 1 MiB settings each hold two 4 KiB rings. A retried
  final ACK delivers its payload after a failed promotion. MSS tests
  exercise offers on both sides of the 88-byte floor and a tiny path MTU
  report. Runtime tests cover setsockopt,
  getsockopt, descriptor waits, loopback and accept under pressure.
  With the model link offline, shutdown preflight succeeds before opening
  endpoints, refuses live TCP connections and succeeds after reclamation.

## SDK and guest checks

The original window changes affected `tcp::Snapshot`, `tcp::EndpointState`,
`tcp::Connection`, `tcp::EndpointTable` (including connection and listener
slots), `tcp::Executor` (packet scratch space), `NativeTcpStreamService`
(including stream slots) and the embedding `Kernel`. The SDK's native send
and receive capacity constants retain the 16 KiB starting sizes.
No UAPI number, NIC frame record or module ABI number changes here.
At merge, coordinate the module ABI bump and rebuild SDK consumers.

The reclamation changes affect `tcp::BufferOwner`, `tcp::BufferPool`,
`tcp::EndpointTable` and its connection slots, `NativeTcpStreamService`
and the embedding `Kernel`.

Run all ten profiles. Check a standalone debug boot with 64 MiB, including
the TCP model in `run_network_storage_roadmap_tests`. Measure free frames
and slab use with the real image and after repeated open, growth and close.
In the paired OS, check Linux socket sizes and listener inheritance, packet
captures with options enabled and disabled, bulk IPv4 and IPv6 data over
delay and loss, and stalled readers through persist and FIN. Verify clean
shutdown after owners drain and the existing refusal with live TCP owners.
