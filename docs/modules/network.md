# Network

The kernel network stack is freestanding and bounded. It uses the kernel
object allocator for every TCP connection. The OS owns the NIC driver and
passes Ethernet frames across the extension's network calls. IPv4 loopback
works before any link is configured.

Layers:

- Wire codecs (`ok/net/wire.hpp`, `tcp_wire.hpp`, `ip.hpp`, `icmp.hpp`):
  Ethernet, ARP, IPv4, IPv6 with skippable extension headers, UDP and TCP for
  both families, ICMPv4/ICMPv6 echo and errors, neighbour discovery. Families
  are selected statically through the `AddressFamily` concept.
- Neighbours and routes (`neighbour.hpp`, `route.hpp`): one RFC 4861 cache
  type for ARP and neighbour discovery, and a longest-prefix routing table
  per family.
- `EthernetInterface` (`interface.hpp`): link filtering, ARP and neighbour
  discovery replies, ICMP echo and port unreachable, IPv6 duplicate address
  detection, router solicitation and SLAAC, routed egress with held packets.
  Its IPv4 address, prefix, routes and administrative state change at run
  time (Linux devinet/FIB semantics, one address); the Linux interface and
  routing ioctls on a socket (`ok/user/linux_interface_ioctl.hpp`:
  `SIOCGIFCONF`, `SIOCG/SIFFLAGS`, `SIOCG/SIFADDR`, `SIOCG/SIFNETMASK`,
  `SIOCGIFHWADDR`, `SIOCGIFINDEX`, `SIOCADDRT`/`SIOCDELRT`) reach it, changes
  for euid 0 only. A link may activate without IPv4 (DHCP).
- Transports: `NativeUdpService` (datagram sockets of either family) and the
  TCP endpoint table (`tcp_transport.hpp`, `tcp_endpoints.hpp`);
  `NativeTcpEthernetExecutor` runs both over the interface from the kernel loop.
- Sockets: `AF_INET` and `AF_INET6` datagram and stream sockets in the native
  and Linux personalities. A socket keeps its `socket()` family; IPv6 sockets
  are v6-only. Linux records go through `ok/abi/linux_udp_address.hpp`
  (`sockaddr_in`, `sockaddr_in6` per profile); the native UAPI has
  `ok_sockaddr_in` and `ok_sockaddr_in6`. ICMP errors reach the TCP
  connection or connected UDP socket they quote (Linux hard/soft rules).
  Ports below 1024 are euid 0's. UDP sockets take `SO_BROADCAST` (required
  for limited and directed broadcasts), `SO_REUSEADDR`, `SO_KEEPALIVE` and
  `SO_BINDTODEVICE`, and send from 0.0.0.0 while the interface has no
  address. Linux UDP socket creation retries `Kernel::activate_network`
  while the link is unconfigured. An interface attached after boot can
  start the network clock through either extension API.
  Poll and select over TCP streams follow `tcp_poll`, and a poll over
  sockets only sleeps on their wait queues.
- IPv4 loopback routes all of `127.0.0.0/8` locally. A wildcard listener
  accepts on the addressed alias. An unbound client uses `127.0.0.1` and
  a free ephemeral port. UDP copies a datagram into the receive queue.
  TCP runs the ordinary handshake, data, reset and FIN state machines
  through a bounded delivery loop. A read advertises newly available
  window space. The socket call wakes waiters on changed endpoints before
  it returns or sleeps, even when the CPU running the link poller is idle.
  Neither path needs NIC credit.
- UDP reserves the bound address and port within the socket family. A
  wildcard covers every address in that family even while connected.
  Distinct specific addresses can share a port. Delivery chooses the most
  specific matching local address and peer. Changes in local writability
  wake poll waiters even when the NIC has no transmit credit.
- UDP receive queues retain only tickets. Under the task lock, notification
  and pruning check the live process slot and PID before reading the thread
  registration. Exec resets the leader's wait under the same lock. Linux
  receive membership lookups and exec preflight take the network service
  gate, which also protects publication and retirement. If a Linux receive
  deadline and packet arrival race, the same ready ticket permits one retry
  for queued data.
- Linux blocking TCP connect waits for the retained endpoint's handshake
  to finish, even if another writer fills the send buffer. A nonzero
  `SO_SNDTIMEO` limits this wait. The deadline saturates at the maximum
  clock value. Expiry returns `EINPROGRESS` and leaves the attempt observable
  with poll or epoll and `SO_ERROR`. A caught signal
  interrupts the wait. Only untimed connects can restart with `SA_RESTART`.
- Linux TCP reads, including vector and message receives, wait for bytes,
  EOF or an error. `MSG_WAITALL` asks for the full length. `MSG_PEEK` leaves
  bytes queued and a peek stops at the receive window. Writes wait until
  all bytes are queued. `MSG_NOSIGNAL` suppresses SIGPIPE on EPIPE.
  `O_NONBLOCK` and `MSG_DONTWAIT` skip the wait. The vector limit is 64.
- A blocking Linux accept or accept4 waits for a child. Only the winner
  takes it. Other waiters retry with their original deadlines. The flags
  passed to accept4 apply to the child.
- `SO_RCVTIMEO` limits Linux TCP receives, accept and UDP recvfrom.
  `SO_SNDTIMEO` also limits TCP sends. Zero disables the deadline.
  With no progress, expiry gives EAGAIN and a caught signal gives EINTR.
  Only untimed calls can restart with `SA_RESTART`. A signal, timeout or
  stream error after progress returns the count. A reset leaves queued
  data readable before the pending error is reported once.
- TCP releases an implicit binding if listen or connect fails before
  allocating an endpoint. Explicit bindings survive. Shutdown validates the
  state and directions together. During a handshake it returns `ENOTCONN`
  and leaves both directions open.
- TCP `SHUT_RD` wakes readers and returns EOF on an empty queue. The owner
  can still read queued bytes and later arrivals. `SHUT_WR` sends FIN after
  queued output and leaves reads open. Last close with unread data queues
  a reset immediately. Otherwise the connection finishes sending, but new
  peer data triggers a reset. After the peer consumes the pending reset
  error, further writes fail with EPIPE.
- An orphan can wait 60 seconds in FIN-WAIT-2 from the later of last close
  and acknowledgment of its FIN. A full table can reuse an unpinned orphan
  in this state. Live half-closed connections keep their slots.
- TCP has 192 stream slots, 160 connection slots, 32 listeners and up to
  64 queued children per listener. An effective UID can hold 128 streams,
  128 connections and 16 listeners. The process descriptor limit remains
  64 including standard I/O, the listener and any other open files.
  Each connection takes 16 KiB per direction on demand. TCP advertises
  a 1460-byte MSS for IPv4 and 1440 for IPv6 on a 1500-byte MTU.
- `NetworkStack`/`SocketTable` (`net.hpp`) remain the loopback debug stack of
  the rescue shell and task manager.
- A datagram blocked by a full NIC ring waits in a four-frame FIFO.
  On a live configured link, UDP reports POLLOUT while the FIFO has room,
  even before the first NIC sample. A send updates that count after offering
  older frames first. A full FIFO refuses another frame with ENOBUFS.
  The poller publishes the space left after its last flush. Reopening a
  full FIFO wakes UDP poll waiters. The space is shared, so a competing
  sender can take it before a waiter resumes. TCP and interface control
  frames use only NIC credit. A queued send posts the
  network source. While the FIFO remains blocked, each ordinary link pass
  samples TX completions even without a post, then retries the FIFO. This
  recovers a missed completion interrupt without keeping the CPU awake.
  The driver must allow `network_poll_transmit` without an IRQ and report
  current credit after reaping at most the requested budget.
- Shutdown (`Kernel::shutdown_preflight_producers`): a configured link, an
  activated observer, the network clock and idle UDP sockets, open or closed,
  do not refuse a halt. COMMIT stops new link polls under the service gate; native
  retirement and the resource drain close the sockets, and the drained check
  refuses a UDP endpoint that outlived them. PREPARE admits a backlog on
  a configured link whose owner passes `shutdown_capability`, even if the
  hardware queue is full. It leaves the frames in place. The poller's own
  pass still refuses with EBUSY, TCP owners and retired links with EOPNOTSUPP.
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

Limits: no dual-stack (IPv4-mapped addresses are refused), no IPv6 flow
labels or scope selection (one interface), no fragmentation, no forwarding. TCP sends a sliding window
under NewReno congestion control, reassembles out-of-order segments and
probes zero windows; it has no window scaling, timestamps or SACK. Design notes and evidence:
[NET_CORE](../qualification/NET_CORE.md).
