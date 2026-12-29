# Local socket calls

This slice concerns immediate Linux UDP and native and Linux TCP data
calls. Control operations, deferred calls and independent capture users
keep their full checks. See [network](../modules/network.md) for the
protocols and [bounded return](SYSCALL_RETURN.md) for turn admission.

## Origin and lifetime

The shared observer issues a capture at the end of a backend invocation.
[Resident local transfers](astra-ipccost.md) can complete before that
boundary without issuing a claim or creating a wait. For captured calls the network
dispatcher claims it once under the service gate, after the hardware view
has expired. Admission checks the canonical process and thread, current
CPU owner, execution state, personality, space, syscall, wait ticket,
dispatch count, lease, inactive epoch, capture sequence and saved frame.
The frame comparison reduces all defined machine words in one bounded
comparison, including TLS and FP state, skipping alignment padding.

Only the two concrete dispatchers can create an `ImmediateScope` on a
fresh claim. It cannot be copied or moved. Moving a capture transfers
no scope. Each short check still requires a live bound record of the
same kind in the claimed slot, with the same capture, epoch and lease
generation. Reset, transfer to a wait, retirement or scope exit ends the
borrow. Debug builds (`OK_ENABLE_TEST_POINTS`) and unscoped callers keep
full resolution at each check.

| Check omitted during the borrow | Invariant and boundary |
| --- | --- |
| Repeated scheduler lookup, current CPU owner, state, dispatch count and wait snapshot in immediate decode and copy helpers | The running owner executes the synchronous body. No scheduling, unlocking of a held kernel lock or wait occurs inside the borrow. UDP still checks the separately bound POSIX caller. Lifecycle checks use the stored exited and zombie states. |
| Repeated inactive stack lookup, space and saved frame comparison for address selection and publication | The same CPU owns the inactive view and capture until dispatch ends. A successful resident backend access only walks the translation and copies bytes. Recovery and callback-capable copies revalidate the full claim before the caller can continue. UDP device submission also revalidates. |
| TCP installation and open-description walks at each subcopy | An exact installation check binds the pin. The close observer cancels that installation even on same-description reuse. Subcopies check cancellation and the provider handle. Callback return and final publication check the installation again. UDP retains its original description across descriptor reuse. |
| Duplicate UDP receive admission lookup after concrete decode | The decoder and coordinator receive the same references and exclusive claim. Wait staging checks the original pin, scheduler and full capture again. TCP revalidates before transferring a blocking operation. Resume must acquire fresh authority. |
| Second result encoding and unconditional service post after local completion | Publication occurs under the pin. A settled service scope omits only its own post. Existing posts, a waiter wake, pending close, earlier deadline, unresolved UDP receive work or executor transition still take their normal paths. |

## Work selection and delivery

UDP bind, autobind, disconnect and close maintain a 16-bucket port
index. A collision still checks family, full port, local address and
connected peer before the existing reuse selection. A local datagram
uses the existing spare-slot exchange. The sender drains readiness
through the normal wait channels without polling the device.

TCP updates the timer, local output and Ethernet output minima on slot
changes. The root gives the deadline even when NIC credit is withheld.
Selection retains separate local and Ethernet cursors, targeted replies
and the per-pass skip set. Transfers and readiness use just the fields
they need. The imported vector count bounds the populated prefix.

For an established synchronized pair the table verifies the reciprocal
slot hints, tuple, sequence, window and remaining budget. Data and ACK
use normal output accounting and transport ingress without serializing
an IP packet. A wrapped segment borrows only its own length of scratch.
A successful immediate ACK needs no retransmit arm. The two packets
consume two budget units and both ends publish readiness. Control,
recovery or ambiguous state uses the ordinary packet path. The Ethernet
executor, device statistics and capture observers remain in place.

## Coverage and integration

`loop_cost_tests` counts origin resolutions, frame comparisons, candidate
slots, lock acquisitions, explicit packet clears, retransmit arms and
direct pairs across two sends and two receives. The resident-copy model
has no callback. Other hosted copies assume callbacks. The 128-socket
UDP case fills all 16 UDP slots and keeps 112 TCP streams open. The TCP
case uses 128 TCP streams. The smaller cases use only the measured pair.
The hosted models also exercise descriptor reuse during a copy, changed
FP state and epoch, shutdown and pending signals, immediate waiter wake,
port collisions, timer replacement, ring wrap and full-segment ACKs.

Exported layouts change in `NativeUdpService` (port masks) and
`tcp::EndpointTable` (reverse slot hint and deadline tree). The changes
propagate to `NativeTcpStreamService` and the enclosing `Kernel`. The
160-connection table uses 512 nodes of three 64-bit times. Use matched
SDK artifacts per architecture and mode. The module ABI number is
unchanged in this worktree.

Hosted counts cannot measure guest instructions, IRQ delivery or real
devices. Validate all ten builds, standalone boot and paired OS SDK
consumption. Compare whole 64-byte request and reply rounds on x86_64
release, one CPU, icount. Targets are below 35,000 instructions for UDP
and below 60,000 for TCP. Separate ordinary clock traps when attributing
per-call profiles. Check forced locking, signals, blocking waits, link
traffic and capture, transmit pressure and idle deadlines in guests.
