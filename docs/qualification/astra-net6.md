# Astra 4 network qualification

## Initial gaps

1. The interface already runs DAD, solicits routers and ages on-link and
   default routes. It has three address slots including link-local, parses
   four prefix options and has no RIO, RDNSS or temporary address handling.
   Renewal does not restore a deprecated address. Check the neighbour router
   flag, path MTU handling outside TCP and delivery of learned data to Linux.
   Address decoding and endpoint reservations assume v6-only sockets.
2. The wire parser rejects fragments. UDP builds one 1500-byte packet,
   has no per-path limit or DF policy and cannot emit a fragment train.
   ARP counts conflicts after assignment, with no lease probing.
3. Ethernet has multicast output mappings but admission covers only ND
   groups and broadcasts. No host reports, queries, socket memberships,
   source filters or multicast loopback. UDP chooses one reuse-port winner
   and stores reuse-address without sharing the port.
4. Linux has IPv4 packet info, timeout codecs and a stored device binding.
   Missing pieces include IPv6 controls, hop metadata, device enforcement
   and queued errors. UDP currently remembers a single connected refusal.

## Scope

Use constructed packet and target-layout models. Leave all ten builds,
standalone boot, paired SDK consumption and guest traffic to the caller.
The scripted peer referenced by NET_CORE lives in ObfuscationOS.

## Changes and integration points

The [network guide](../modules/network.md) gives the current limits and
socket contract. The four changes follow the order of the initial gaps.

1. The interface learns several SLAAC addresses, default and specific
   routes, and recursive servers. The Linux route socket exposes usable
   address lifetimes, IPv6 routes and an on-demand RDNSS snapshot.
   Temporary addresses require the platform to install a nonblocking
   random IID provider in `InterfaceConfig`. DAD also covers temporary
   addresses. A lost router triggers fresh solicitation after failed
   probes. Linux TCP and UDP support clearing IPV6_V6ONLY before binding,
   with mapped names and cross-family wildcard reservations.
2. The interface reassembles IPv4 before transport checks. UDP can
   fragment IPv4 on output and learn a path limit from either family.
   The DHCP client selects when to start probing a candidate, so a
   static SIOCSIFADDR does not introduce an asynchronous wait.
3. IGMPv3 and MLDv2 reports, membership filters, local multicast loopback
   and per-member receive queues support shared mDNS sockets. Query
   responses send the group state immediately. There is no compatibility
   mode for earlier queriers or multicast routing.
4. UDP control records, error queues and IP options use the target
   layout. Device binding also applies to TCP. Existing legacy and
   time64 receive timeout codecs remain in use. The native UAPI has
   no new setsockopt call.

### Work per packet

These are code-path bounds. No wall-time or throughput data was collected.

| Path | Added work |
| --- | --- |
| IP ingress | IPv4 fragment mask and group checks. Group MAC validation only on group frames. IPv6 address lookups run to the last occupied slot, at most 13. Lifetime processing runs when the clock advances. |
| TCP | Existing established tuple lookup and data checksum. Listener matching checks device and dual-stack flags during setup. No new established-flow lock, allocation or data copy. |
| Unicast UDP receive | Multicast test, device and family checks per port-indexed candidate, hop byte and size checks at enqueue. No membership or reassembly scan. Shared bindings may require checking all 16 candidates. |
| UDP send | Device, family, multicast and MTU mode checks. One cached destination comparison for a live applicable limit. Remember the latest unconnected tuple. Clearing DF adds a 20-byte header checksum. |
| IPv4 fragments | At most four key comparisons, one bit per eight payload bytes and one copy into reassembly. On completion, rebuild the header and dispatch once. Transmit at most three pieces. |
| Multicast | Admission and socket selection each scan at most 16 groups. Selection also checks at most 32 filters and makes at most 16 queue copies. The report timer uses a cached next deadline. |
| ICMP errors | Up to 16 UDP sockets examined. At most 64 payload bytes retained per error. Four errors per socket, oldest replaced first. |

The service gate and /proc/net paths are unchanged. Reassembly uses four
4104-byte payload slots with fixed 30-second deadlines and earliest-expiry
replacement. Two oversized UDP receive buffers share the usual queue
quotas. Each family has 16 neighbours and four packets waiting for
resolution. Eviction protects permanent, incomplete and holding entries.
A full membership table reclaims empty groups before refusing a join.
Hosted x86-64 sizes were 44,936 bytes for EthernetInterface and 126,184
bytes for the default NativeUdpService. Check BSS and stack headroom in
the actual images, including the small UDP pool configuration.

## Exported header changes

Module ABI stays at 107 in this worktree. Rebuild the matching SDK and
consumers together. Layout and source interface changes to review at merge
include the following.

- `InterfaceConfig` gains the temporary IID callback. `Ipv6AddressSnapshot`
  gains the temporary flag. `wire::NdMessage` gains preference, routes,
  recursive servers and counts. New record types include
  `wire::RouteInformation`, `wire::RecursiveServer` and `AdvertisedServer`.
- `EthernetInterface` embeds more address and DNS state, lease probes,
  `Ipv4Fragments` and `Multicast`. New enums include `LeaseState` and
  `Membership`. `wire::ipv4` takes an optional partial-packet flag.
- `NativeUdpOptions`, `NativeUdpDatagram`, the private UDP socket and
  datagram slots and `NativeUdpService` change. New `UdpError` records
  hold quotes. The service extends ICMP delivery and transfer send
  arguments, and overloads `Transfer::send_buffer` for large sends.
- `TcpSocketOptions`, `TcpStreamSnapshot`, stream storage and the TCP
  endpoint table's listener slots change. Endpoint overlap, listener
  creation and bind reservation take additional policy arguments.
  The containing kernel object and embedded service sizes can change.
- Linux `RouteReply<P>` storage increases. `InterfaceIoctl::probe_lease`
  is a separate private request preserving the old numbers. New target
  codecs are `UdpIpOptions<P>` and `UdpControl<P>`. Existing sockaddr
  and timeout record layouts are unchanged.

## Files

- Wire and interface code in `include/ok/net/` covers `address.hpp`,
  `wire.hpp`, `ip.hpp`, `icmp.hpp`, `interface.hpp`, `neighbour.hpp`,
  `fragments.hpp` and `multicast.hpp`.
- Transport changes in the same directory cover `native_udp.hpp`,
  `native_tcp_ethernet.hpp`, `native_tcp_stream.hpp`, `tcp_accept_copied.hpp`,
  `tcp_endpoints.hpp` and `tcp_transport.hpp`, plus `src/net/native_udp.cpp`.
- Linux adapters in `include/ok/abi/` cover `linux_interface_ioctl.hpp`,
  `linux_udp_control.hpp` and `linux_udp_options.hpp`. The user-facing
  handlers are `include/ok/user/linux_interface_ioctl.hpp` and
  `include/ok/user/linux_route_dump.hpp`.
- The `src/user/` changes are in `linux_udp_operation_body.hpp`,
  `linux_udp_receive_authority.hpp`, `linux_udp_receive_order.hpp`
  and `runtime/private.hpp`.
- The three new `tests/host/net6*_tests.cpp` models are registered in
  `scripts/test_net_core.py`. Existing test changes are in
  `linux_interface_ioctl_tests.cpp`, `linux_udp_receive_order_tests.cpp`
  and `net_udp_tests.cpp` under `tests/host/`. The peer extension is
  `tools/net6_peer.py`.
- The documentation changes are this note, `docs/modules/network.md`
  and `docs/qualification/NET_CORE.md`.

## Hosted checks

Focused x86-64 C++23 builds used warnings as errors. Target record models
exercise i386, x86_64, aarch64, arm32, rv64, rv32, loongarch64, mips,
mips64 and ppc from the host. All of the following models passed.

| Model | Checks | Coverage |
| --- | ---: | --- |
| net6_tests | 517 | Constructed advertisements, deprecation and renewal, temporary addresses, dumps, fragments, conflict probes, mapped sockets, reports, fan-out and ten-profile control records |
| net6_control_tests | 72 | Truncated and inconsistent ICMP quotes, zero IPv4 MTU, IPv6 packet too big, queries and router failure |
| net6_pressure_tests | 89 | Assembly eviction and timeout, filter limits, send admission and error FIFO replacement |
| net_interface_tests | 446 | Link state and packet delivery |
| net_neighbour_route_tests | 120 | Neighbour and routing models |
| net_ip_tests | 1797 | IP and ICMP codecs |
| net_interface_config_tests | 128 | Runtime configuration |
| net_udp_tests | 576 | Datagram service and multicast transmission |
| linux_udp_receive_order_tests | 91960 | Copy order and error queue publication across target layouts |
| linux_socket_option_tests | 717 | Option constants and timeout layouts |
| linux_interface_ioctl_tests | 1188 | Interface requests and lease probing |

The first UDP run still expected multicast rejection. Its regression
check now decodes the emitted frame. The first ioctl run caught premature
MIPS errno translation. The bootstrap continues to own ioctl translation.
Both corrected cases passed on retry. Later pressure coverage checks the
restored large-send rejection before payload copy. The earlier passing
models were not repeated after that change.

The standalone peer construction self-test passed. Syntax checks covered
the network runtime unit, Linux UDP operation body model, net-core
compile unit and shared-link runtime model. These runs do not exercise
target code, real syscalls, scheduler waits, NIC interrupts, DMA or a
resolver. No full suite, sanitizer or QEMU run was made here.

## Caller checks

Build and boot all ten freestanding profiles, export each matching SDK
and build the paired ObfuscationOS worktree against it. Check standalone
boot and the normal TCP and UDP guest probes before enabling the extra
traffic. Keep machine receipts in ObfuscationEvidence.

The existing `tools/net_probe_peer.py` is in ObfuscationOS. The extension
in this tree is [tools/net6_peer.py](../../tools/net6_peer.py). Import
`Peer` from it, create one instance per link with the peer MAC as bytes
and gateway and link-local router as strings. Before ordinary Ethernet
dispatch, pass the received frame to `peer.reply(frame)`. Fall through
on `None`. Otherwise send the returned Ethernet frames in order. Keep
the original ARP, NA, ping and TCP handling. Use the routed guest image
and a multicast-capable receive filter.

1. Router solicitation elicits a malformed advertisement followed by
   three /64s, a preferred route and RDNSS. Check DAD on wire, the
   RTM_GETADDR and RTM_GETROUTE results, then a type 68 dump with flags
   0x301. Confirm the OS resolver installs the server and removes it
   after `peer.advertisement(lifetime=0)`. Check preference changes,
   failed router probes, competing DAD and temporary IID rotation.
2. Verify a dual-stack TCP listener, UDP request and response, mapped
   names, wildcard conflicts and an explicit v6-only control case.
3. Send IPv4 UDP to gateway port 46501 for reversed fragments. Send
   about 1350 payload bytes to UDP port 46502 on the gateway and router
   for MTU reports of 576 and 1280. Inspect POLLERR, MSG_ERRQUEUE, the
   connected MTU, DF behaviour and reduced TCP segment size with an
   independent TCP ICMP fixture. Verify outbound fragment IDs, payload
   checksums and loss or delay under NIC credit pressure.
4. With the DHCP image, pass `conflict="10.0.2.15"` or the offered
   address to Peer. Request ioctl 0x89f0 on eth0 before assignment.
   Check EAGAIN, EADDRINUSE and DHCPDECLINE. Repeat with conflict
   disabled and check success followed by SIOCSIFADDR.
5. Join 224.0.0.251 and ff02::fb on shared port 5353. Reports trigger
   mDNS questions with hop count 255. Inspect both readers, source
   exclusion, LOOP off, last close and the peer's reports set. Check
   packet info and hop controls, short control buffers, eth0 versus lo,
   receive timeouts and target errno values on both byte orders.
6. Compare TCP and UDP unicast throughput and latency against the base
   images under the same NIC load. Check link down, reactivation, queue
   pressure and shutdown while fragments and reports are pending.
