# liblinux first kernel slice

Experimental, disabled by default. No merge before alpha 2. Keep
qualification receipts in ObfuscationEvidence. The
[implementation contract](../modules/liblinux.md) lists every new SDK
layout. Keep the native module ABI at 105 on this branch and coordinate
the single planned bump to 106 and matching OS consumer at integration.

## Hosted gate

Run from the kernel root with a writable temporary directory.

```sh
nice -n 10 python3 -B scripts/test_liblinux.py
nice -n 10 python3 -B scripts/test_liblinux.py --sanitize
nice -n 10 python3 -B scripts/test_irq_wait_time.py
nice -n 10 python3 -B scripts/test_pci_config.py
```

The first runner builds a separate C ELF and a hosted copy of the same
source with call and address hooks. The supervisor admits the real file
and the hosted copy runs against model registers and simulated DMA.
It checks the hash pair, absent and signed policy, changed bytes, invalid
ELF fields and imports, sizes, features, ring pressure, index wrap,
concurrent transfer, stale generations, wild and duplicate frees, refused
memory, page-table entries, pre-DMA rollback, hung execution, corrupt
completions, interrupt/acknowledgement ordering, retirement and failure
classes. It also checks scratch disk preparation and verdict handling
without launching a VM. A model clock cannot preempt code. The mapping
test uses a mock flush and never loads CR3.

## Guest gate for the caller

Keep the normal ten-profile debug and release builds, boot tests and
architecture/mode-specific SDK checks. Exercise both option settings.
On x86_64 start with a single CPU and the QEMU PC board. Use the same
configured SysToolchain path as the ordinary kernel builds.

```sh
xmake f -c -y -a x86_64 -m debug --liblinux=y
xmake -y -b okernel_image
xmake run okernel_image
```

The runner selects a dedicated modern, read-only `virtio-blk-pci` at
`00:06.0`, removes the default NIC and seeds sector zero of its temporary
scratch disk with byte `(offset ^ 0xa5) & 255`. Never substitute a root
disk. A manual guest must provide that same setup, BAR4 layout and an
exclusive INTx route. Expect these markers in order and then the ordinary
debug boot success, including the existing test-point checks.

```text
OK_LIBLINUX admission=checked
OK_LIBLINUX spin=retired
OK_LIBLINUX guard=retired
OK_LIBLINUX dma_timeout=reset
OK_LIBLINUX block=pass reads=2 irq=2 timer=1 stop=clean charged=0
OK_TEST_PASS ...
```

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
5. On i386, aarch64, arm32, rv64, rv32, loongarch64, mips, mips64 and ppc
   require `OK_LIBLINUX refused=unsupported-architecture` followed by
   normal boot. Without the option require no domain marker. Retain AP
   startup and native IRQ tests across the matrix. No claim of SMP
   domain execution follows from a successful SMP boot.
6. Export each SDK and verify its header hashes including the MIT notice,
   matching OS linkage and startup, and rejection of wrong architecture,
   mode, compiler ABI, UAPI or module ABI. Keep the OS source separate.

Persistent concurrent service, native Ethernet fallback, signed package
loading, Linux driver execution and hardware DMA confinement require
separate gates. This slice installs no external package or product policy.
