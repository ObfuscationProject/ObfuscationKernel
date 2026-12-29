# Astra 5 manual IPv6 configuration

This slice covers the kernel and hosted models. The
[network guide](../modules/network.md#ipv6-configuration-and-reachability)
and [procfs table](../modules/procfs.md) describe current behavior.
Settings activation and persistent profiles belong to ObfuscationOS.

## Scope and guest checks

| Path | Previous gap and change | Hosted test | Check in guests |
| --- | --- | --- | --- |
| Interface ioctls | The socket family was lost before decoding. AF_INET6 now selects in6_ifreq and in6_rtmsg for add and delete. | linux_interface_ioctl_tests, ten profiles | Use AF_INET6 TCP and UDP descriptors, ifconfig and BusyBox. Check the index, prefix, route metric and results on ILP32, MIPS and PPC. |
| NETLINK_ROUTE | A send queued only a dump. Direct sendto and recvfrom now carry address and route mutations and NLMSG_ERROR replies for both families. | linux_route_change_tests, ten profiles | Compare request sequences, errno, ACK headers, datagram truncation and dump results. Check which socket operations each ip build uses. |
| Route socket names | Anonymous sockets now bind unique ports, return local and peer addresses and accept a kernel connect. | linux_route_change_tests and linux_program_calls | Exercise explicit collisions, duplicate descriptors and reuse after final close. |
| Route socket transport | The single deferred reply became a queue of snapshots with message and batch I/O, readiness and buffer and timeout options. | linux_route_change_tests and linux_program_calls | Check size probes, short copies, wakeups under concurrent close and timeout expiry. Run glibc getifaddrs and getaddrinfo with AI_ADDRCONFIG. |
| Group delivery | Bound sockets can subscribe to link changes and IPv4 and IPv6 address and route changes. A slow listener reports ENOBUFS. | linux_route_change_tests and linux_program_calls | Watch two sockets during DAD, advertisements and link cycling. Fill one queue, read its error and resynchronize with a dump. |
| Interface state | Advertisements could refresh matching entries. Manual routes and prefixes now have distinct owners. Manual addresses use the DAD and lifetime timers. | net6_tests, net6_control_tests, net6_pressure_tests, net_interface_tests, net_interface_config_tests, net_neighbour_route_tests | Watch probes and conflicts on the wire. Try /64 and /128, a shared prefix, competing defaults, expiry, link cycling and address removal under live TCP and UDP traffic. |
| Runtime controls | No writable IPv6 controls existed. The eth0 files change IPv6, RA acceptance and privacy policy under the network service gate. | procfs_tests and net6_tests | Toggle each file, including with no entropy provider. Check solicitation, source preference and DAD on re-enable. |
| Rights and input | The IPv4 rule now covers new writes. Checked layouts, a single batch copy and preflight validation precede mutation. | ioctl, route and procfs models above | Drop privileges after opening a descriptor. Try inaccessible memory at a page boundary, malformed late attributes and full tables. Verify both error numbers and unchanged state. |

Use an explicit dump to resynchronize after a listener overflow. An accepted address
may still be tentative. Wait for DAD completion and inspect DADFAILED
before reporting success. A manual default with metric 100 outranks
advertised defaults. Deleting the address leaves open endpoints allocated.
Check the OS caller's handling of later I/O failures.

## Route command replays

`linux_route_program_tests` uses x86_64, i386 and big-endian MIPS guest
bytes. BusyBox 1.37.0 sequences follow the local networking/libiproute
sources. The iproute2 cases use protocol knowledge, with no local
iproute2 source archive available. All rows cover plain and IPv6 requests.

| Command | Hosted behavior | Guest check |
| --- | --- | --- |
| ip addr, ip link | Link then address dumps or just links | Compare eth0 and lo, MTU and tentative flags |
| ip addr add/del | IFA_LOCAL, matching IFA_ADDRESS on add, prefix and index | Use an unused IPv4 slot and wait for IPv6 DAD |
| ip link set dev eth0 up/down | BusyBox flag ioctls, iproute2 lookup and RTM_NEWLINK | Verify actual link and traffic before and after the cycle |
| ip route, ip route add/del/replace | Main table, default gateway, metric and output interface | Confirm the replacement changes the next hop on the wire |
| ip neigh | Two-vector BusyBox query and full neighbour dump | Populate both caches, verify MAC, family and reachability |

These replays cover the listed forms. Interface creation and renaming,
neighbour edits, multipath, other routing tables and legacy socketcall
routing are outside this adapter. Check actual tool builds and libc syscall
choices in guests.

## Exported interfaces

The module ABI number stays at 108 in this worktree. Rebuild each
architecture and mode with its matching SDK and paired OS consumer at
integration. Check standalone boot before qualifying guest behavior.

- `abi::linux_user::InterfaceIoctl` gains `delete_address`. The request
  array, count and following probe ordinal change. `InterfaceIoctlLayout`
  adds IPv6 fields. The ioctl adapter takes a socket family selector.
- `net::Ipv6AddressSnapshot` gains DAD and prefix flags.
  `EthernetInterface` and its address slots gain manual ownership,
  lifetime, control and entropy state. `ManualAddressOptions` is new.
- `net::RouteOrigin` gains `manual_prefix`. `Route` gains protocol and
  link retention fields, changing embedded route tables. `RouteChange`
  is new. Address and route methods gain optional arguments.
- `sched::RouteDump` gains page ownership, queue links, port, membership, buffer sizes, timeout and readiness. This
  affects `OpenFileDescription`, description storage and the containing
  scheduler and kernel. `linux_bootstrap::RouteReply` grows for dual-family
  dumps and gains a streaming output. `sched::PollSource` gains socket
  and readiness bits. `RouteChangeRequest`, `RouteQueue`, `RouteVectors`
  and `RouteDump::Packet` are new. `DescriptionStore` gains a
  `RouteMonitor` with a listener count and two fixed images. The
  timeout codec is now shared through `ok/user/tcp_timeout.hpp`.
- `fs::ProcSource` gains an IPv6 configuration callback.
  `ProcFileSystem::Kind` adds seven entries before `overcommit`, shifting
  later ordinals and increasing the embedded control array.
