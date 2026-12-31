# liblinux block and network qualification

Experimental, disabled by default. Keep
qualification receipts in ObfuscationEvidence. The
[implementation contract](../modules/liblinux.md) lists every new SDK
layout. The headers in `include/liblinux/` are new files beside the module
interface, so the native module ABI does not change with them.

## Hosted gate

Run from the kernel root with a writable temporary directory.

```sh
nice -n 10 python3 -B scripts/test_liblinux.py
nice -n 10 python3 -B scripts/test_liblinux.py --sanitize
nice -n 10 python3 -B scripts/test_irq_wait_time.py
nice -n 10 python3 -B scripts/test_pci_config.py
```

The first runner builds independent x86_64 C ELFs and hosted copies
of the three fixtures with call and address hooks. The supervisor admits
the ELF files. The hosted copies use simulated DMA and interrupts.
Run sanitizers and the wider regression gates in CI.
It checks the hash pair, absent and signed policy, changed bytes, invalid
ELF fields and imports, the borders of each load of a driver image, sizes, features, ring pressure, index wrap,
concurrent transfer, stale generations, wild and duplicate frees, refused
memory, page-table entries, pre-DMA rollback, hung execution, corrupt
completions, interrupt/acknowledgement ordering, retirement and failure
classes. It also checks scratch disk preparation and verdict handling
without launching a VM, and tries the peer against a guest in miniature.

The network cases run twice with different target descriptions. The
Arm case changes the machine and manifest metadata on a captured test
image. Only the host-compiled C code runs. Cases cover feature refusal,
queue leases, forged descriptors, repeated or invalid completions, IRQ
coalescing and stale ACKs, carrier changes, a full TX and RX ring, the
last TX without an interrupt, an ARP request and reply through the kernel
Ethernet interface, 250 waits, stale generations, restart limits,
preemption outcomes, stop with outstanding transfers, reset refusal
and retained charges. The tests inspect private translation entries for
both architectures. They never load CR3 or TTBR0, execute the private
entry, preempt real code or route an interrupt through a controller.

The PCI cases run that fixture against a model of the `edu` device and play
a driver of their own for the rest: which configuration writes are refused,
hidden pages of an interrupt table, borders of a BAR, contiguous memory
below an address, the choice of vectors, a link that comes late, credit for
frames and the time a removal may take.

## Guest gate for the caller

Keep the normal ten-profile debug and release builds, boot tests and
architecture/mode-specific SDK checks. Exercise both option settings.
Start with one CPU on the QEMU PC and Arm virt boards. Use the same
configured SysToolchain path as the ordinary kernel builds.

```sh
xmake f -c -y -a x86_64 -m debug --liblinux=y
xmake -y -b okernel_image
xmake run okernel_image
```

Repeat with `-a aarch64`. Both runners add a dedicated modern Virtio
NIC with MAC 52:54:00:12:34:56. Its frames go over a local UDP port to
a peer inside the runner, [`domain_peer.py`](../../scripts/domain_peer.py). The PC uses
`virtio-net-pci` at `00:08.0` with its ROM disabled. Arm uses
`virtio-net-device` with `virtio-mmio.force-legacy=false` and GICv2.
Both also get `edu,dma_mask=0xffffffff` at `00:07.0` for the PCI fixture.
Do not attach another driver to this NIC.

Add `--liblinux_driver=FILE` to run a virtio driver image from the
[liblinux repository](https://github.com/ObfuscationProject/liblinux)
after the two trials. The expected markers are the same. A package
(`.okdrv`) works too, and may be for a PCI card.

The x86_64 runner also selects a dedicated modern, read-only `virtio-blk-pci` at
`00:06.0`, removes the default NIC and seeds sector zero of its temporary
scratch disk with byte `(offset ^ 0xa5) & 255`. Never substitute a root
disk. A manual guest must provide that same setup, BAR4 layout and an
exclusive INTx route. Expect these block markers first on x86_64.

```text
OK_LIBLINUX admission=checked
OK_LIBLINUX spin=retired
OK_LIBLINUX guard=retired
OK_LIBLINUX dma_timeout=reset
OK_LIBLINUX block=pass reads=2 irq=2 timer=1 stop=clean charged=0
```

On **both** targets the PCI fixture runs next. It provokes three failures.
The last line of its text counts the interrupts over the line, the
transfers and whether a message interrupt arrived.

```text
OK_LIBLINUX pci=00:07.0 id=1234:11e8 dma=unprotected
OK_LIBLINUX pci_end=timeout calls=...
OK_LIBLINUX pci_spin=retired
OK_LIBLINUX pci_end=fault calls=...
OK_LIBLINUX pci_guard=retired
OK_LIBLINUX pci_end=fault calls=... text="failed: stopped during a transfer"
OK_LIBLINUX pci_dma=retired
OK_LIBLINUX pci_end=stopped calls=... text="line=2 transfers=3 messages=1"
OK_LIBLINUX pci=pass charged=0
```

After it, expect these network markers before ordinary test
success. The first three values in the live marker mean at least one
observed TX completion, device event and timed wake. The last means that
the kernel answered 128 IPv6 echo requests. The peer sends them once it
has seen the guest's address detection, with payloads from 0 to 1452
bytes, and compares every reply with its request. The runner adds its
own line and fails below 64 distinct replies or on any wrong one. The two
`net_end` lines belong to the provoked failures. Any further one fails the
run, because the driver after them must stay up. `net=attached` appears in every build, when the domain
has taken over the Ethernet link. A kernel without this line uses another
driver, or none.

```text
OK_LIBLINUX net_end=timeout calls=...
OK_LIBLINUX net_spin=retired
OK_LIBLINUX net_end=fault calls=...
OK_LIBLINUX net_guard=retired
OK_LIBLINUX net=attached
OK_LIBLINUX net=live tx=1 irq=1 timer=1 echoes=128
OK_TEST_PASS ...
OK_LIBLINUX_PEER echoes=... wrong=0
```

A package for a PCI card takes no part in the provoked failures. The runner
reads the package, plugs in the first card it names that QEMU has at slot 8
and expects these lines instead of the last group:

```text
OK_LIBLINUX pci=00:08.0 id=8086:10d3 dma=unprotected
OK_LIBLINUX net=attached
OK_LIBLINUX net=live tx=1 irq=1 timer=1 echoes=128
```

## PC block checks

1. Confirm the first generation completed its handshake and an interruptible
   spin lost the CPU within two PIT periods. The second switches the stack
   to the guard after a native global translation was primed there. Require
   the exact non-present write fault at the guard and a trusted return.
2. The third spins after submission. Confirm interrupt masking, reset
   completion, bus mastering off and no reuse before retirement. This
   exercises loss after a kick. A fast disk may already have completed
   that transfer. Exercise an outstanding transfer separately with
   device completion delayed. Do not treat a timeout alone as a DMA fence.
3. The fourth checks a timer, two descriptor chains, used lengths and all
   sector bytes. The C driver checks an integer and an XMM register across
   control calls. Trace PIT and real INTx delivery, including arrival
   before wait and the masked interval until matching acknowledgement.
   Suppress device interrupts as a negative control. The success marker
   must disappear and normal boot must remain usable after reset.
4. Boot without the disk, with a shared line and with a deliberately
   different sector pattern. Require refusal or worker failure followed
   by native progress. The opt-in positive runner must reject each
   negative case. Check console input, native disk I/O, loopback and
   shutdown in the paired OS after recovery. Confirm the desktop is a
   live user process. Those checks show progress **after** retirement.

## Network and shutdown checks on both boards

1. Trace the worker on CPU 0 after AP bring-up. Confirm private-root
   entry, a watchdog preemption twice during the first spin, then the
   exact write fault below the stack in the second generation. Each
   failure must leave no IRQ binding, device mastering or live mapping
   before any fresh admission. Check the register continuation across
   a parked wait, IPIs and unrelated device interrupts.
2. Confirm DAD traffic through the normal Ethernet pass. Capture a
   device interrupt and its acknowledged event. Suppress NIC interrupts
   and require the live marker to disappear even if timer polling reaps
   TX. Remove the NIC or change the device profile and verify refusal
   with continued native progress.
3. In the paired OS, leave this NIC to the domain. Configure IPv4 in
   userland and exchange ARP, UDP and TCP with a peer. Check frame bytes,
   MAC, carrier, packet counts, back pressure and recovery of the final
   TX under peer silence. Keep a loopback connection, console input and
   storage I/O active while dropping and restoring carrier.
4. Inject a fault during traffic with outstanding RX and TX. Observe
   `OK_LIBLINUX net=restart`, an ordered reset fence, new leases and
   unchanged MAC. Reject old completions and tokens. Exhaust the remaining
   restart budget. Check native progress with no external credit.
   Test an unacknowledged reset in a disposable guest and require fail-stop.
5. On a healthy boot, request each supported shutdown action. Confirm
   `OK_LIBLINUX net=stopped charged=0` before IRQ and scheduler closure,
   no post-stop callbacks, and accurate loss accounting under pressure.
   A standalone debug exit cannot qualify OS shutdown.

## Matrix and SDK

On i386, arm32, rv64, rv32, loongarch64, mips, mips64 and ppc require
`OK_LIBLINUX refused=unsupported-architecture` followed by normal boot.
Without the option require no marker and compare each kernel image to
the corresponding unchanged baseline. Keep native IRQ, AP and hotplug
gates. Export every architecture/mode SDK and verify the MIT notice and
header hashes, matching OS linkage and startup and rejection of wrong
architecture, mode or ABI. Keep OS source separate.

Signed packages, a real external Linux driver, alternate NIC failover
and hardware confinement remain separate qualification work.
