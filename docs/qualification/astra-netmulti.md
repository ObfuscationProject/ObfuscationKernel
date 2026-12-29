# Astra network configuration and TCP review

The [network guide](../modules/network.md) describes the supported operations
and bounds. These checks run on the host with constructed packets, request
bytes and simulated time.

| Hosted test | Scope |
| --- | --- |
| net_interface_config | ARP replies, UDP demultiplexing and IP_PKTINFO on three addresses, same-port TCP listeners, next-hop source selection, expiry, promotion, pending packet ownership and the address limit. A TCP connection retains its sequence through a missing address and a simulated interval without submission. |
| linux_interface_ioctl | All ten target layouts for alias creation, lookup and removal, SIOCGIFCONF sizing, short buffers and complete records. |
| linux_route_change | All ten target layouts for labelled secondary dumps, duplicate and delete handling, strict header checks, capped errors, extended text and overlapping scratch input. Includes existing batching and notification checks. |
| linux_route_program | Synthetic BusyBox and iproute2 request sequences on i386, x86_64 and MIPS layouts. Covers option readback, membership masks, IPv4 and IPv6 rule dumps, successful and unreachable host lookups, privileged neighbour changes and dumps. |
| tcp_transport | Handshake, simultaneous open and close, keepalive, timer backoff, zero windows, reset sequence checks and TIME_WAIT. |
| tcp_window | Successive SACK recoveries, head retransmit deadline, rejected and accepted IPv4 MTU fallback, existing ICMP, persist and route retry cases. |
| tcp_endpoints | Tuple reservations through close, TIME_WAIT expiry and reuse with a new generation. |

The shared Ethernet executor now withholds transmit credit on carrier loss.
The packet test models the missing submissions. Driver events, wakeups,
real elapsed times and traffic after reconnection still need integration
coverage. Check the wire with filtered ICMP in both families, including
IPv6 fallback and a path that merely experiences congestion. Exercise
actual iproute2, BusyBox, shared descriptors and multicast notifications
in a guest. Check the NIC's carrier signal, TX completion accounting and
neighbour refresh on hardware.

Module ABI remains 108 in this worktree. Review the embedded IPv4 address
array in EthernetInterface, the RouteDump option fields in open descriptions
and the TCP transmit plan with the other exported changes at merge. Apply
one ABI bump there, rebuild each SDK and validate standalone boot and paired
ObfuscationOS consumption across all ten profiles.
