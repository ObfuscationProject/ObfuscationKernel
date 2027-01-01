# Network

The kernel network stack is freestanding and bounded. It uses the kernel
object allocator for every TCP connection. The OS owns the NIC driver and
passes Ethernet frames across the extension's network calls. IPv4 and IPv6 loopback
work before any link is configured.

With `--liblinux=y`, the [experimental network domain](liblinux.md)
can attach one previously unconfigured interface on x86_64 or aarch64.
The normal poller, direct UDP submissions, backlog and shutdown TX drain
use its copy adapter. The distribution extension keeps all other services.
The fixture provides the MAC, MTU 1500 and IPv6 autoconfiguration. IPv4
configuration remains with the OS. Carrier loss and restart withdraw TX
credit and return empty RX without retiring the shared TCP executor.
The same native interface survives only with the original MAC. A failed
final restart leaves external credit at zero. COMMIT can reap completed
TX while the task is parked. Frames still waiting for the worker count
toward shutdown loss. CPU 0 joins the task before IRQ admission closes.

Layers:

- Wire codecs (`ok/net/wire.hpp`, `tcp_wire.hpp`, `ip.hpp`, `icmp.hpp`):
  Ethernet, ARP, IPv4, IPv6 with skippable extension headers, UDP and TCP for
  both families, ICMPv4/ICMPv6 echo and errors, neighbour discovery. Families
  are selected statically through the `AddressFamily` concept. UDP and TCP
  packet builders sum native words with end-around carry as they copy the
  payload. A wrapped TCP send ring carries byte parity into the second run.
  Receivers validate the wire checksum before changing a receive queue.
- Neighbours and routes (`neighbour.hpp`, `route.hpp`): one RFC 4861 cache
  type for ARP and neighbour discovery, and a longest-prefix routing table
  per family.
- `EthernetInterface` (`interface.hpp`): link filtering, ARP and neighbour
  discovery replies, ICMP echo and port unreachable, IPv6 duplicate address
  detection, router solicitation and SLAAC, routed egress with held packets.
  Route and address lifetimes advance before ingress and while down.
  Renewing an expired prefix requires fresh duplicate detection.
  The DAD interval starts at the first clock sample after the driver
  accepts the solicitation. After one second, promotion waits for a
  device pass to drain RX. An idle or budget-limited pass requests
  another device pass. Due solicitations get control slots before RX
  replies. ARP and IPv6 neighbour probes share the remaining slots.
  A full control queue defers probes without spending an attempt.
  Down drops queued controls, held packets and tentative probes.
  DAD restarts on up. An address that failed DAD cannot
  receive unicast traffic.
  Its IPv4 addresses, prefixes, routes and administrative state change at run
  time. The Linux interface and routing ioctls on a socket (`ok/user/linux_interface_ioctl.hpp`:
  `SIOCGIFCONF`, `SIOCG/SIFFLAGS`, `SIOCG/SIFADDR`, `SIOCG/SIFNETMASK`,
  `SIOCGIFHWADDR`, `SIOCGIFINDEX`, `SIOCADDRT`/`SIOCDELRT`) reach it, changes
  for euid 0 only. AF_INET6 UDP and TCP sockets select `in6_ifreq` for
  `SIOCSIFADDR` and `SIOCDIFADDR`, and `in6_rtmsg` for `SIOCADDRT` and
  `SIOCDELRT`. The interface index is 1. A link may activate without IPv4 (DHCP).
- Transports: `NativeUdpService` (datagram sockets of either family) and the
  TCP endpoint table (`tcp_transport.hpp`, `tcp_endpoints.hpp`);
  `NativeTcpEthernetExecutor` runs both over the interface from the kernel loop.
  The executor passes borrowed IP and ICMP views down the receive path.
  Endpoint lookup and the selected connection share a validated TCP view.
  Independent raw packet calls still validate their input.
- Sockets: `AF_INET` and `AF_INET6` datagram and stream sockets in the native
  and Linux personalities. IPv6 sockets start v6-only. Linux callers can
  clear `IPV6_V6ONLY` before binding or connecting. A dual-stack wildcard
  reserves both families. IPv4-mapped names use IPv4 tuples and routing.
  Peer names on the IPv6 socket, including accepts, stay `sockaddr_in6`.
  Linux records go through `ok/abi/linux_udp_address.hpp`
  (`sockaddr_in`, `sockaddr_in6` per profile); the native UAPI has
  `ok_sockaddr_in` and `ok_sockaddr_in6`. ICMP errors reach the TCP
  connection or UDP endpoint they quote, subject to the checks below.
  Ports below 1024 are euid 0's. UDP sockets take `SO_BROADCAST` (required
  for limited and directed broadcasts), `SO_REUSEADDR`, `SO_KEEPALIVE` and
  `SO_BINDTODEVICE`, and send from 0.0.0.0 while the interface has no
  address. Linux UDP socket creation retries `Kernel::activate_network`
  while the link is unconfigured. An interface attached after boot can
  start the network clock through either extension API. The poller also
  samples time on directly configured links, even with no TCP sockets or
  transmit credit.
  Poll and select over TCP streams follow `tcp_poll`, and a poll over
  sockets only sleeps on their wait queues.
- Linux TCP and UDP resolve an unspecified destination to 127.0.0.1 or ::1
  before route selection. Bind addresses keep their wildcard semantics.
  A connected TCP sendto uses its established peer.
- IPv4 loopback routes all of `127.0.0.0/8` locally. A wildcard listener
  accepts on the addressed alias. An unbound client uses `127.0.0.1` and
  a free ephemeral port. A UDP sender gathers directly into a spare slot.
  Local delivery exchanges its index with a free queue slot. A destructive
  Linux receive with fallible recovery detaches the head by exchanging it
  with the spare before publishing bytes. Reentrant sends cannot overwrite that view. Peeks
  and nested transfers use private scratch. Native receives retain the
  head until successful publication. NIC ingress copies borrowed bytes.
  TCP runs the ordinary handshake, data, reset and FIN state machines
  through a bounded delivery loop. Established, synchronized pairs can
  pass a segment from the send ring directly into transport ingress and
  acknowledge it in the same pass. Both packets count against the budget.
  Reads can reopen a small window. Local data requests an immediate ACK.
  UDP and TCP publish changed channels under the service gate before
  returning, including when the link poller is idle. Epoll uses these
  same `take_changed` notifications to queue interested registrations.
  A TCP endpoint change rebinds the watch under the service gate.
  Neither local path needs NIC credit. See [local socket calls](../qualification/NETPATH.md).
  Under shared admission a local transfer can wake poll channels
  directly when no receive or stream ticket needs evaluation. Otherwise
  exclusive service delivers the edge before return.
- Direct Linux UDP sendto on an already bound, connected loopback
  socket with no address override, and recvfrom of a single queued
  datagram without name output, can use a receiver lock. Flags, a burst,
  an unbound sender and pending errors take the regular path. The direct
  IPv4 loopback path preserves a hop count of 64. Device restrictions, path
  MTU state and datagrams larger than the inline payload buffer return
  to the protocol service before copying. Readiness
  includes each slot's local increments. A local counter can cover at
  most 2^32 − 1 moves. Both protocols require that much serial space
  per slot before local admission, then fall back to serialized accounting
  near saturation. A UDP close folds its count and returns any cached slot.
- During a [bounded return](scheduler.md#bounded-return), a sole Linux
  caller can transfer resident data on an established local TCP stream
  or an already bound UDP socket under the service gate. This covers
  plain sends and receives without flags or a source-address result.
  UDP send accepts a connected peer or an IPv4 destination. A resident
  receive checks the output, copies the head and consumes it in the same
  hold, without a recovery callback. TCP uses the endpoint rings and
  pumps loopback before releasing the gate. A missing page, wait,
  outstanding TCP deadline or unsupported argument goes through capture.
  After a commit the return path publishes the result exactly once.
- `read` and `readv` on a UDP socket receive one datagram, `write` and
  `writev` send one to the connected peer. They wait, time out, restart and
  fail as `recvfrom` and `sendto` without flags do. A `read`, `readv` or
  `writev` of no bytes returns 0 and leaves the queue alone. An empty
  `write` sends an empty datagram. A list may hold 1024 vectors.
  [The guest program](../../tests/linux/udp_files.c) prints
  `UDP_FILES_PASS` on Linux and in the guest.
- Linux UDP shutdown affects the endpoint across duplicates and reconnects.
  It records the requested directions even when returning ENOTCONN.
  Read shutdown wakes receivers. Pending errors and queued datagrams still
  take precedence, including datagrams arriving after shutdown. An empty
  blocking receive returns zero. Nonblocking receive returns EAGAIN.
  Write shutdown gives EPIPE without SIGPIPE after any pending refusal.
  Poll and epoll report IN and requested RDHUP on read shutdown, and HUP
  with both directions shut. Write shutdown leaves OUT ready.
- UDP reserves the bound address and port across the enabled families.
  A wildcard continues to reserve its addresses even while connected.
  Distinct specific addresses can share a port. A port-indexed bitmap
  selects candidates in slot order. Delivery checks the full port and
  chooses the most specific matching local address and peer. Changes in local writability
  wake poll waiters even when the NIC has no transmit credit. Only output
  watches receive shared transmit-credit notifications, including EPOLLWRNORM
  inside an epoll descriptor watched by select or poll. A datagram is
  writable with NIC credit or room in the four-frame backlog. A return
  to writable wakes the channel even if the final flush spent the last
  NIC credit. Direct sends record backlog exhaustion between polls.
  They and both flushes debit the same NIC ledger as TCP.
  Link failure wakes all socket polls and blocked receivers.
- By default the 16 UDP sockets share 64 datagram slots. Each socket retains two
  guaranteed slots (the SDK queue capacity) and can hold eight in total
  (11,776 payload bytes reported by SO_RCVBUF). Of 32 extra slots, up to
  16 are charged to one opening effective UID across both families and
  personalities. Consume and last close return the charges. Exhaustion
  drops the incoming datagram. The kernel embeds the pool even at rest.
  The extra 32 slots cost 46 KiB of permanent payload storage (94,208
  queue bytes total, up from 47,104), plus metadata. A further 1,472
  payload bytes in either configuration belong to the spare slot and
  never count towards a queue's capacity. Closing every socket
  leaves that memory allocated.
  For small-memory images configure xmake with `--small_udp_pool=y`.
  This removes the extra slots and keeps two per socket (2,944 bytes
  reported by SO_RCVBUF). Use the matching SDK. Both configurations
  have two additional 4096-byte buffers for reassembled UDP payloads.
  Each large datagram occupies a regular queue slot and one large buffer.
  Exhausting either drops the new arrival. A shared 4096-byte transfer
  buffer and a 4138-byte frame buffer keep oversized sends off the stack.
  Including metadata the default service takes 126,184 bytes on hosted
  x86-64. Alignment and pointer widths depend on the profile.
- A single UDP poll pins the description once. A ready result or a
  zero-timeout miss publishes revents without allocating a wait object.
  A sleeper retains the pin through registration and checks readiness
  again after linking its channels.
- UDP receive wait queues retain only tickets. Under the task lock, notification
  and pruning check the live process slot and PID before reading the thread
  registration. Exec resets the leader's wait under the same lock. Linux
  receive membership lookups and exec preflight take the network service
  gate, which also protects publication and retirement. A changed socket
  selects tickets from its queue. Each owner with a stack lease uses
  that slot for membership lookup. Close, nonblocking flag changes and
  owner retirement request a scan separately. If a Linux receive
  deadline and packet arrival race, the same ready ticket permits one retry
  for queued data. Overflow rescans stop once both personalities have
  retired their last receive owner, even if stale tickets remain.
- The link pass skips empty connection, deferred-close, wait, neighbour,
  held-packet, route and address tables. Socket change bits outlive close
  until notification, even if another socket has reused the slot.
- A fresh TCP trap in a single-threaded process follows the free I/O
  route. Trap capture classifies direct and legacy socket calls under the
  files and description table locks. It copies only the provider identity.
  TCP and Linux UDP dispatch follow the captured call through descriptor
  replacement. A replacement requiring a missing capture returns EBADF.
  After a freeze, only the same pending trap can transfer an unclaimed
  capture to the new dispatch. The owner, image, frame, inactive stack
  lease and wait ticket must still match. A failed transfer returns EBADF
  without entering the provider.
  On SMP, a fresh Linux read or write, or sendto or recvfrom with no
  flags or address, can copy on an established TCP pair under shared
  admission. The installed descriptor in the selected single-threaded
  process keeps the endpoint alive. Ring growth, control states and
  pending errors require exclusive service. Local serial counts fold
  before issuing another transmit ticket. A changed work-tree leaf
  requests a service pass. A blocked writer sees a reopened receive
  window before return. A pending FIN or reset goes through loopback
  before another payload. Device work always stays exclusive.
  TCP checks stream liveness under the network gate after pinning the
  operation's descriptor. A blocking wait checks the original installation
  again after acquiring its own pin. Closing and reinstalling even the same
  stream during that handoff cannot redirect the wait.
  The signal gate precedes the network gate for wait setup and SIGPIPE.
  Sibling threads, retained traps and wait resumes keep the kernel lock.
  TCP, UDP, interface ioctls and poll pin shared descriptions under the
  files and description table locks. A prepared listener has its own pin.
  A retained operation checks the installation and stream identity
  without sampling the shared reference count.
- Linux blocking TCP connect waits for the retained endpoint's handshake
  to finish, even if another writer fills the send buffer. A nonzero
  `SO_SNDTIMEO` limits this wait. The deadline saturates at the maximum
  clock value. Expiry returns `EINPROGRESS` and leaves the attempt observable
  with poll or epoll and `SO_ERROR`. A caught signal
  interrupts the wait. Only untimed connects can restart with `SA_RESTART`.
- A captured, single-threaded Linux TCP read or write can copy between
  user memory and two ring spans under one pair lock. The shared admission
  prevents endpoint retirement and device service during the copy.
  A direct segment and its ACK spend up to two transmit serials. Per-slot
  counts fold into the table before issuing another packet ticket. Near
  exhaustion, growth, partial sends and recovery use exclusive service.
  A connection without a local peer owns just its own ring during a copy.
  All device output still goes through the single service context. A failed copy leaves that range uncommitted. A partial
  vector transfer reports prior progress. Packet assembly reads directly
  from the send ring, which retains the data until acknowledged.
- Linux TCP reads, including vector and message receives, wait for bytes,
  EOF or an error. `MSG_WAITALL` asks for the full length. `MSG_PEEK` leaves
  bytes queued and a peek stops at the receive window. `MSG_TRUNC` counts
  received bytes without copying the payload. Combining it with `MSG_PEEK`
  also preserves those bytes. If another reader
  consumes bytes while a partial peek sleeps, the peek wakes and returns
  the contiguous prefix already copied. Writes wait until
  all bytes are queued. `MSG_NOSIGNAL` suppresses SIGPIPE on EPIPE.
  `O_NONBLOCK` and `MSG_DONTWAIT` skip the wait. One call moves at most 64 vectors of up to 1024.
- A blocking Linux accept or accept4 waits for a child. Only the winner
  takes it. Other waiters retry with their original deadlines. The flags
  passed to accept4 apply to the child. Accept and PTY creation reserve
  and validate slots under the files lock followed by the shared
  description table lock. The latter protects the global reservation count
  and the allocation of a placeholder with its token already installed.
- An empty blocking Linux UDP receive reserves the caller’s stack lease
  slot. The pending bitmap lists occupied slots only. Reservations count
  during allocation, and poll notifications continue with no receivers.
- `SO_RCVTIMEO` limits Linux TCP receives, accept and UDP receives.
  `SO_SNDTIMEO` also limits TCP sends. Zero disables the deadline.
  With no progress, expiry gives EAGAIN and a caught signal gives EINTR.
  Only untimed calls can restart with `SA_RESTART`. A signal, timeout or
  stream error after progress returns the count. A reset leaves queued
  data readable before the pending error is reported once.
- Loopback data gets an immediate ACK. On the link, TCP delays an ACK
  only while the peer can still send another full segment within the
  last window advertised. The sender
  gets a prompt ACK for a short segment, a second segment, a gap or gap
  fill, a FIN or a zero-window probe. Other in-order data waits at most
  40 ms. Full segments and receive-window updates use the current
  local MSS, independent of the peer and path send limits. Reads
  accumulate space until the smaller of one local MSS and half the
  buffer is free beyond the last advertised edge (RFC 9293
  §3.8.6.2.2). Until then an immediate ACK holds that edge fixed,
  subject to rounding down to a whole window unit.
  A blocking peek returns its contiguous prefix if the window stays
  closed. Reads request a standalone update when the old window is
  small or half a buffer has opened. An MTU decrease can reopen a
  closed window without a further read. Every successfully submitted ACK,
  including a probe, commits its window. Only a non-probe ACK cancels
  the delay.
  A neighbour queue can accept a packet for later transmission.
  A driver refusal keeps all work pending. A definite local routing
  failure also keeps it pending, with a separate retry after 1 ms,
  then exponential backoff from 1 s to 60 s. The connection spends no
  sequence space or wire retries. A successful submission clears
  this backoff. A cumulative ACK also clears it when no data, FIN or
  ACK remains to send. Partial progress preserves the retry budget.
  With output due and credit at every deadline, the eighth failed retry
  comes 123001 ms after the first failure. The stream then reports network
  unreachable. A passive handshake returns to listen and TIME_WAIT
  retains its normal deadline. Unroutable resets are discarded.
  In a receive batch, targeted replies leave the last credit and packet
  attempt for interface controls, resolved frames and round-robin TCP.
  Failed output costs one attempt and skips that slot for the pass.
  Targeted replies and loopback leave the Ethernet TCP cursor alone.
  All transmissions depend on credit. Attempts at the same millisecond
  reuse the connection's timer decisions.
- An advancing ACK consumes send credit. Only a fresh window report
  replaces the previously advertised right edge.
- TCP uses one persist timer for queued data and an unsent FIN (RFC 9293
  §3.8.6.1 and RFC 1122 §4.2.2.17). Each probe carries the current ACK.
  A pending ACK goes first because the peer may reject the probe sequence.
  When probes cross and both advance the receive head, an out-of-window
  empty ACK may suggest a reply sequence within the submitted flight.
  This rate-limited correction neither accepts the ACK nor changes credit.

  | State and event | Action |
  |---|---|
  | Window closed with queued or outstanding data or FIN | End fast recovery and wait one RTO. Preserve the highest sequence sent. |
  | Deadline, data available | Probe with one byte at SND.UNA. Extend SND.MAX only, keeping the reply sequence acceptable. |
  | Deadline, only FIN left | Send an empty probe one sequence number back. |
  | Probe submitted | Double the interval up to 60 s. Count only submitted retries. |
  | Answer without room | Clear unanswered retries and retain backoff. |
  | Room again | Disarm persist. Resume within current credit at the first unaccepted byte or FIN and start a fresh RTO on submission. |
  | Silence after eight retries | Report timeout or the saved soft error. |

- Two explicit TCP binds with mutual `SO_REUSEADDR` can share an address
  before either starts a protocol endpoint. Listener and protocol
  reservations still apply. A received FIN reports requested
  `POLLRDHUP` and `EPOLLRDHUP` alongside read readiness.
- TCP releases an implicit binding if listen or connect fails before
  allocating an endpoint. Explicit bindings survive. Shutdown validates the
  state and directions together. During a handshake it returns `ENOTCONN`
  and leaves both directions open.
- TCP `SHUT_RD` wakes readers and returns EOF on an empty queue. The owner
  can still read queued bytes and later arrivals. `SHUT_WR` sends FIN after
  queued output when a window slot remains and leaves reads open. If a
  zero window blocks only FIN,
  TCP probes with an empty ACK one sequence number back and sends FIN
  when a reply reopens the window. Last close with unread data queues
  a reset immediately. Otherwise the connection finishes sending, but new
  peer data triggers a reset. After the peer consumes the pending reset
  error, further writes fail with EPIPE.
- An orphan can wait 60 seconds in FIN-WAIT-2 from the later of last close
  and acknowledgment of its FIN. Connection or memory pressure can evict
  the oldest unpinned orphan in this state. Live half-closed connections
  and TIME-WAIT tuples keep their slots.
- TCP has 192 stream slots, 160 connection slots, 32 listeners and up to
  64 queued children per listener. An effective UID can hold 128 streams,
  128 connections and 16 listeners. The process descriptor limit remains
  64 including standard I/O, the listener and any other open files.
  Established connections default to 16 KiB per direction. TCP advertises
  a 1460-byte MSS for IPv4 and 1440 for IPv6 on a 1500-byte MTU.
  Active and passive opens derive the local MSS from the interface MTU
  less 40 bytes for IPv4 or 60 for IPv6. IPv6 follows changes to the
  router-advertised MTU. IPv4 loopback keeps its 1460-byte MSS.
  TCP offers the local MSS and uses the smallest of that value, the
  peer's offer and any learned path limit for NewReno, data and retries.
  A nonzero peer offer below 88 bytes counts as 88, leaving at least 48
  bytes for data even with 40 bytes of options. A missing or zero offer
  retains the 536-byte default. The path MTU floors of 576 bytes for IPv4
  and 1280 for IPv6 already leave more than 88 bytes after headers.
  Frame overflow spends no routing retries.
- `NetworkStack`/`SocketTable` (`net.hpp`) remain the loopback debug stack of
  the rescue shell and task manager.
- A datagram blocked by a full NIC ring waits in a four-frame FIFO.
  On a live configured link, UDP reports POLLOUT while the FIFO has room,
  even before the first NIC sample. A send publishes space after offering
  older frames first. A full FIFO refuses another frame with ENOBUFS.
  The poller publishes the space left after its last flush. Reopening a
  full FIFO wakes UDP poll waiters. The space is shared, so a competing
  sender can take it before a waiter resumes. TCP and interface control
  frames use only NIC credit. A queued send posts the
  network source. A nonempty FIFO vetoes idle and another syscall entry
  while the NIC has credit. Without credit the next pass is due after 10 ms,
  because the completion interrupt can be lost. That pass samples TX
  completions and retries a blocked FIFO without consuming RX. A waiter
  woken by that recovery receives poll credit even on an IRQ-driven link.
  The driver must allow `network_poll_transmit` without an IRQ and report
  current credit after reaping at most the requested budget.
  `NativeUdpTransmitState::carrier` reports the cable in the same result; it
  defaults to true for a device that cannot tell. A driver posts the network
  event when it changes.
- Shutdown (`Kernel::shutdown_preflight_producers`): a configured link, an
  activated observer, the network clock and idle UDP sockets, open or closed,
  do not refuse a halt. COMMIT stops new link polls under the service gate; native
  retirement and the resource drain close the sockets, and the drained check
  refuses a UDP endpoint that outlived them. PREPARE admits a backlog on
  a configured link whose owner passes `shutdown_capability`, even if the
  hardware queue is full. It leaves the frames in place. The poller's own
  pass still refuses with EBUSY, TCP owners and retired links with EOPNOTSUPP.
  Both inspections admit TCP slots marked closing on last release. A live
  stream, wait, listener, non-closing connection, prepared packet or accept
  still refuses shutdown. The TCP state alone cannot decide ownership.
  A socket can retain a TIME-WAIT tuple after shutting down writes.
  PREPARE leaves close processing intact while services stop. After COMMIT
  and final revalidation, producer stop takes the interface down, discards
  queued controls, neighbour packets and partial IPv4 datagrams, and retires
  the endpoint table without emitting packets. This releases the remaining
  TCP rings and control blocks. The drained check requires zero connections.
  Final revalidation requires an empty FIFO and a successful distribution
  `shutdown_preflight`. One hold of the service gate covers the
  owner checks and the module and extension inspection. PREPARE only tries the
  gate for a moment (EBUSY), because a holder may wait for entropy longer than
  PID 1's deadline. After a failed first try, the bounded wait counts one
  contention and marks the CPU `SPINNING` while it serves pending interrupts
  and retries. The drained inspection waits for the gate. COMMIT validates
  ownership under the BKL before taking `net_service` (see locking.md).
  The gate covers publication of pending and up to 65536 TX-only samples.
  On the committing CPU, `shutdown_transmit_idle` reaps TX and reports
  outstanding owners even on error. Between samples the kernel retries
  accepted frames oldest first through `network_try_transmit`. The last
  sample accounts for all submissions. Only `would_block` is transient.
  A hard error from either call prevents a clean seal.
  The kernel drops residual FIFO entries and counts them and unconfirmed
  hardware owners as abandoned. Once COMMIT closes network admission under
  the service gate, it also counts every IP packet still held by ARP or
  IPv6 neighbour discovery. Resolution stops with the poller. A packet
  handed to Ethernet has left its cache and cannot count twice. The
  `abandoned_frames` total excludes earlier drops, refusals and unsent
  interface control messages. Repeating COMMIT does not recount losses.
  Packet loss alone permits a clean seal.
  Final preflight must validate late completions without releasing DMA
  storage. During `shutdown_stop_producers` the driver must detach the IRQ,
  obtain reset acknowledgement, then order and validate the retained used
  ring against the ownership ledger before clearing the queues. A malformed
  completion or failed reset must fail producer stop and prevent the seal.
  A valid late completion leaves the COMMIT count unchanged.

The host has one Ethernet interface. It does not forward packets, select
IPv6 flow labels or scopes, or support IPv6 fragmentation.
TCP sends a sliding window under NewReno congestion control, reassembles
out-of-order segments and probes zero windows.
See [NET_CORE](../qualification/NET_CORE.md),
[the address and socket models](../qualification/astra-net6.md) and
[the TCP window models](../qualification/astra-tcpwin.md).

## IPv6 configuration and reachability

An advertisement carries up to four prefix records, four route information
records and four recursive servers into the interface. The wire parser
checks option lengths before applying the advertisement. On-link routes,
default routers, more specific routes and DNS servers age independently.
Route preference gives metrics 512, 1024 or 2048 in descending preference.
A zero route or server lifetime withdraws the entry. Each family has 16
route slots. The four server slots are keyed by address and router and
replace the earliest expiry first.

Manual IPv6 addresses share 13 slots with link-local and SLAAC. A new
address starts tentative unless the caller requests NODAD. DAD failure
leaves a visible unusable address for explicit deletion. The preferred
lifetime controls deprecation and the valid lifetime controls removal.
An ioctl assigns infinite lifetimes. Prefixes shorter than /128 get a
metric 256 on-link route unless NOPREFIXROUTE was requested. Shared
prefixes last until their final owner's valid lifetime ends. The /128
address itself is local after DAD and creates no subnet route.

Manual and advertised routes have separate owners even for identical
gateways and prefixes. Longest prefix wins, then lowest metric, then
oldest insertion. Use a metric below 512 to prefer a manual default
over every advertised default. IPv6 metric zero selects 1024. Link
cycling keeps manual IPv6 entries and IPv4 netlink routes. The existing
IPv4 ioctl path flushes its routes on down. Address and route lifetimes
continue while down. Removing an address leaves sockets open. New
unicast delivery and source checks stop accepting that address, and TCP
can time out. Already submitted packets are not recalled.

Autonomous /64s use a stable interface identifier and run DAD. Renewal
can restore a deprecated address. Unauthenticated shortening of a long valid lifetime
has a two-hour floor. A shorter remaining lifetime can run to expiry.
The preferred lifetime may drop to zero immediately.

A platform can opt in with `InterfaceConfig::temporary_iid`, a nonblocking
provider of random 64-bit identifiers. The default is null. Each temporary
address runs DAD and follows the prefix lifetimes, capped at 24 hours
preferred and 48 hours valid from creation. The interface tries to replace
it when its preferred interval ends. Within the appropriate scope, a
preferred address outranks a deprecated one. Then a unique local address
serves unique local destinations and a global one all others. With
`use_tempaddr` set to 2, temporary
addresses win ties, followed by the longest matching prefix within the
first 64 bits. A full table retains existing addresses.

ARP and IPv6 neighbour discovery each keep 16 neighbours. Under pressure
the least recently used eligible dynamic entry goes first. Permanent,
incomplete and packet-holding entries are protected. Four packets can
wait per family, at most three for one neighbour. Overflow replaces the
oldest packet at the applicable limit. Loss of a router's neighbour
entry after failed probes prunes learned gateways and restarts router
solicitation. An accepted advertisement clearing the neighbour's router
flag removes its gateway routes.

## IPv4 addresses

eth0 holds up to five IPv4 addresses, each with its own prefix, preferred
and valid deadlines and a label of up to 15 bytes. Use eth0 or an alias
such as eth0:1. The first address on a subnet is primary. Further addresses
on the same network with the same prefix length share its connected route
and carry IFA_F_SECONDARY. Deletion or expiry promotes the oldest remaining
member of that subnet, equivalent to
[Linux promote_secondaries enabled](https://docs.kernel.org/networking/ip-sysctl.html).
Removing the last member removes its connected route. Losing the last
IPv4 address flushes IPv4 routes. Administrative up restores one connected
route per subnet.

SIOCGIFCONF sizes and copies complete eth0 entries in insertion order.
Address and netmask ioctls on eth0 select the first entry. An alias
selects the entry with that label. Setting an alias address to zero
removes it. The configuration view still reports the first address.
ARP replies and unicast delivery recognize every local address.
Unbound UDP and TCP use the longest matching next-hop subnet, preferring
a non-deprecated address and then its primary. An explicit bind keeps its
address across changes. IP_PKTINFO reports the addressed local alias.

## IPv4 datagrams and lease checks

Only the interface admits fragments. It checks each header and destination
before lookup by source, destination, protocol and identification. Four
slots each hold 4104 IP payload bytes. The first fragment seen starts a
fixed 30-second deadline. Reuse takes a free or expired slot first, then
the earliest deadline. Overlap, duplicates and conflicting ends discard
the assembly. Offsets, lengths and non-final alignment are checked before
copying. A complete datagram gets a reconstructed header and follows the
ordinary transport checks. Changing the address or taking the link down
clears incomplete packets.

Linux UDP supports `IP_MTU_DISCOVER` and `IPV6_MTU_DISCOVER` modes 0–5 and
the connected `IP_MTU` and `IPV6_MTU` queries. WANT and DO use a learned
path limit. DO and PROBE set IPv4 DF and reject oversized sends with
EMSGSIZE. PROBE uses the interface limit. WANT sets DF for packets that
fit and permits fragmentation on a smaller path. DONT, INTERFACE and OMIT
clear DF and use the interface limit. Sending over 1472 IPv4 payload bytes
requires DONT or OMIT and an Ethernet route. The maximum is 4096 bytes
and at most three fragments, with eight-byte alignment except at the end.
Fragments use the four control slots or wait for ARP. The native UDP
send limit stays 1472 bytes. IPv6 UDP sends at most 1452 payload bytes.

ICMP fragmentation needed and ICMPv6 packet too big can lower one cached
UDP destination limit per socket for ten minutes, with floors of 576 and
1280 bytes. Quotes must match a connected tuple or the latest unconnected
send. The UDP handler checks quoted lengths, the inner IPv4 checksum and
that the reported MTU is smaller than the quoted packet. Old IPv4 reports
with zero MTU use a lower plateau. IPv6 quotes require a direct UDP header.

The OS DHCP client can probe a lease before assignment. As root, use
`SIOCDEVPRIVATE` (0x89f0) with an eth0 ifreq containing the AF_INET
candidate. Retry on EAGAIN. Three ARP probes with a zero sender address
are spaced one second apart after transmission. Completion waits another
two seconds and a drained receive pass. A claim or competing probe returns
EADDRINUSE. Success is cached for ten seconds. The OS owns DHCPDECLINE
and subsequent assignment by SIOCSIFADDR. Static assignments stay immediate.

## Multicast

The Ethernet host sends IGMPv3 and MLDv2 reports with Router Alert and a
hop count of one. A membership change schedules two reports one second
apart. Valid general, group and source queries schedule an immediate
group-state response. Older querier modes are unsupported. The table
holds 16 groups shared by both families and 32 socket source filters.
Closing a socket releases its subscriptions. A join can reclaim an empty
group awaiting a leave report. Live subscriptions are retained and a full
table returns ENOBUFS.

Linux UDP accepts IPv4 ADD/DROP_MEMBERSHIP, ADD/DROP_SOURCE_MEMBERSHIP
and BLOCK/UNBLOCK_SOURCE, IPv6 JOIN/LEAVE_GROUP and MCAST group and source
operations for either family. The single Ethernet link can be selected
by its IPv4 address or interface index. IP_MULTICAST_TTL and
IPV6_MULTICAST_HOPS default to one. The corresponding LOOP and IF options
control local delivery and interface selection. Zero hops gives local
delivery only when loopback is enabled.

Overlapping UDP binds require mutual SO_REUSEADDR or compatible
SO_REUSEPORT. Unicast prefers a matching connected peer and a specific
local address over a wildcard. For equal matches, SO_REUSEADDR alone
selects the most recently bound socket. Multicast queues a copy
for each matching member that accepts the source and has capacity,
including multiple mDNS readers on port 5353.

## TCP buffers and wire options

The native table allocates a control block and two separate rings from the
kernel object allocator on active open or receipt of a listener's SYN.
Each half-open child uses two 4 KiB rings. Its SYN-ACK advertises 4096
unscaled bytes and chooses the shift for the receive size in force at
the SYN. A valid final ACK obtains both requested rings before any ACK
payload is accepted. If either allocation fails, the child keeps its
small rings and the SYN-ACK retransmission timer. The listener's opening
effective UID pays for its children, including queued children.

The base accounts allow 4 MiB per UID and 6 MiB per table for default
and explicitly sized rings. All 128 default pairs for one UID consume
exactly 4 MiB. The 160 table slots need 5 MiB. Automatic growth above
the default sizes shares a separate 2 MiB allowance, capped at 1 MiB
per UID. Growth stops if the combined charge would cross either base
limit. Subsequent default pairs can still use the full base accounts.
Explicit settings can exhaust those accounts. The maximum combined
commitment is 5 MiB per UID and 8 MiB per table. A serialized replacement
can temporarily take another 1 MiB. Control blocks have a separate charge.
Physical allocation can fail earlier, including from fragmentation.

TCP doubles the send ring on ACK progress when at least half the ring was
queued and the congestion window reaches half its size. It doubles the
receive ring when the application drains half a ring within a measured
RTT (100 ms before a nonzero sample). Without scaling, automatic growth
stops at 64 KiB. With scaling a ring can reach 1 MiB. The old allocation
stays live until the new one holds the retained data and all receive gaps
at their original sequence offsets.
Failed growth leaves the size and bytes intact. Automatic retries wait
one second. Standalone transport models can still use fixed in-object rings.

Empty automatic rings return to their default size after ten seconds
idle. Last close also trims empty pinned rings, waiting for ACKs before
trimming any retained output. Under allocation pressure the table first
trims empty automatic rings and then reclaims eligible FIN-WAIT-2 orphans.
When a UID's own growth limit blocks restoration, only its rings are
trimmed. Further segments can try an allocation immediately. The same
receiver waits one second before another reclaim sweep unless a ring of
its UID becomes idle in the meantime.
Trimming returns the growth charge immediately. The old advertised
right edge remains valid. An in-order FIN needs no storage. Payload
that fits the current ring, including any preceding hole, uses it directly.
Direct loopback tests the planned payload against the receiver's free
space. Only a transfer that needs more room requires ordinary ingress.
For a segment extending further into the offered window, TCP tries to
restore the full ring with reclaim. A quota or allocation failure leads
to a bounded search for the largest available page multiple that covers
the arriving bytes. Only the installed ring retains a charge.
If even the minimum fails, TCP can keep an in-order prefix and ACKs up
to the first missing byte. Unstored bytes receive no SACK and can be
retransmitted. After a failed restore, ACKs offer only the free space
in the current ring, down to zero when full. Each read that opens another
wire window unit requests an update until the old credit is backed again.
The sender can use persist while the reader is paused. Segments already
in flight remain eligible up to the earlier right edge.

Out-of-order ranges prevent trimming. TIME-WAIT needs
only the control block for duplicate FINs and the final ACK. A live
reader after SHUT_WR keeps its unread receive data until the last read
or close.

Linux `SO_SNDBUF` and `SO_RCVBUF` pin the selected direction to the
requested payload capacity rounded up to 4 KiB pages, clamped to 4 KiB
through 1 MiB. They do not include a bookkeeping multiplier. Before open,
reads return the configured initial sizes. Listener changes apply to future
SYNs. On a live stream getsockopt reports the current allocation, including
automatic growth. A resize that would discard queued data or revoke
receive credit fails. The native ABI still has no setsockopt call.

TCP offers Window Scale and SACK-Permitted on SYN and answers each
independently on SYN-ACK. The SYN and SYN-ACK fields always count bytes.
With scaling negotiated, the native receive shift is four by default.
A receive size pinned at or below 65,535 bytes before open selects
shift zero for byte precision. The shift stays fixed even on a later
resize. The peer's shift is capped at 14. The largest local advertisement
is 1 MiB less 16 bytes. A receiver honors earlier credit after rounding
down a later advertisement. An unscaled peer sees at most 65,535 bytes.

The receive ring holds up to 16 disjoint ranges beyond the readable
prefix. Each range occupies its actual position in the window. Overlaps
count once. The advertised right edge already includes this space.
ACKs report up to four merged SACK blocks in most-recent-first order.
A full range table drops additional disjoint data for retransmission.
SACK bytes share the segment's MTU budget with data.

The sender tracks up to 32 SACK ranges within submitted data. It uses
new reports to detect loss, estimate remaining data in flight and select
holes for retransmission before the timeout. Only cumulative ACKs release
send bytes. Timeout or entry to persist clears the reports. Without SACK,
three duplicate ACKs and NewReno partial ACKs drive fast recovery.

A fast retransmission of the oldest outstanding byte restarts the RTO on
submission. Retransmitting later holes leaves that deadline unchanged.
An ACK covering the old recovery point permits recovery of a new flight.
On the second consecutive data timeout, a large segment gets a smaller
retry to handle missing ICMP MTU feedback. Submission limits the rest of
that connection to a 576-byte IPv4 or 1280-byte IPv6 packet including
options. This heuristic can reduce throughput after congestion loss.
There is no upward probing. Carrier loss suppresses device transmit credit
until the next positive carrier sample. The normal route retry budget
applies when an address disappears. User timeouts still run.

Synchronized connections check the reset sequence itself, independent of
payload length. A nonexact in-window reset elicits a rate-limited challenge
ACK under [RFC 5961](https://www.rfc-editor.org/rfc/rfc5961#section-3.2).
TIME-WAIT ignores resets and keeps Ethernet tuples for two MSLs.

TCP retains the RFC 6298 RTT estimator and Karn's retransmission rule.
It does not negotiate timestamps or provide PAWS. At 100 Mbit/s even
a continuous payload takes over 343 seconds to reuse sequence numbers,
longer than the 120-second maximum segment lifetime. Faster links that
can wrap within that lifetime lack protection against old duplicates.

## Idle and packet work

CPU 0 takes the network service gate inside its idle window. It converts
absolute network milliseconds to monotonic nanoseconds with saturation.
The earliest scheduler, module, storage, device poll or network deadline
bounds the wait. CPU 0 samples the housekeeping sequence before the link
pass. A remote IRQ drain after the pass cancels halt admission or sends
a device IPI even if the line has already been cleared. The network deadline covers TCP retransmit, persist, delayed ACK,
route retry, orphan retirement, FIN-WAIT-2 and TIME-WAIT. It also covers
ARP and IPv6 neighbour probes, address and route lifetimes, duplicate
address detection, router solicitations and the optional link diagnostic.
The TCP endpoint table maintains separate minima for timers, local output
and Ethernet output. Only Ethernet output is gated by transmit credit.
A slot update repairs the affected path in a binary tree. A deadline
query reads the root, and timer and output selection skip idle subtrees.

Linux receive and send timeouts, poll and nested epoll timers use the
scheduler heap. DNS resolution runs outside this stack. A resolver waiting
on a socket uses the same receive or poll deadline as any other caller.

A nonempty UDP FIFO or TCP output with credit, loopback work, deferred
closes and undelivered readiness changes require another pass. CPU 0 also checks the network
deadline before repeating a syscall and keeps it as a limit for the turn.
A socket update on any CPU posts CPU 0 and cancels its published idle
window unless local delivery settled its readiness work and left no
earlier deadline. A wake still posts independently. The first remote
cancellation sends one kick. The first link
pass samples the NIC even if activation already published FIFO space.
A driven link then uses device posts for RX and can retry a blocked FIFO
without one. A full control queue defers new solicitations until
space returns, while expiry still runs. A link without a bound line
requests a poll within 10 ms. RX budget exhaustion reposts the device
immediately.

## Linux interface enumeration and socket options

### Route netlink

Linux AF_NETLINK (16) supports NETLINK_ROUTE (protocol 0).
Other protocols return EPROTONOSUPPORT. Start with `route_transfer_call`
in `src/user/runtime/entry.cpp` and `route_dump` in
[linux_route_dump.hpp](../../include/ok/user/linux_route_dump.hpp).
[linux_route_change.hpp](../../include/ok/user/linux_route_change.hpp)
validates mutations. `sched::RouteDump` in `resources.hpp` owns the
receive queue. Waits use `ThreadWaitReason::device_read` with
`route_wait_key` for the open description. The service gate serializes
port selection. The description table protects the scan of live bindings.

The direct Linux NETLINK_ROUTE calls below operate on a shared open
description. A duplicate descriptor keeps its binding and unread replies.
Final close releases both. Port zero prefers the process ID, then an
unused high ID. Replies have kernel source address and carry the local
port ID and request sequence in their netlink headers.

| Socket calls | Supported behavior |
| --- | --- |
| socket, bind, getsockname, connect, getpeername | RAW or DGRAM, kernel peer, unicast requests and group subscriptions at bind. An occupied explicit port returns EADDRINUSE. Sending or connecting binds an unnamed socket. |
| sendto, recvfrom, sendmsg, recvmsg, read, write, readv, writev | Up to eight vectors per message on this socket. PEEK preserves the datagram. TRUNC returns its full length. recvmsg sets MSG_TRUNC on short copies. WAITALL still ends at the first datagram. |
| sendmmsg, recvmmsg | One datagram per message, per-message lengths, partial batch counts and receive timeout. |
| poll, select, epoll | Writable, readable with queued data. Empty nonblocking receives and DONTWAIT return EAGAIN. |
| setsockopt, getsockopt | SO_SNDBUF and SO_RCVBUF double and clamp the requested byte count. SO_RCVTIMEO supports legacy and time64 layouts. SOL_NETLINK accepts integer NETLINK_CAP_ACK, NETLINK_EXT_ACK and NETLINK_GET_STRICT_CHK. ADD_MEMBERSHIP and DROP_MEMBERSHIP are set-only. |

Dumps snapshot the interface during send. Receives return one datagram
at a time with whole aligned records through NLMSG_DONE. Link records
supply names, indices, types, flags and link addresses. Address records
include prefix, scope, address and IPv4 labels and broadcasts where
applicable. Ethernet is eth0 at 1 when configured. IFF_RUNNING and
IFF_LOWER_UP follow its carrier. IPv4 loopback is lo at
2. SIOCGIFINDEX and SIOCGIFNAME on the Unix datagram socket used by
musl also recognize these links.

| Direct NETLINK_ROUTE request | Support on eth0 |
| --- | --- |
| RTM_NEWADDR, RTM_DELADDR | IPv4 or IPv6, IFA_LOCAL and/or IFA_ADDRESS, eth0 or IPv4 alias label, derived IPv4 broadcast, IFA_CACHEINFO, IFA_FLAGS including IPv6 NODAD and NOPREFIXROUTE |
| RTM_NEWROUTE, RTM_DELROUTE | Main unicast table, RTA_DST, RTA_GATEWAY, RTA_OIF, RTA_PRIORITY, RTA_TABLE. Replace selects a configured prefix and metric |
| RTM_GETLINK | Dump or single lookup by index or IFLA_IFNAME. Includes MTU and accepts the VF and skip-stats hints. |
| RTM_NEWLINK, RTM_SETLINK | Change IFF_UP by Ethernet index only |
| RTM_NEWNEIGH, RTM_DELNEIGH | IPv4 or IPv6 NDA_DST on eth0. Installation requires a unicast NDA_LLADDR and permanent, reachable or stale state. |
| RTM_GETNEIGH | IPv4 ARP and IPv6 neighbour snapshots including NUD state, router bit and resolved MAC |
| RTM_GETADDR | Both families, remaining lifetimes, permanent, temporary, deprecated, tentative and DAD failure flags |
| RTM_GETRULE | Fixed lookup rules for local and main, plus IPv4 default. No policy changes. |
| RTM_GETROUTE | Dumps of both families with output index, gateway, protocol, metric and finite lifetimes. Single host queries return the resolved output index, destination, preferred source and optional gateway. |

The sender needs effective UID 0 for changes. REQUEST is required.
CREATE, EXCL and REPLACE select route creation, duplicate rejection and
replacement. Address creation accepts a missing CREATE as Linux does.
An existing manual address can have its lifetimes replaced. Full address
or route tables return ENOBUFS. Single route queries accept an optional
local source, output device and UID. UID has no effect on lookup.
Strict checking requires full headers on link, address, route, rule and
neighbour dumps and rejects unsupported header fields.

SO_SNDBUF defaults to 4,128 bytes and clamps to 2,048–4,128.
SO_RCVBUF defaults to 65,536 bytes and clamps to 2,304–65,536.
A send must fit SO_SNDBUF minus 32 bytes. One scratch page holds
a request of at most 4096 bytes. The receive
queue holds at most 16 pages, with up to 4080 data bytes per page.
The maximum replies for a mutation batch must fit a receive page.
Each uncapped error reserves the aligned request plus 20 bytes. CAP_ACK
limits the echoed request to its header. EXT_ACK reserves up to another
32 bytes for an aligned NLMSGERR_ATTR_MSG on error. Replies must also
leave space for unread requests on the scratch page. Full
queues return ENOBUFS before applying the batch. A malformed outer length
fails the send. An invalid attribute stops the batch before any change.
After validation, operations run in order with independent results.
Errors queue NLMSG_ERROR with the signed target errno and original
request subject to [netlink ACK options](https://man7.org/linux/man-pages/man7/netlink.7.html).
ACK requests also queue a capped success with the original
header. Receive with PEEK to keep the batch or TRUNC to learn its size.

Bind with a mask of RTMGRP_LINK (1), RTMGRP_IPV4_IFADDR (16),
RTMGRP_IPV4_ROUTE (64), RTMGRP_IPV6_IFADDR (256) and
RTMGRP_IPV6_ROUTE (1024). Bind again to change the mask. Unrelated
group bits and multicast destinations return EOPNOTSUPP.
NETLINK_ADD_MEMBERSHIP and NETLINK_DROP_MEMBERSHIP take the one-based
group number (1, 5, 7, 9 or 11). Changes affect the shared description.

Notifications use kernel port and sequence zero, with the group mask
in the source sockaddr_nl. Each successful mutation, interface ioctl,
IPv6 control write and network service pass checks the visible state.
A pass can combine multiple received advertisements or timer events.
Link flags and address state changes send updated records. A route
replacement can send a deletion followed by the new record. A full
listener keeps its queued datagrams and raises POLLERR. Its next receive
returns ENOBUFS. Drain the queue and dump again to resynchronize.


To read RDNSS, send type 68 with flags 0x301 and at least one family byte
after the netlink header. Each returned RTM_NEWNDUSEROPT contains a
16-byte nduseroptmsg, one network-order type 25 option with remaining
lifetime in seconds, and a source router attribute. The OS resolver must
refresh this snapshot. RDNSS has no group notifications.

A [POSIX queue](mqueue.md) can post a 32-byte cookie on this socket.
The receiver accepts MSG_NOSIGNAL and MSG_WAITALL for the user-space
helper. The cookie is a datagram without a route message header.
See `tests/host/linux_route_change_tests.cpp`,
`linux_route_program_tests.cpp` and `linux_program_calls.hpp` for models.

### Internet socket options

Linux IPv6 sockets can use ::1 before link configuration. An interface
configured with IPv6 disabled still gives EAFNOSUPPORT at creation. SO_BINDTODEVICE restricts TCP
and UDP to eth0 or lo. Set TCP device selection before starting the stream.
An empty name clears the binding. Changing an existing binding requires
root. SO_RCVTIMEO accepts the target's legacy timeval and time64 forms.

UDP recvmsg can return IP_PKTINFO, IP_TTL, IPV6_PKTINFO and
IPV6_HOPLIMIT. Enable them with IP_PKTINFO, IP_RECVTTL, IPV6_RECVPKTINFO
and IPV6_RECVHOPLIMIT. Sendmsg accepts one packet info record and one
hop count for the destination family. A dual-stack socket may name its
IPv4-mapped source in IPV6_PKTINFO. The kernel checks the interface
against the route and checks the requested source locally. Control space
is bounded at 128 bytes. Records use the target word alignment and byte
order. A short receive buffer sets MSG_CTRUNC.

IP_RECVERR or IPV6_RECVERR enables a four-entry UDP error FIFO, replacing
the oldest entry on overflow. Poll reports POLLERR. A nonblocking
recvmsg with MSG_ERRQUEUE returns a target-layout sock_extended_err,
offender, original destination and up to 64 quoted payload bytes.
An empty queue returns EAGAIN. A queued error does not end a blocking
receive. Only a refusal does, once, on a connected socket or on one that
enabled the error queue.

Set SO_REUSEPORT before binding. Each overlapping owner must opt in and
have the same effective UID at socket creation. UDP hashes the source
address and port among equally specific unconnected group members. Broadcasts reach
every matching socket. A peer keeps the same receiver while the eligible
group stays unchanged. TCP rotates new SYNs among listeners with backlog
space in the most specific group. When all are full the SYN is dropped
for retransmission. Further segments follow the connection tuple. An
outgoing TCP connection retains port sharing after an explicit bind. A
port assigned by connect stays exclusive and each four-tuple remains
unique. There is no BPF selection.

Linux FIONREAD samples the stream receive queue or the first UDP datagram
without consuming data. A TCP listener returns EINVAL. Connected Unix
streams use the incoming pipe's byte count.

Linux TCP SIOCATMARK reports zero on empty and ordinary receive queues.
SO_OOBINLINE is stored with the socket and inherited on accept. The
transport rejects URG segments and has no urgent queue. MSG_OOB receive
returns EINVAL on a connected stream. MSG_OOB send returns EOPNOTSUPP
without transmitting any bytes. There is no urgent notification.

Linux TCP_CORK holds a short tail until uncork, write shutdown or a 200 ms
deadline. Enabling TCP_NODELAY flushes a held tail. TCP_QUICKACK requests
immediate acknowledgments, including an already delayed ACK. TCP_USER_TIMEOUT
counts milliseconds without progress for outstanding or zero-window data.
SO_KEEPALIVE enables idle probes. TCP_KEEPIDLE and TCP_KEEPINTVL take 1 to
32767 seconds and TCP_KEEPCNT takes 1 to 127 probes. Defaults are 7200, 75
and 9. A reply resets the idle period. A nonzero user timeout takes the
place of the retry count once probing begins. Accept inherits the listener's
policy. SO_LINGER remains unavailable (ENOPROTOOPT).

TCP_INFO copies up to 104 bytes and returns the length copied. It includes
the Linux state number, current retries and probes, RTO, MSS, flight and
congestion estimates, smoothed RTT and variance, receive window and total
retransmissions. Time fields are in microseconds at millisecond resolution.
Untracked fields are zero. This is a read-only prefix.

The Linux sendmmsg and recvmmsg adapters use the target msghdr stride,
write each completed length and return the completed prefix on a later
failure. A batch processes at most 1024 messages. UDP shares the immediate
message path. Unix sockets use their existing message handler. A short
Unix or TCP stream send ends the batch after publishing its length.
TCP copies bounded chunks and uses the ordinary stream state checks.
An incomplete handshake can block. A write after shutdown gives EPIPE
and queues SIGPIPE unless MSG_NOSIGNAL is set. A receive drains buffered
data before reporting ECONNRESET once, even across a batch boundary.

A blocking first operation retries on the scheduler clock, checking the
descriptor installation after a wait. It can still wait without a
restart origin. SO_RCVTIMEO bounds TCP and UDP receives and SO_SNDTIMEO
bounds TCP sends. Socket timeout expiry without progress gives EAGAIN.
With a restart origin and a socket timeout, a caught signal interrupts
the wait with EINTR even under SA_RESTART.
Recvmmsg also accepts relative legacy and time64 timeouts where numbered.
If that deadline comes first, expiry returns zero messages.
After progress it returns on backpressure, including with MSG_WAITFORONE.
The adapter does not implement a separate blocking wait to fill the rest
of a partially received batch. It refuses a MIPS delay slot.
