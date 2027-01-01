# Shutdown after short TCP transfers

## What can outlive the last descriptor

The endpoint table in `include/ok/net/tcp_endpoints.hpp` records last
release independently of the state machine in `tcp_transport.hpp`.
Normal operation uses these deadlines, sampled by the network poller.

| State at or after last release | Normal lifetime |
| --- | --- |
| ESTABLISHED or CLOSE-WAIT with data, a blocked window or a FIN still to send | Last release requests write shutdown. Credit, persist or retransmission can delay the FIN. Unread data can instead leave a CLOSED slot with a reset pending. |
| FIN-WAIT-1, CLOSING or LAST-ACK | The FIN awaits acknowledgment. The retransmission timeout starts at 1 s, backs off to 60 s and allows eight retransmissions before timeout on the next expiry. Progress can restart the timer. |
| FIN-WAIT-2 | Up to 60 s from the later of last release and acknowledgment of the FIN, subject to the overall close deadline and earlier eviction under pressure. |
| TIME-WAIT | Ethernet retains the tuple for 240 s from entry, restarted by a valid duplicate FIN. Loopback can release it once the other end no longer needs the ACK. |

Closing slots outside TIME-WAIT have an overall 240 s deadline from
last release. TIME-WAIT has its own two-MSL deadline, so 240 s is not
an upper bound for the entire close. Prepared operations must finish
before the corresponding slot can be reclaimed.

SYN-SENT and SYN-RECEIVED do not linger on last release. Closing a
listener revokes it and aborts unaccepted children, including incomplete
handshakes. A prepared transmission or copied accept can still pin a
child. Accepted connections have independent owners. A deferred stream
close still owns its endpoint until the service drains it.

UDP close returns queued and cached buffers immediately. Multicast
membership changes can schedule two reports a second apart when the
link has credit. ARP and IPv6 neighbour discovery
keep copies of packets in fixed queues. Default resolution uses three
probes one second apart, with expiry one interval after the last probe.
A full control queue defers attempts. Reachability lasts 30 s by default,
then use of a stale entry starts a 5 s delay before unicast probes.
IPv6 advertisements can change the intervals. A resolved packet can
wait for device credit. IPv4 reassembly uses four fixed slots with a
30 s expiry from the first fragment, checked on insertion. None of
these queues or deadlines keeps an application socket alive.

## Power request

ObfuscationOS `apps/init/native_control.c` calls PREPARE before quiescing
services. On refusal PID 1 releases the account lock, returns an error and
keeps the graph running. The control client retries an explicit busy reply
after 10 ms within a one-second budget. An unsupported reply bypasses that
retry. For unsupported poweroff, `apps/sessiond/main.c` switches to halt,
which uses the same network preflight. After admission PID 1 gets 34 s
to stop services, reap children and close channels before COMMIT.

See the [network shutdown contract](../modules/network.md) for the
ownership checks and the order of producer retirement.

## Focused checks

Run the hosted power model with a fresh scratch output directory.

```sh
nice -n 10 python3 -B scripts/test_native_shutdown_runtime.py --power --output "$out"
```

The TCP modes use real endpoint transitions and a model peer. Each
connection must refuse PREPARE while owned. After release, PREPARE
must leave the slot intact, then committed shutdown must seal storage
with no live TCP allocations, clock advance or further submissions.
The listener and reset cases also test outstanding tickets.
The UDP neighbour case includes an incomplete IPv4 datagram.

For a guest check use the exported x86_64 debug SDK and the paired OS
`distro_image` with DHCP enabled. Boot a fresh copy of the Alpha 2
product disk under the desktop QEMU device configuration with the OS
`ServicesPeer` (seed `0x574F524B`), once per repetition with one and two
CPUs. Use this serial service manifest on the private disk.

```text
OK_SERVICE_MANIFEST 2
service netd simple /bin/netd - 0 0
service console simple /bin/oksh - 0 0
```

After DHCP applies, run the loop and request poweroff from the same shell.

```sh
/bin/sh -c 'i=0; while [ $i -lt 24 ]; do fetch -o /tmp/part http://192.0.2.100/payload.bin || exit 1; i=$((i+1)); done; service-ctl poweroff'
```

Run with normal replies and with the peer processing each guest FIN
but withholding its reply, including on retransmission. Check all 24
payload digests and distinct connections. Require a clean disk seal,
`OK_SHUTDOWN clean=1 action=poweroff`, QEMU exit zero and clean
`e2fsck -fn`. Check the shutdown SMP diagnostics on two CPUs.

## x86_64 debug results

The pre-change debug guest refused poweroff after 24 verified 49,152-byte
downloads with the FIN replies withheld on both one and two CPUs.
`OK_POWER_PREPARE` reported `only closing TCP connections remain at shutdown`
and PID 1 returned `code=unsupported`. This reproduces a refusal under
controlled packet loss. The two original package failures had no reason
line to identify their cause.

The rebuilt kernel and distribution image passed five normal and five
withheld-reply boots per CPU count. For each combination one boot used
49,152-byte files and four used 4,096-byte files. All 480 payload hashes
matched. All 20 completed boots powered off cleanly without a refusal.
The 534 debug check reports had zero assertion and violation counters
and a maximum lock depth of seven. Two other QEMU processes died with
SIGSEGV, one during a one-CPU baseline and one before HTTP on the rebuilt
two-CPU guest. Both cases were repeated on fresh copies. Ethernet frames
stayed on local pipes between QEMU and the scripted peer.

The hosted power model passed all 50 modes. Standalone kernel boots
passed with one and two CPUs. This check did not run the graphical package
workflow or test other architectures, a physical NIC or external networking.
