# Halt after a UDP socket

Slice of `fix/halt-after-udp`. Reported by the OS packages-installer work
(OS `feat/packages-installer`, `docs/qualification/PACKAGES.md`, round 2):
on ppc and loongarch64, once libuuid in the guest `mke2fs` had looked up a MAC
address over a UDP socket, `service-ctl halt` was refused with EOPNOTSUPP.

The refusal of a queued datagram below describes the original slice.
The current [network shutdown contract](../modules/network.md) admits a
qualified backlog at PREPARE and bounds the drain at COMMIT. The current
`udp-inflight` model checks recovery after a missed completion interrupt.

## Cause

`Kernel::shutdown_preflight_producers` (src/core/kernel.cpp:2124 at 92d4885)
refused PREPARE as unsupported ("active network producers are not
shutdown-qualified") when `native_udp_.configured()`,
`native_udp_executor_.activated()` or `native_tcp_clock_generation_` held. The
first Linux or native UDP `socket()` configures the link from the extension's
`network_link`, the first poller pass activates the shared-link observer, and
none of the three returns to zero. A closed socket therefore refused every
later halt of the boot. init's PREPARE precedes its own service quiescence, so
the refusal came before the OS's checks; the power syscall maps unsupported to
EOPNOTSUPP.

The kernel path is the same on every profile. Which profiles reach it depends
on whether `socket()` finds a link, that is on QEMU's default NIC per board and
on the OS virtio-net transport: loongarch64 `virt` and `ppce500` default to
virtio-net-pci, which the OS PCI transport binds; i386/x86_64 `pc` default to
e1000 and `malta` to pcnet, which no driver binds; Arm `virt` defaults to
virtio-net-pci while the OS uses virtio-mmio there; RISC-V `virt` has no
default NIC. Without a link `socket()` fails, nothing is configured, and the
halt succeeds. With a modern virtio-net added, all ten profiles refused.

## Change

The preflight now refuses only kernel network work in flight: the poller's own
pass and datagrams the NIC has not taken from the transmit backlog (busy), TCP
streams, waits and endpoints and a retired link (unsupported). It reads the
services under the network service gate and the backlog under `net_stack`. A
configured link, an activated observer, the network clock and idle UDP
sockets, open or closed, no longer refuse: closing admission stops the poller,
native retirement and the resource drain close the sockets, and
`shutdown_verify_producers_stopped` refuses a UDP endpoint that outlived the
drain. The extension still answers for its NIC: the OS `SystemGuiRuntime`
refuses a started link in its own `shutdown_preflight`, so a halt after a UDP
socket also needs the OS to stop the NIC in `shutdown_stop_producers` (an OS
change; the evidence receipt holds the prototype used to test the kernel).

No exported header changed; module ABI stays 88.

## Tests

- `tests/host/native_power_dispatch_tests.cpp` (`scripts/test_native_power_dispatch.py`,
  which runs `test_native_shutdown_runtime.py --power` in the hosted suite; the
  shared mode of that runner stays quarantined): new modes over the whole
  power dispatch and coordinator with a model extension.
  - `udp-closed`: a native UDP `socket()` configures the link, `close`, a poller
    pass; PREPARE is admitted and the halt seals storage once. At 92d4885 the
    producer check refused it (EOPNOTSUPP).
  - `udp-open`: an idle socket of the original init at PREPARE; retirement and
    the drain close it before the seal.
  - `udp-inflight`: the producer check during the poller's own pass is busy; a
    frame left in the transmit backlog refuses PREPARE with EBUSY until the
    next pass hands it to the NIC.
  - `tcp-owner`: an open TCP stream refuses (EOPNOTSUPP); once closed only the
    network clock remains and the halt proceeds.
  - `link-retired`: a NIC failure retires the link; PREPARE stays refused.
- Guest (scope=hardware, QEMU 10.2 TCG, one vCPU): the kernel's own QEMU
  harness has no NIC driver or distribution extension, so the guest check runs
  on the OS recovery image built against this branch's SDK, in the
  ObfuscationEvidence receipt `fix/halt-after-udp`. It boots the image, runs
  the guest `mke2fs` without `-U` and then `service-ctl halt`, per profile
  with the board's default NIC, with a modern virtio-net and with an unused
  virtio-net. All 60 `mke2fs` runs made one network system call.

| Kernel SDK | OS | default NIC | virtio-net | virtio-net, no socket |
| --- | --- | --- | --- | --- |
| 92d4885 | NIC-stop prototype | refused on loongarch64, ppc; 8 clean | 10 refused | 10 clean |
| this branch | NIC-stop prototype | 10 clean | 10 clean | 10 clean |
| this branch | c750c4c as is | refused on loongarch64, ppc; 8 clean | 10 refused | not run |

Refused is EOPNOTSUPP (`OK_INIT_CONTROL 1 ERROR code=unsupported`); a clean
run ends with `OK_RECOVERY_SHUTDOWN target=raw state=flushed` and
`OK_SHUTDOWN clean=1 action=halt`. The prototype only lets the OS admit a
started link and reset it at producer retirement, so the first two rows
isolate the kernel check; the third row is the OS's own refusal, which stays
until the OS change lands. The OS packages (6 boots) and installer (3 boots,
guest format) gates pass on all ten profiles against this branch's SDK.
