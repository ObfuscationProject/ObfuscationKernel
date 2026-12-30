# Network core

This records the original net-core slices and their evidence. For the
current behaviour see [Network](../modules/network.md). The
[Astra networking follow-up](astra-net6.md) covers the later address,
multicast, fragmentation and socket changes. Earlier guest results do
not qualify those changes.

WT2.3 `feat/net-core`. Slice 1: the family-generic wire layer. Slice 2: the
neighbour cache and routing tables. Slice 3: the Ethernet interface and the
executor running through it. Slice 4: general TCP. Slice 5: IPv6 transport
endpoints and `AF_INET6` sockets. Slice 6: readiness through wait queues.
Slice 7: the link probe and its QEMU evidence. Follow-up
`net-socket-gaps`: ICMP errors to sockets, socket poll and select on wait
queues, TCP socket names. Follow-up `net-socketcall`: TCP through legacy
socketcall, TCP sendto/recvfrom, connect without bind. Follow-up
`net-socket-options`: Linux connect states and socket options. Follow-up
`net-config`: run-time interface configuration and the DHCP transport.
The network gaps follow-up adds IPv4 loopback, blocking connect, socket
limits and signal interruption of epoll waits. Linux stream calls and accept
now wait through the same captured continuation as connect. UDP recvfrom
also honours the receive timeout.

## Design

- `include/ok/net/ip.hpp` selects the network layer statically. The
  `AddressFamily` concept has `Ipv4Family` and `Ipv6Family` traits: address
  type, header size and builder, pseudo-header sum and ICMP protocol. UDP, TCP
  and ICMP parsers and builders take the family as an explicit template
  argument (`wire::udp<Ipv6Family>(packet)`). The IPv4 overloads in `wire.hpp`
  and `tcp_wire.hpp` are unchanged, and for IPv4 the generic builders emit
  the same bytes. The IPv6 parser skips hop-by-hop, destination-options and
  exhausted routing headers whose options may be skipped, and refuses
  fragments. IPv4 fragments now go through bounded interface reassembly
  before the transport parser sees them.
- `include/ok/net/icmp.hpp` has ICMPv4/ICMPv6 messages, echo and error
  builders (an error quotes what fits in 576 or 1280 bytes) and the neighbour
  discovery messages with RFC 4861 validity checks: hop limit 255, code 0,
  option lengths, multicast targets and unspecified sources.
- `NeighbourCache<Address>` (`neighbour.hpp`) is one state machine for ARP and
  neighbour discovery: INCOMPLETE, REACHABLE, STALE, DELAY, PROBE and
  permanent entries. A request or a solicitation with a source address
  creates a STALE entry; an advertisement only updates a known one and obeys
  the solicited and override flags (RFC 4861 section 7.2.5). Unresolved
  neighbours hold at most three packets each; three unanswered probes delete
  the entry and its packets. Full caches replace the least recently used idle
  entry.
- `RouteTable<Address>` (`route.hpp`) selects the longest prefix, then the
  lowest metric, then the older route. Router-advertised routes expire.
- `EthernetInterface` (`interface.hpp`) owns both caches and both tables. It
  filters the link (its address, broadcast, all-nodes and the solicited-node
  groups of its IPv6 addresses), answers ARP requests for its address,
  answers echo requests, sends port unreachable for datagrams no socket takes
  (rate-limited: ten, then one per 100 ms; never for broadcast, multicast or
  ICMP), configures its link-local address through duplicate address
  detection, solicits routers, takes default routes, on-link prefixes, the
  MTU and SLAAC addresses from router advertisements, and frames egress
  packets through a route and a neighbour, holding them while resolution is
  pending. Frames it originates leave through a four-frame control queue.
- The kernel owns one interface. `NativeUdpService::configure` configures it
  from the OS link: the local address as a /24, the peer as default gateway
  and permanent neighbour, and IPv6 autoconfiguration. The shared Ethernet
  executor passes every received frame to the interface, delivers IPv4 and
  IPv6 TCP and UDP packets to their services, and transmits control frames, released
  packets and TCP segments in that order within its credit. Neighbour
  retention counts as submission. A definite local routing failure has
  its own bounded retries and consumes no TCP sequence space. UDP and
  TCP bind/connect ask the interface for local addresses and routes, so any
  routable IPv4 peer is admitted, not only the static one.
- Without an attached interface `NativeUdpService` keeps the static peer
  profile; only the standalone `NativeUdpExecutor` (hosted tests) uses it.
- `tcp::Connection` (`tcp_transport.hpp`) sends several segments at once,
  bounded by the peer window and the congestion window of its static
  `Congestion` policy (`tcp_congestion.hpp`; the `CongestionControl` concept
  and `NewReno`: RFC 5681 initial window, slow start by at most one segment
  per ACK, congestion avoidance, RFC 6582 fast recovery). Congestion control
  and packet selection use the smallest of the local MSS, peer MSS and
  learned path limit. Before data transmission a change recomputes the
  initial window. A later decrease scales down the byte window without
  restarting slow start. The send ring keeps every byte until acknowledged.
  One retransmission timer covers SND.UNA to SND.MAX. A timeout resends
  the first segment, backs the RTO off and collapses the window to one
  segment. The rest follows as the window reopens (no RTT samples from
  resent data, Karn). Without SACK the third duplicate ACK enters recovery
  and partial ACKs retransmit the next hole. For negotiated options and
  buffer sizing see [TCP window models](astra-tcpwin.md). Segments beyond
  RCV.NXT stay in the receive ring (16 ranges) and join when the gap fills,
  including a kept FIN. A zero window is probed with one byte after one RTO.
  A timed-out probe keeps the congestion window. The token protocol, RST and
  TIME_WAIT rules are unchanged.
- `net::IpAddress` (`address.hpp`) holds either family. `tcp::Endpoint` uses
  it: the connection and the endpoint table parse and build IPv4 and IPv6
  segments and refuse mixed endpoints. `NativeUdpService` sockets carry a
  family fixed at open; IPv6 sockets send through the interface with a
  source selected for the destination, and the executor delivers IPv6 TCP and
  UDP packets.
- `sched::WaitQueue` enlists registrations the scheduler armed (also in
  several queues) and keeps each entry's ticket, so a wait completed
  elsewhere leaves only a stale entry; `notify` offers live waiters to the
  condition's owner. The TCP endpoint table records which slots' readiness
  moved (`take_changed`); `TcpStreamWaits` enlists each waiter in its
  endpoint's queue and re-evaluates readiness only for changed endpoints.
  Descriptor, lost-thread and deadline checks still run on every pass.
- `KernelExtension::network_interface` lets the distribution configure the
  interface (address, prefix, gateway resolved through ARP, IPv6);
  `Kernel::activate_network` prefers it to the static link and starts the
  network clock. Linux UDP retries activation on socket creation while
  unconfigured and checks the captured caller after each extension query.
  IPv4 loopback remains available without a NIC.
  `KernelExtension::network_probe` asks for `LinkProbe`
  (`probe.hpp`): at the first network pass the kernel brings the link up,
  pings the IPv4 gateway and the IPv6 router, reports the autoconfigured
  addresses and exchanges bytes with a TCP echo service, printing
  `OK_NET_LINK`, `OK_NET_ARP`, `OK_NET_PING`, `OK_NET_IPV6`, `OK_NET_TCP` and
  `OK_NET_PROBE`.

## AF_INET6 sockets

- `socket(AF_INET6, SOCK_DGRAM|SOCK_STREAM)` opens a `NativeUdpService`
  socket or a `NativeTcpStreamService` stream of `Family::ipv6`; the stream
  records its family at open, so an unbound stream already refuses IPv4
  endpoints. `AF_INET6` is 10 on all ten Linux profiles
  (`udp_af_inet6` in `linux_udp_data.hpp`) and `OK_AF_INET6` natively.
- Records: `Ipv6SocketAddressCodec` reads and writes the 28-byte
  `sockaddr_in6` (family and scope_id in profile byte order, port and
  flowinfo in network order) and accepts the 24-byte RFC 2133 form as input.
  `encode_socket_name` selects `sockaddr_in` or `sockaddr_in6` by address
  family for getsockname, getpeername, recvfrom and accept; outputs report
  28 and truncate to the caller's capacity. Output flowinfo is 0 and scope_id
  is 1 for a link-local address, else 0; input flowinfo and scope_id are
  ignored. The native `ok_sockaddr_in6` has the same layout and requires
  exactly 28 bytes.
- The following checks cover the default `IPV6_V6ONLY` setting. Clearing
  it before bind enables mapped IPv4 peers on Linux UDP and TCP. Linux
  personality: a record shorter than 24 bytes is EINVAL; bind and connect
  refuse a non-`AF_INET6` record with EAFNOSUPPORT; sendto with an
  `AF_INET` record is ENETUNREACH, with an unknown family EINVAL and with
  `AF_UNSPEC` uses the connected peer (`udpv6_sendmsg`). An IPv4-mapped
  address is EINVAL for bind and ENETUNREACH for connect and sendto. UDP
  `AF_UNSPEC` connect still disconnects. Native personality: a record of
  another size is EINVAL, another family EAFNOSUPPORT, mapped addresses as
  above.
- IPv4 sockets keep their record rules unchanged, including an `AF_INET6`
  record to an IPv4 socket (Linux UDP EAFNOSUPPORT, Linux TCP EOPNOTSUPP,
  native EINVAL).

## Socket errors, names and poll

- ICMP errors reach the transport whose packet they quote.
  `classify_icmp_error` gives each error a kind and a hard/soft class
  (Linux `icmp_err_convert` and `icmpv6_err_convert`; IPv4 protocol
  unreachable and codes 7 and 8 map to the nearest kind). `icmp_quote` reads
  the quoted header and the first eight transport bytes. The executor routes
  each error by quoted protocol and endpoints. It ignores errors sent to a
  broadcast or multicast address, as Linux `icmp_rcv` does.
  - TCP follows Linux `tcp_v4_err`. The quoted sequence must lie in
    [SND.UNA, SND.MAX). A hard error ends a handshake with that failure. A
    soft error, or a hard error on an established connection, is remembered
    and named if the connection later times out, and acknowledged progress
    forgets it. Fragmentation needed and packet too big lower the path
    limit and trigger a resend from SND.UNA if the send MSS falls.
    The MTU is floored at 576 for IPv4 and 1280 for IPv6.
    The path limit is kept apart from the peer's MSS option, so a
    report during the handshake survives the SYN-ACK. Failures map to
    ECONNREFUSED, EHOSTUNREACH, ENETUNREACH, EACCES and EPROTO, with per-profile
    numbers in `linux_tcp_data.hpp`.
  - UDP can learn a path limit and queue extended errors. A hard port
    unreachable on a connected socket also wakes waiters, makes poll report
    POLLERR, and is reported once as ECONNREFUSED by the next receive (before
    any queued datagram) or send.
- Poll and select over TCP streams have a readiness provider
  (`tcp_stream_poll.hpp`, Linux `tcp_poll`):
  - an unconnected stream reports POLLOUT|POLLHUP;
  - a listener is readable while a connection waits;
  - a handshake in progress reports nothing;
  - a closed or failed connection reports POLLIN|POLLOUT|POLLHUP, plus
    POLLERR if it failed.

  Before this, such a poll failed with ENOSYS.
- Poll and select register TCP endpoint and UDP socket wait channels,
  then recheck readiness before sleeping. A connected local UDP socket is
  writable independently of device transmit credit. Binding, connecting
  or disconnecting advances the UDP readiness sequence and marks the socket
  for wakeup whenever local writability changes. On a configured link the
  shared UDP observer reports whether the transmit FIFO has room. A full
  FIFO that gains space wakes poll waiters even if the flush spends the
  last NIC credit. Queued frames veto idle and repeated syscall entry.
  TX-only recovery counts as a poll wake even on a driven link. A failed
  executor wakes its waiters.
- A failure is reported once, as Linux `sock_error` clears `sk_err`.
  - TCP: the next read, write, connect or `getsockopt(SO_ERROR)` takes it.
    Afterwards the closed connection reads EOF, writes EPIPE and polls
    without POLLERR, until a connect disconnects it (see Connect states). `SO_ERROR` also takes a remembered soft ICMP error
    (`sk_err_soft`).
  - UDP: `SO_ERROR` takes a pending refusal like a receive or send would.
    getsockopt on a UDP socket used to be ENOTSOCK.
  - `SO_TYPE` reports SOCK_STREAM or SOCK_DGRAM. Option lengths follow
    `sk_getsockopt`: the length is read, and a negative one is EINVAL,
    before the error is taken. At most four bytes are copied, and the copied
    size is written back. The other options are under Socket options.
- TCP getsockname reports the bound name (an unbound stream reports the
  family's unspecified address). getpeername reports the peer of a connected
  stream and ENOTCONN in SYN_SENT, CLOSE and LISTEN (Linux `inet_getname`).
  Records come from `encode_socket_name`; the length rules match the UDP
  calls (truncate to the capacity, report the full size, a negative length
  is EINVAL).

## Socketcall, send/recv and connect without bind

- TCP works through legacy socketcall(2) on the profiles that have it
  (i386, MIPS O32, 32-bit PowerPC).
  - Before, only accept/accept4 (selectors 5, 18) reached TCP. A TCP socket
    could not be created, connected, named, read, written or shut down through
    socketcall, and getsockopt (15) was EOPNOTSUPP for TCP and UDP.
  - `TcpSocketcall` (`src/user/tcp_socketcall.hpp`) maps the selectors to the
    direct calls; send and recv become sendto and recvfrom without an address.
    It holds the `net/socket.c` argument counts and decodes the argument array
    in the profile's byte order.
  - At capture, one copied head of the array decides the owner:
    - socket, for `SOCK_STREAM`;
    - the descriptor calls, for a TCP descriptor;
    - getsockopt and setsockopt, for a TCP or a UDP descriptor.

    Everything else stays with the UDP and UNIX paths. The runtime reads the
    descriptor and every argument from the array.
  - musl 1.2.5 tries the direct calls first and uses socketcall only after
    ENOSYS. This matters for libcs that call socketcall directly.
- sendto and recvfrom on a TCP stream run as write and read with flags. They
  used to be refused with EOPNOTSUPP, which broke musl send() and recv().
  - `MSG_DONTWAIT` skips the wait, `MSG_NOSIGNAL` suppresses SIGPIPE on
    EPIPE, `MSG_PEEK` leaves bytes queued and `MSG_WAITALL` waits for the
    full receive length. A peek stops at a full receive buffer.
  - sendmsg and recvmsg use the same stream path, including socketcall
    selectors 16 and 17. The runtime copies the target msghdr and iovecs
    before waiting. recvmsg reports no address or ancillary data.
  - sendto copies and validates a destination, then ignores it.
  - recvfrom names no source. It writes a zero source length after the data,
    as `__sys_recvfrom` does.
- connect on an unbound stream binds it first, as `inet_autobind` does. It
  takes the source address the interface selects and the next free port of
  49152-65535. No free port gives EADDRNOTAVAIL. If listen or connect fails
  before acquiring an endpoint, the stream releases its new reservation.
  An explicit bind, including one to port zero, survives.

## IPv4 loopback and TCP capacity

- The attached interface supports local sockets even with no network
  extension. All IPv4 addresses in 127/8 are local. TCP and UDP bind to
  individual aliases or the wildcard, with port zero selecting a free
  ephemeral port. Unbound local clients use 127.0.0.1. An accepted child
  names the actual destination address even on a wildcard listener.
- UDP reservations overlap only within one family on the same port, for
  equal addresses or a wildcard on either side. A connected socket reports
  the selected source through getsockname and keeps its original reservation.
  Disconnect restores the bound address and releases an automatically
  selected port. Delivery checks every candidate's local address and peer
  before queuing to the most specific match.
- A local UDP send queues the datagram directly. A connected sender sees
  a one-shot refusal for an unbound destination. TCP completes the sending
  ticket and feeds the packet into the endpoint table. Each pass handles
  at most 32 sends, including replies. A SYN to an absent listener gets
  RST+ACK. A full backlog leaves the attempt to retransmit.
- Read and write shutdown are independent. TCP validates both directions
  before committing SHUT_RDWR in one readiness change. A pending handshake
  or closed connection gives ENOTCONN and preserves any pending error.
  SHUT_RD makes an empty read return EOF while leaving queued and newly
  arriving data readable. SHUT_WR keeps the receive side open.
- Last release with unread bytes queues RST. Otherwise the orphan sends
  its queued bytes and FIN, and resets on new payload. The reset uses the
  ordinary transmit ticket and survives a refused submission. The slot
  retires on accepted submission. FIN-WAIT-2 expires after 60 seconds
  without an owner. Under table pressure the oldest eligible orphan in
  FIN-WAIT-2 can yield its slot. At the UID limit only an orphan charged
  to that UID can do so.
  Local TIME_WAIT can retire when the peer has closed or also entered
  TIME_WAIT, since no local packets remain in flight. Ethernet connections
  retain ordinary TIME_WAIT.
- The global limits are 192 streams, 160 protocol connections, 32 listeners
  and 64 children per listener. The creating effective UID owns the stream
  and the listener owns its children through acceptance. Each UID can hold
  128 streams, 128 connections and 16 listeners. Every connection charges
  the kernel allocator on demand for its control block and two rings.
  Rings start at 16 KiB each by default and can grow to 1 MiB.
  Their whole-page charges last through closing
  until reclamation. TCP advertises at most 1460 bytes for IPv4 and 1440
  for IPv6. Both open paths use the interface MTU minus fixed IP and TCP
  headers. IPv6 router MTU changes apply to live connections. IPv4
  loopback is independent of Ethernet.
  The 64 descriptors per process include the listener, standard
  descriptors and other files.
- The TCP table, service and wait layouts, UDP socket state
  and readiness, restart family and TCP SDK capacity markers change exported C++ headers. The module ABI
  number stays at 100 in this worktree pending the paired SDK update at
  merge. Rebuild consumers against the matching SDK.

## Blocking Linux socket calls

- read, readv, recvfrom and recvmsg wait for data or EOF. write, writev,
  sendto and sendmsg queue the whole request, waiting for space as needed.
  Nonblocking calls return available progress or EAGAIN. A reset preserves
  in-order receive bytes before ECONNRESET. Reading the pending error
  through a socket call or SO_ERROR consumes it.
- accept and accept4 wait on the listener. A wake is a chance to retry the
  checked accept transaction. Only one caller can take a child. A losing
  caller waits again without reserving a descriptor or child.
- The connect continuation also owns these waits. The bounded poll object
  stores copied vectors and progress in the space used for epoll reports.
  Each retry checks the captured image, ticket, descriptor installation
  and endpoint. Each payload copy uses the current address space. A closed
  or replaced descriptor ends a parked call with EBADF or its partial count.
  Another descriptor for the same open file remains usable.
- Local delivery can make the peer ready during the caller's own socket
  operation. In particular a read sends a window update, allowing queued
  data and its ACK to free space for a blocked writer. The caller drains
  the changed-slot bits through the same channel wakes as the link poller
  before sleeping or returning. The scheduler still handles Linux wait
  deadlines.
- TCP sends use the send timeout. TCP receives, accept and UDP recvfrom
  use the receive timeout. One deadline covers retries. Expiry gives EAGAIN
  and a caught handler gives EINTR, with SA_RESTART available only without
  a timeout. After progress a signal, expiry or stream error returns the
  byte count. UDP keeps its existing captured receive owner and checks
  for a datagram on the original socket before expiry or EBADF.

## Connect states and socket options

- A stream keeps the socket layer's state (`TcpSocketState`: unconnected,
  connecting, connected), as Linux `socket.state`, and connect follows
  `__inet_stream_connect`:
  - A listener or a connected stream is EISCONN; a listener used to be EINVAL.
  - A blocking connect waits on the original open description. Every check
    uses the endpoint generation and `connect_complete`, including signal
    selection. A full send buffer cannot hide completion. A caught signal
    gives EINTR, with restart possible for an untimed wait under SA_RESTART.
    A finite send timeout gives EINPROGRESS at expiry. The handshake continues.
  - A nonblocking connect starts with EINPROGRESS. Poll and epoll report
    completion through writability and errors. SO_ERROR takes a pending
    failure once. Another nonblocking connect during the handshake gives
    EALREADY. After establishment the next connect returns 0 and marks
    the socket connected. Further calls give EISCONN.
  - Once the attempt closed, connect reports its error, or ECONNABORTED when
    it was already reported (by a read, a write or `SO_ERROR`). It then
    disconnects: the connection is released, an explicit binding stays and
    a binding connect chose is dropped (`inet_put_port`, `inet_reset_saddr`).
    The next connect starts a new attempt. Before, a reported failure left
    the stream EISCONN for good.
  - A disconnected or never connected stream polls writable and hung up,
    reads ENOTCONN and sends EPIPE (`sk_stream_wait_connect`, also for a
    listener, which used to be ENOTCONN).
- Socket options (`ok/abi/linux_tcp_data.hpp` per profile, MIPS renumbers
  them; native `OK_SO_*` in `ok/uapi/syscall.h`):

  | Option | TCP | UDP |
  | --- | --- | --- |
  | `SO_TYPE`, `SO_ERROR` | as before | as before |
  | `SO_REUSEADDR`, `SO_KEEPALIVE` | stored flag | 0 |
  | `SO_SNDBUF`, `SO_RCVBUF` | current sizes, initially 16384 each | 1472, 2944 |
  | `SO_SNDTIMEO` | Linux connect and send timeout | - |
  | `SO_RCVTIMEO` | Linux receive and accept timeout | Linux receive timeout |
  | `SO_ACCEPTCONN` | 1 on a listener | 0 |
  | `SO_PROTOCOL`, `SO_DOMAIN` | 6, the family | 17, the family |
  | `TCP_NODELAY` | stored flag | - |

  - getsockopt reads the length first at `SOL_SOCKET`, the protocol's own
    level, `SOL_IP` and (IPv6) `SOL_IPV6`, where an unknown option is
    ENOPROTOOPT. Any other level is EOPNOTSUPP on IPv4 (`do_ip_getsockopt`)
    and ENOPROTOOPT on IPv6 (`ipv6_getsockopt`). Before, everything except
    `SO_ERROR` and `SO_TYPE` was EOPNOTSUPP.
  - Linux setsockopt accepts legacy and time64 timevals. Zero disables the
    deadline and out-of-range microseconds give EDOM. A finite interval
    saturates at the largest stored duration and its deadline at the last
    representable nanosecond of the sampled clock. The native ABI has
    no setsockopt. For integer values Linux setsockopt sets
    `SO_REUSEADDR`, `SO_KEEPALIVE` and `TCP_NODELAY` on a TCP stream and
    sets `SO_SNDBUF` and `SO_RCVBUF` in whole pages. At `SOL_SOCKET` and
    `SOL_TCP` a length below an int is EINVAL and the int is copied before
    the name is checked; read-only and unknown names are ENOPROTOOPT. Other
    levels are ENOPROTOOPT without a copy (`ip_setsockopt`). An accepted
    stream inherits its listener's options (`sk_clone`).
  - The stored flags change nothing on the wire yet: there is no Nagle delay
    to disable, no keepalive timer and no TIME_WAIT reuse in bind.

## Interface configuration and the DHCP transport

Follow-up `net-config` (module ABI 84, UAPI unchanged), paired with OS
`feat/net-config`, lifts the five limits that kept a DHCP-acquired address
off the guest (OS `docs/qualification/NET_SERVICES.md`, module ABI 83:
`bind-port-68=EACCES so-broadcast=ENOTSOCK broadcast-send=ENETUNREACH`, no
0.0.0.0 source, no user-space configuration, blocking UDP sends EOPNOTSUPP).

- **Run-time IPv4 configuration** (`EthernetInterface`). `configure()` stays
  the one-time link activation (hardware address, MTU, IPv6, an optional IPv4
  address); `set_ipv4`, `clear_ipv4`, `add_route4`, `remove_route4` and
  `set_up` change the rest with Linux's devinet and FIB semantics reduced to
  one address per interface:
  - Replacing or removing the address, or changing its prefix, flushes every
    IPv4 route, as Linux does when a device loses its last address
    (`fib_disable_ip`); the new address gets its connected route and the
    caller adds the gateway again (netd: address, netmask, default route).
    Any prefix 0-32 is accepted; /31 and /32 have no directed broadcast.
  - A gateway must be on link (a connected route covers it) and not the
    interface's own address; an identical prefix and gateway is
    `already_exists` whatever the metric (Linux would add a second route of
    another priority). Deletion matches the gateway and metric when given.
  - Down (IFF_UP clear) filters receive, refuses egress and the routing
    checks, and flushes the IPv4 routes; up restores the connected route but
    not the gateway, as on Linux. IPv6 addresses and routes are kept across
    both (Linux would restart autoconfiguration), and so is the neighbour
    cache.
  - A lost carrier clears IFF_RUNNING only. When it returns, neighbours are
    resolved again and routers solicited; advertised routes, DNS servers and
    preferred lifetimes end after 15 s unless a router repeats them (Linux
    leaves this to its network daemons).
  - Without an IPv4 address only limited broadcasts are delivered; unicast
    to an address the interface does not hold is filtered as on Linux, so a
    client without an address asks for broadcast replies (the RFC 2131
    BROADCAST flag; netd's client sets it and the OS peer honours it).
  - Egress refuses an IPv4 source the interface no longer holds (an address
    replaced under an open connection), so no stale-address packet leaves;
    0.0.0.0 leaves. A directed broadcast is no longer a unicast route, and
    port unreachable is never sent for a non-local destination.
- **What reconfiguration does to open sockets.** A UDP socket bound to the
  wildcard sends from the interface's current address (0.0.0.0 while there
  is none) and keeps receiving; implicit binding now keeps the wildcard
  address in interface mode (Linux autobind), so broadcast replies and a
  later address reach it. A UDP socket bound or connected to a removed
  address stops receiving and its sends are EINVAL (Linux: the source is not
  local). A TCP connection on a removed address keeps its state as on Linux,
  which neither moves nor resets it: its segments to the old address are
  filtered and its own segments are dropped at egress, so it times out by
  retransmission or the application closes it.
- **UDP options and broadcast** (`NativeUdpService`, the Linux UDP body).
  setsockopt on a Linux UDP socket was ENOTSOCK. It follows
  `__sys_setsockopt`, `sk_setsockopt` and `udp_lib_setsockopt`: a negative
  length is EINVAL first; at `SOL_SOCKET` an int is required (EINVAL, then
  EFAULT) and `SO_BROADCAST`, `SO_REUSEADDR` and `SO_KEEPALIVE` are stored,
  `SO_SNDBUF` and `SO_RCVBUF` accepted, read-only and unknown names
  ENOPROTOOPT; `SO_BINDTODEVICE` takes at most IFNAMSIZ - 1 name bytes, binds
  to "eth0" or "lo", unbinds on "" or zero length, returns ENODEV for other names and
  EPERM when an unprivileged caller rebinds; `SOL_UDP` reads the int and
  names nothing. See the network guide for IP options. getsockopt
  reports the stored flags and `SO_BINDTODEVICE` (length 0 unbound, IFNAMSIZ
  required bound). `SO_BROADCAST` is 0x20 on MIPS, `SO_BINDTODEVICE` 25
  everywhere (`ok/abi/linux_tcp_data.hpp`). Sending to, or connecting to,
  255.255.255.255 or the subnet broadcast needs `SO_BROADCAST` (EACCES
  otherwise, as `udp_sendmsg` and `ip4_datagram_connect`); the datagram
  leaves on the Ethernet broadcast address. With one interface a limited
  broadcast always leaves through it (Linux needs a route or
  `SO_BINDTODEVICE` when the device has no address). UDP sockets may now
  share an overlapping bind with mutual `SO_REUSEADDR`. The native UAPI gains no option names:
  native UDP has no `SO_BROADCAST` (the native ABI has no setsockopt call)
  and its broadcasts stay EACCES.
- **Source address.** An IPv4 datagram's source is the socket's address,
  else the interface's current address, else 0.0.0.0 (a DHCP DISCOVER and
  REQUEST before configuration).
- **Privileged ports.** `inet_bind`/`__inet6_bind` with CAP_NET_BIND_SERVICE
  reduced to euid 0 (no capability sets): root binds ports 1-1023, other
  callers get EACCES, IPv4 and IPv6, Linux and native personalities (native
  was EINVAL for everyone). `NativeUdpService::bind` leaves the policy to the
  system call layers.
- **Blocking sends.** A send on a blocking UDP socket was EOPNOTSUPP. It never
  waits (the frame is queued, held for neighbour resolution or refused), so
  it now runs immediately; a full device ring is ENOBUFS for a blocking
  socket and EAGAIN for a nonblocking one (Linux UDP does not wait for the
  device queue either). Blocking receives keep the captured receive path.
- **Interface ioctls** (`ok/user/linux_interface_ioctl.hpp`, numbers and the
  per-profile ifreq, ifconf and rtentry layouts in
  `ok/abi/linux_interface_ioctl.hpp`). An ioctl on a Linux UDP or TCP socket
  with an interface request follows `sock_do_ioctl` -> `dev_ioctl`,
  `devinet_ioctl` and `ip_rt_ioctl` for the one interface "eth0" (index 1;
  the IPv6 scope identifiers already used 1):

  | Request | Behaviour |
  | --- | --- |
  | `SIOCGIFCONF` | the interface while it has an IPv4 address (size query with a null buffer) |
  | `SIOCGIFNAME`, `SIOCGIFINDEX`, `SIOCGIFMTU`, `SIOCGIFHWADDR` | index 1, MTU, `ARPHRD_ETHER` and the MAC |
  | `SIOCGIFFLAGS` / `SIOCSIFFLAGS` | `IFF_UP`, `IFF_BROADCAST`, `IFF_RUNNING`, `IFF_MULTICAST`; only `IFF_UP` changes; `IFF_RUNNING` needs the device's carrier too |
  | `SIOCGIFADDR`, `SIOCGIFNETMASK`, `SIOCGIFBRDADDR` | EADDRNOTAVAIL without an address; the broadcast is 0 for /31 and /32 |
  | AF_INET6 `SIOCSIFADDR` / `SIOCDIFADDR` | 24-byte in6_ifreq with a 32-bit prefix length and index. Duplicate EEXIST, missing EADDRNOTAVAIL |
  | AF_INET6 `SIOCADDRT` / `SIOCDELRT` | 72-byte ILP32 or 80-byte LP64 in6_rtmsg. On-link and gateway routes. Missing ESRCH |
  | IPv4 `SIOCSIFADDR` | the classful prefix (`inet_abc_len`); 0.0.0.0 removes the address; class D/E EINVAL; the same address changes nothing |
  | `SIOCSIFNETMASK` | contiguous masks only (EINVAL); EADDRNOTAVAIL without an address |
  | IPv4 `SIOCADDRT` / `SIOCDELRT` | EEXIST, ENETUNREACH (off-link gateway), ENETDOWN (down), ENODEV (on-link route without `rt_dev`, or another device), ESRCH; `rt_metric` - 1 is the metric; `RTF_REJECT` EOPNOTSUPP |

  The request is copied first (EFAULT), then changes need euid 0 (EPERM,
  Linux CAP_NET_ADMIN), then IPv4 `SIOCSIFADDR`/`SIOCSIFNETMASK` need `AF_INET`
  (EINVAL), then the name must be "eth0" (ENODEV; alias labels such as
  "eth0:1" included). `SIOCSIFMTU`, `SIOCSIFHWADDR`, `SIOCSIFBRDADDR` and the
  destination and metric requests are EOPNOTSUPP; other requests and other
  descriptors keep the terminal path (ENOTTY). The native personality has no
  interface ioctls. The [network module](../modules/network.md#linux-interface-enumeration-and-socket-options)
  lists the current rtnetlink requests and limits.
- **Boot without IPv4.** A distribution's `network_interface` may return a
  configuration without IPv4; the link activates with IPv6 only and the
  address comes later from user space. The OS DHCP fixture does this; the
  default and `net_probe` images keep their static configuration.
- **Concurrency.** Every interface change runs in a system call under the
  big kernel lock, as the network executor does; the changes touch only the
  interface and UDP service objects.

## Limits at the original qualification

The following list describes the historical slice. In particular, the
Astra changes add IPv6 route dumps, IP options, UDP error queues and
overlapping UDP binds.

- TCP has no timestamps or PAWS. Delayed ACKs and
  receive-window reopening use the current local MSS. Path MTU discovery
  only lowers the send limit on an ICMP report (segments carry DF).
  The learned path limit is never raised and there is no black-hole detection.

- An ICMP error is not checked against the packet's original destination
  beyond the quoted endpoints. There is no `IP_RECVERR` error queue.
- Socket options: no IP-level options, no `SO_LINGER`.
  `SO_KEEPALIVE` sends no probes and `SO_REUSEADDR` does not permit
  overlapping bindings. Native UDP has no `SO_BROADCAST`. Shutdown of a listener
  is ENOTCONN where Linux returns 0.
- Interface configuration: one IPv4 address per interface (no secondary
  addresses or alias labels), no route listing, no MTU or hardware address
  changes, no rtnetlink; taking the interface down keeps IPv6 state.
- TCP vector I/O accepts up to 64 entries. TCP sendmsg with ancillary
  data is unsupported. The mmsg calls and socketcall
  recvmmsg/sendmmsg (19, 20) are not served.
- The OS's default image keeps the static link (gateway as a permanent
  neighbour); only its `net_probe` and net-services images use the routed
  interface, and only the DHCP fixture boots without IPv4. DHCP itself is
  OS netd's.
- QEMU user networking is unavailable with the pinned QEMU (no slirp), so the
  device evidence uses a scripted peer, not a third-party stack.

## Evidence

- Hosted: `scripts/test_net_core.py` runs `net_ip_tests` (golden vectors from
  an independent generator, generic/legacy byte identity, single-bit and
  truncation rejection), `net_neighbour_route_tests` and `net_interface_tests`
  with ASan/UBSan, and compiles `tests/host/net_core_compile.cpp` freestanding
  for all ten profiles. `tests/host/tcp_streams_tests.cpp` drives the
  executor through an attached interface.
- TCP: `tcp_window_tests` (in `test_net_core.py`) covers window growth,
  peer-window limits, fast retransmit and recovery, timeout go-back, Karn,
  reassembly with more ranges than records, zero-window probes and twelve
  transfers of 30 000 bytes between two connections over a channel that
  reorders and drops 0, 10 or 25 % of packets. The existing transport,
  endpoint and stream suites (`tests/host/tcp_streams_xmake.lua`) pass; the
  out-of-order case of `tcp_transport_tests` now expects the kept segment to
  join.
- The hosted `tcp_duplex_tests` model runs for 20 seconds by default.
  Pass the reported seed as its only argument to replay a single run.
  Both peers send through loss, duplication, reordering, receiver stalls
  and route outages. It checks byte delivery, retry reasons and progress
  after the faults stop, and bounds consecutive empty ACKs.
- Sockets (scope=model, hosted): `linux_udp_address_tests` (sockaddr_in6
  vectors and name records on all ten profiles), `linux_udp_receive_order_tests`
  and `linux_udp_operation_body_tests` (family rules, lengths, truncation and
  an IPv6 send, neighbour-resolved resend, receive and connect on all ten
  profiles), `native_udp_receive_tests` (native AF_INET6 bind and recvfrom
  through the runtime), `tcp_streams_tests` and `tcp_accept_transaction_tests`
  (stream family, IPv6 connect and accept, 28-byte accept records on ten
  profiles) and `tcp_immediate_runtime_tests` (both personalities: v6-only
  record rules, an IPv6 connect after neighbour discovery and an accept4
  over the hosted link). None of them executes a guest or a NIC.
- Kernel: `test_network_interface_model` (network/storage roadmap test
  points) runs ARP, echo over both families, neighbour solicitation and
  release of a held reply, and routed egress inside `kernel_main`. It is a
  model test executed on the target CPU, not a NIC or peer test.
- IPv6 transport: `tcp_window_tests` runs four lossy transfers between IPv6
  endpoints and accepts an IPv6 connection through the endpoint table;
  `net_udp_tests` runs both socket families through the UDP service and the
  interface (held, resolved and routed sends, family mismatches).
- Wait queues: `irq_wait_time_tests` covers enlisting, stale entries,
  `notify` and multi-queue enlistment; `tcp_streams_tests` checks that a
  pass without a readiness change evaluates no waiter and that a segment's
  edge evaluates it once.
- Socket errors and poll (hosted, scope=model):
  - `tcp_window_tests` covers ICMP errors built against the connection's own
    segments, both families: hard and soft errors, out-of-window quotes,
    progress forgetting a soft error, the MTU floor, an MTU learned during
    the handshake, and the IPv4 classification table.
  - `net_udp_tests` covers the connected-only, report-once UDP error.
  - `tcp_streams_tests` ignores a broadcast-addressed error, routes errors
    through the executor and wakes a connect waiter.
  - `tcp_immediate_runtime_tests` covers ECONNREFUSED, EHOSTUNREACH and
    ENETUNREACH from an ICMP-refused connect, and ECONNREFUSED from an
    ICMPv6-refused one. Each is reported once, by a
    read, `SO_ERROR` or a second connect, and is then followed by EOF, EPIPE
    and no POLLERR. A negative `SO_ERROR` length leaves the error pending.
    It also covers TCP names, `SO_TYPE` and option lengths,
    UDP sendto and `SO_ERROR` after a refusal (both personalities), the TCP
    poll states, and a blocking poll that stays unevaluated over idle passes
    until data arrives.
  - `native_udp_receive_tests` covers a blocked receiver woken with
    ECONNREFUSED, POLLERR and the same gating for UDP.
  - `scripts/test_net_runtime.py` builds and runs these runtime suites with
    ASan/UBSan, one binary per test.
- Socketcall, send/recv and autobind:
  - `tcp_socketcall_tests` (in `test_net_core.py`) checks selector routing,
    argument decoding in both byte orders and descriptor ownership on all ten
    profiles.
  - `tcp_immediate_runtime_tests` covers stream sendto/recvfrom with flags,
    destinations and source lengths, and connect without bind in both
    personalities.
  - Guest: the paired OS `net-socketcall` fixture (`scripts/test_net_socketcall.py`)
    runs a freestanding Linux program that drives TCP and UDP only through
    socketcall against the scripted peer. It passes on i386, mips and ppc.
- The hosted `tcp_immediate_runtime_tests` model covers no-link local TCP
  and UDP in one and two process records, refusal, shutdown, crossed closes,
  parked listener and data waits, 48 accepts in one process, slab exhaustion
  and reclamation, UID limits, bind rollback, late interface
  activation, UDP poll wakeup without transmit credit and blocking connect
  with a full send buffer, timeout and deadline saturation.
  It also checks the eight Linux stream calls across wakes, receive and
  send deadlines, peeking, reset ordering, accept, descriptor reuse and
  UDP receive expiry. The two-process model checks TCP listener, data and
  write-space wakes without a network pass. Last-close checks cover
  ECONNRESET, EPIPE, pending SIGPIPE and MSG_NOSIGNAL.
  `tcp_endpoints_tests` checks reset submission and retry, FIN-WAIT-2
  timeout and slot pressure with packet and clock models.
  `native_udp_connected_tests` covers UDP reservations and delivery order.
  `native_poll_signal_tests` models competing acceptors, thread retirement,
  cleanup at exec, caught signals, restart, partial progress, SIGPIPE and
  its suppression.
  `tcp_socketcall_tests` imports message layouts for ten profiles.
  `linux_udp_receive_ownership_tests` and
  `linux_udp_restart_runtime_tests` check close and timed interruption.
  `net_service_gate_tests` exercises four loopback pairs with eight host
  threads and lock-order checks. Guest checks for the new waits and buffer
  sizes remain outstanding.
- Connect states and options:
  - `tcp_streams_tests` covers the stream states, disconnect with an
    explicit and an automatic binding, a second attempt from the same
    stream, stored options and their inheritance by an accepted stream.
  - `tcp_immediate_runtime_tests` covers, in both personalities, connect
    after an established attempt (0, then EISCONN), after a failure reported
    by a read, `SO_ERROR` or connect (ECONNABORTED, then a new attempt), with
    an explicit and an automatic binding, the listener cases, every option's
    value for TCP and UDP, the level and length rules of getsockopt and
    setsockopt, and that native setsockopt is ENOSYS.
  - `linux_socket_option_tests` (in `test_net_core.py`) checks the option
    names and errno values of all ten profiles against musl 1.2.5 and that
    a profile's names are distinct.
  - Guest: the paired OS `net-socketcall` fixture now sets and reads the
    options, is refused by the peer's closed port, reports ECONNREFUSED by
    `SO_ERROR` and ECONNABORTED by the next connect, reconnects the same
    socket to the echo service and checks 0 then EISCONN. It passes on i386,
    mips and ppc (`reconnect=pass options=pass`). The ten-profile kernel
    tests, `net_probe` (clean and with 10 % loss) and native userland
    acceptance pass at ABI 83.
- Probe: `net_probe_tests` runs `LinkProbe` against a scripted slirp-like
  gateway (exact marker text), also with ten percent TCP loss each way.
- QEMU device execution (paired OS `feat/net-services`):
  `scripts/test_net_probe.py` boots a `net_probe=y` distribution image on a
  socket netdev against the OS's scripted peer (`tools/net_probe_peer.py`:
  ARP, ICMPv4/ICMPv6 echo, router and neighbour advertisements, a
  retransmitting TCP echo). On x86_64 the guest resolved the gateway, pinged
  it (21 ms), autoconfigured `2001:db8:1:0:11:22ff:fe33:4455`, pinged the
  router and echoed 8192 TCP bytes; with ten percent TCP loss the transfer
  completed after retransmissions with the congestion window collapsed.
  At kernel 956c7be (OS 6f1a208) the same run passes on all ten profiles,
  clean and with ten percent TCP loss, after `xmake test` on each; the
  native UDP socket test (x86_64) reports its blocking receive enlisted and
  evaluated once (`OK_NET_WAITS`). Receipts: ObfuscationEvidence
  `receipts/ObfuscationKernel@956c7be/feat/net-core/` (`device-probe-matrix`,
  `hosted`).
- net-socket-gaps at ABI 82 (kernel 43ba0bb, OS `feat/net-socket-gaps`
  2f2aaf2), on all ten profiles:
  - kernel `xmake test` and SDK export pass;
  - the `net_probe` link probe passes clean and with ten percent TCP loss;
  - `qemu-distro --fs=simplefs --require-native` reports
    `OK_USERLAND scope=hardware acceptance=pass shell_pipeline=pass`.

  The kernel SDK contract tests pass against that OS tree, and so do the
  OS `tests/tools` suite (1341 tests) and the 18 hosted socket runtime
  suites. Receipts: ObfuscationEvidence
  `receipts/ObfuscationKernel@43ba0bb/feat/net-socket-gaps/` (`device-matrix`,
  `hosted`).
- net-config at ABI 84 (kernel 0940a47 for the code and the SDKs, later
  commits docs and one hosted test; OS `feat/net-config` 411bd82):
  - Hosted models (`test_net_core.py --sanitize --toolchain-root`, ASan and
    UBSan, plus the ten freestanding objects, which now instantiate the
    interface ioctls): `net_interface_config_tests` (a DHCP exchange on an
    unconfigured link, lease application and replacement, route and state
    changes, the static boot configuration) and
    `linux_interface_ioctl_tests` (numbers, flags, layouts and every request
    with its error order on all ten profiles) pass, and
    `linux_socket_option_tests` checks `SO_BROADCAST` and
    `SO_BINDTODEVICE`. The 18 socket runtime suites
    (`test_net_runtime.py --sanitize`) pass; `tcp_immediate_runtime_tests`
    drives UDP setsockopt, privileged bind for root and not for others,
    broadcast with and without `SO_BROADCAST`, the 0.0.0.0 source,
    broadcast receive on an unconfigured link, a blocking send and the
    interface ioctls through the configured runtime, and
    `linux_udp_operation_body_tests` the ten profiles' privileged binds and
    blocking sends.
  - The ioctl, flag, layout and option values match musl 1.2.5's headers on
    all ten profiles (a static-assert probe compiled against each profile's
    musl sysroot; receipts).
  - On all ten profiles: kernel `xmake test` and the SDK export pass; the
    paired OS gate with `--require-dhcp` (the DHCP fixture boots without
    IPv4, netd binds port 68, broadcasts from 0.0.0.0, applies
    192.0.2.50/24 and the default route through the ioctls) passes 8/8
    clean and with 10 % loss and 10 % reordering, `--renew` renews by a
    unicast REQUEST from the lease (9/9), the static gate passes clean and
    lossy, and `qemu-distro --require-native` reports
    `OK_USERLAND scope=hardware acceptance=pass shell_pipeline=pass`; on
    x86_64, arm32 and ppc the `net_probe` link probe passes clean and with
    10 % TCP loss and `--no-dhcp-server` applies the static fallback
    through the ioctls. Two ppc lanes stopped once in the first matrix and
    passed on every rerun (OS NET_SERVICES).
  - The kernel SDK contract tests pass against the OS tree, and the hosted
    suite (`scripts/hosted_suite.py`, 149 self runners) passes after
    `native_udp_binding_tests` stopped expecting the service to refuse
    port 80. Receipts: ObfuscationEvidence
    `receipts/ObfuscationKernel@0940a47/feat/net-config/` (`device-matrix`,
    `hosted`).
