# GPU plan: DRM uAPI, virtio-gpu 3D and Intel Xe

Status: design and feasibility, 2026-12-18. All seven decisions were taken
the same day; 马良 is deferred (decision 7). Stage K1 is being implemented on
`feat/gpu-k1`.
This plan covers the kernel side. The userland side (the Mesa port, EGL,
Vulkan, the stage gates and the ten-profile story) is in ObfuscationOS
`docs/plans/GRAPHICS.md`. The project's own graphics API, 马良, exists only as
a design in ObfuscationOS `docs/design/MALIANG.md` for now (decision 7).

Base: kernel main `92d4885` (module ABI 88, public UAPI 0.17.0). Module ABI
89–93 are claimed by open branches, so stage K1 takes ABI 94 at merge and
every later graphics stage lands above it.

None of this is legal advice. The licensing facts below come from a scripted
scan of file headers. The project owner decides.

## Decisions

The owner decided all seven items on 2026-12-18: items 1–5 first, and
items 6 and 7 later the same day.

1. **Linux driver route: decided.** Port Linux's own DRM drivers through a
   Linux kernel-API compatibility layer, LinuxKPI style
   ([Route](#route-port-the-linux-drivers-through-a-compatibility-layer)):
   virtio-gpu first, then Intel xe. Sub-decisions:
   - **a.** Import only files whose header says MIT, permissive
     (X11/HPND-style) or dual "GPL-2.0 OR MIT". The default stands.
   - **b.** The 14 files under **GPL-2.0-or-later**, about 3,700 lines, are
     not imported; they are reimplemented. The default stands, in line with
     the direction of 2026-12-18 (MIT or dual only).
   - **c.** The 42 GPL-2.0-only, GPL-2.0 or unlabelled files, about 12,100
     lines (dma-buf, dma-fence, sync_file, `drm_device.h`, `drm_managed`,
     `xe_pt_walk`, `xe_vsec`, the trace headers, `intel_acpi.c`), are
     handled one of two ways:
     - reimplemented from documented behaviour (clean room);
     - for dma-buf, dma-fence and sync_file, FreeBSD drm-kmod's
       BSD-2-Clause reimplementations
       ([drm-kmod `drivers/dma-buf`](https://github.com/freebsd/drm-kmod/tree/master/drivers/dma-buf)).

     The recommendation stands: drm-kmod's files where they exist (after a
     provenance review), clean room for the rest.
   - **d. Decided: imported Linux code stays C** (GNU C11), compiled
     freestanding inside the OS driver modules. This is a stated exception
     to the C++23 rule of AGENTS.md for imported upstream code only; the
     compatibility layer itself is C++23 behind C headers, and kernel code
     stays C++23.
   - **e.** Pin Linux **6.18 LTS** (6.18.68 today). Rebase on each LTS point
     release we need, and jump to the next LTS once it is declared.
2. **Driver for the Arrow Lake iGPU: decided, xe.** Linux 6.18 to 7.4 marks
   Arrow Lake in `xe` as `require_force_probe` ("experimental support for Xe
   series"), so the port enables force-probe for 0x7D67; `i915`, which
   drives it by default upstream, is not ported
   ([iGPU](#host-igpu-identification)). xe is about 134k imported lines for
   rendering and 317k with display.
3. **SysToolchain QEMU: decided, rebuild.** SysToolchain rebuilds QEMU with
   OpenGL (libepoxy), virglrenderer (≥ 1.0 with Venus, ≥ 1.3 for DRM native
   contexts) and a GL display
   ([QEMU requirement](#systoolchain-qemu-requirement)). That work happens
   in SysToolchain, not in this plan. Until it lands, virtio-gpu 3D is
   tested only on the host's Ubuntu QEMU 8.2, which does virgl (probe below)
   but not Venus.
4. **Bare-metal lane: deferred.** Real Xe execution needs ObfuscationOS
   booted on the owner's Arrow Lake desktop: UEFI boot for x86_64, ACPI
   MCFG/DMAR, MSI-X, write-combined mappings and firmware files
   ([Hardware lane](#hardware-execution-lane-bare-metal)). Stage K4 does not
   start until the owner opens the lane; stages K1–K3 and the virtio-gpu
   stages proceed without it.
5. **Firmware distribution: decided, separate package.** GuC, HuC, GSC and
   DMC blobs are under LICENSE.i915: binary redistribution without
   modification is allowed, and so is use with an OSI-licensed OS. They are
   not GPL and are not shipped in the GPL rootfs. The likely home is an
   xmake package in ObfuscationRepo that downloads upstream linux-firmware
   files with pinned SHA-256 hashes, with `LICENSE.i915` beside them. The
   package is set up later, before stage K4 needs it.
6. **Display node major: decided, move `/dev/displayN`.** Linux DRM nodes
   are character major 226, and libdrm checks that major. Today
   `/dev/displayN` uses 226:N. Stage K2 moves the seat0 display nodes to
   another major, so the DRM nodes use 226 the way libdrm and other Linux
   programs expect. That is a display UAPI change (version 2) and public UAPI
   0.18.0.

   Patching libdrm instead was rejected: other Linux programs in the Linux
   personality also hard-code 226. This is K2 work; K1 does not touch the
   display nodes.
7. **马良: deferred, design document only.** 马良 stays the design in
   ObfuscationOS `docs/design/MALIANG.md`, with nothing built for now. Two
   pieces are deferred:
   - native 马良, including the question of whether it is a Mesa Gallium
     frontend;
   - the DXVK-style layer that implements 马良 on Vulkan.

   No kernel stage has an item that exists only for 马良. The kernel work
   here serves the Linux DRM drivers, Mesa and Vulkan.

## Host iGPU identification

| Item | Value | Source |
| --- | --- | --- |
| CPU | Intel Core Ultra 7 270K Plus, "Products formerly Arrow Lake", launched Q1 2026 | [Intel ARK 245692](https://www.intel.com/content/www/us/en/products/sku/245692/intel-core-ultra-7-processor-270k-plus-36m-cache-up-to-5-50-ghz/specifications.html) |
| iGPU | "Intel Graphics", 4 Xe-cores, 300 MHz base, 2.0 GHz max, DirectX 12, OpenGL 4.5; DP 2.1 UHBR20, HDMI 2.1 FRL, eDP 1.4b | ARK, same page |
| PCI ID | **0x7D67**, the same ID as Arrow Lake-S (Core Ultra 200S) | ARK; `INTEL_ARL_S_IDS` = 0x7D67, 0xB640 in Linux [`include/drm/intel/pciids.h`](https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/include/drm/intel/pciids.h) (also in 6.18.68) |
| Other ARL IDs | ARL-H 0x7D51, 0x7DD1; ARL-U 0x7D41; MTL 0x7D40, 0x7D45, 0x7D55, 0x7D60, 0x7DD5 | same header |
| Architecture | Xe-LPG (Gen 12.7x), the Meteor Lake graphics family. Display IP 14.0 (`xe_lpdp`), media Xe_LPM+ (13.00). No XMX: Mesa's `arl_u` config, which 0x7D67 maps to, lacks `has_systolic`; only ARL-H (12.74, "Xe_LPG+") has it | [Mesa `iris_pci_ids.h`](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/include/pci_ids/iris_pci_ids.h), [`intel_device_info.c`](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/src/intel/dev/intel_device_info.c), Linux commit [6a9b38cc68a0](https://github.com/torvalds/linux/commit/6a9b38cc68a03b948df1f3fcb907c7557cfc315c), [`xe_pci.c`](https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/drivers/gpu/drm/xe/xe_pci.c) |
| i915 | Default driver. 0x7D67 has been in the MTL list since 6.7, which dropped MTL's force-probe; uses `mtl_info`. GuC submission and HuC are on by default for MTL/ARL | Linux `i915_pci.c`, `gt/uc/intel_uc.c` (`uc_expand_default_options`) |
| xe | `mtl_desc` with `.require_force_probe = true`, used for every ARL and MTL ID, in 6.8 through 7.4-rc7, 6.18.68 included. Kconfig: "Intel Xe2 Graphics … Experimental support for Xe series". xe always uses GuC submission | `drivers/gpu/drm/xe/xe_pci.c`, `xe/Kconfig` |
| Firmware | `i915/mtl_guc_70.bin` (GuC 70.x), `i915/mtl_huc_gsc.bin`, `i915/mtl_gsc_1.bin` (GSC 102.x), `i915/mtl_dmc.bin`. No ARL-specific blob. i915 requires GSC ≥ 102.0.10.1878 on ARL-S | `xe_uc_fw.c` (`fw_def(METEORLAKE…)`), `i915/display/intel_dmc.c`, `gt/uc/intel_gsc_fw.c`, [linux-firmware WHENCE](https://gitlab.com/kernel-firmware/linux-firmware/-/blob/main/WHENCE) |
| HuC / GSC | On MTL/ARL, HuC loads by DMA and is authenticated by GuC (clear media) and then by GSC (everything). GSC talks to the CSME through the MEI proxy (`INTEL_MEI_GSC_PROXY`). Without MEI, xe disables PXP. Reading the code, basic rendering does not need HuC or MEI | `i915/gt/uc/intel_huc.c` (DOC), `xe/xe_gsc_proxy.c`, `xe/xe_pxp.c` |
| Mesa | ARL support since Mesa 24.1; the Xe KMD has been enabled by default in iris and ANV since 24.1 | [Phoronix, Mesa 24.1 ARL](https://www.phoronix.com/news/Intel-Arrow-Lake-Mesa-24.1) |

Unconfirmed:

- whether the 270K Plus reports graphics IP 12.70 or 12.71 (xe reads it from GMD_ID at probe time);
- independent proof that the refresh uses the same GPU tile as ARL-S. The shared device ID is the evidence.

**This host.** WSL2 (6.18.40.1-microsoft-standard-WSL2):

- `/dev/dxg` is present and there is no `/dev/dri`.
- The VM's PCI bus shows only Microsoft GPU-PV (vendor 0x1414) and virtio functions.
- The WSL kernel has `CONFIG_VFIO` unset ([config-wsl 6.18.y](https://github.com/microsoft/WSL2-Linux-Kernel/blob/linux-msft-wsl-6.18.y/arch/x86/configs/config-wsl)).
- D3D12 sees two adapters: "Intel(R) Graphics" and an **NVIDIA GeForce RTX 5090** (probe below).

So the iGPU cannot be passed through to a guest from here. Xe execution needs bare metal.

## Route: port the Linux drivers through a compatibility layer

### Why this is licence-feasible

The scan ([evidence](#evidence)) classified every file a port would compile
or include, for Linux 6.18.68 under a fixed x86_64 configuration:

- display on;
- no debugfs, SR-IOV, hwmon, perf, configfs, I2C, GPU SVM, fbdev emulation or kunit.

Most of the DRM stack is MIT, X11/HPND-style or dual "GPL-2.0 OR MIT":

- the xe core files;
- the i915 display code shared with xe;
- DRM core (`drm_drv`, `drm_file`, `drm_ioctl`, `drm_gem`, `drm_prime`, `drm_syncobj`, `drm_vblank`, `drm_atomic`, …);
- TTM, `drm_exec`, `drm_gpuvm`, `drm_buddy`;
- the GPU scheduler;
- `dma-resv`;
- the virtio-gpu DRM driver;
- the uAPI headers.

MIT is compatible with GPL-3.0. FreeBSD's
[drm-kmod](https://github.com/freebsd/drm-kmod) ports the same drivers on the
same basis through
[LinuxKPI](https://github.com/freebsd/freebsd-src/tree/main/sys/compat/linuxkpi).

| Stage | Imported (permissive or dual) | GPL-2.0-or-later (decision 1b) | Not importable (GPL-2.0-only, GPL-2.0, no notice) | Linux API headers needed (cumulative) |
| --- | --- | --- | --- | --- |
| V: virtio-gpu + DRM core + dma-buf | 129 files, 89,103 lines | 11 files, 3,045 lines | 24 files, 8,374 lines | 149 |
| X: xe render (TTM, sched, exec, gpuvm, buddy, suballoc) | +451 files, +133,925 lines | +2 files, +183 lines | +12 files, +1,513 lines | 217 |
| XD: xe display (i915 display, SoC, DRM display helpers) | +334 files, +182,637 lines | +1 file, +547 lines | +6 files, +2,262 lines | 243 |
| i915 instead of xe (alternative) | 779 files, 365,435 lines (i915 unit, shared display included) | — | 11 files, 3,181 lines | 282 |

Line counts are physical lines, comments included. Header files count once,
at the first stage that reaches them.

**Not importable, by stage.** The table is regenerated by the scan. Read
`summary.md` there for the authoritative list.

- **V:**
  - `drivers/dma-buf/{dma-buf,dma-fence,dma-fence-array,dma-fence-chain,dma-fence-unwrap,sync_file}.c` (GPL-2.0-only, 4,104 lines);
  - `drm_gem_shmem_helper.c` and `.h`, `drm_managed.c` and `.h`, `drm_writeback.c` and `.h`, `drm_trace.h` (GPL-2.0);
  - `drm_sysfs.c` (GPL-2.0-only);
  - `include/drm/drm_device.h`, `drm_gem_framebuffer_helper.h` and `drm_trace_points.c`, which carry no licence notice, so the kernel's default GPL-2.0 applies;
  - `virtgpu_vram.c`, `virtgpu_trace.h` and `virtgpu_trace_points.c` (GPL-2.0);
  - `drm_accel.h`, `drm_of.h`, `drm_sysfs.h` (GPL-2.0, included but mostly guarded out).
- **X:**
  - `xe_pt_walk.c` and `.h` (GPL-2.0-only, the page-table walker);
  - `xe_vsec.c` and `.h` (GPL-2.0, Intel VSEC telemetry, which can be stubbed);
  - `xe_trace*.{c,h}` (GPL-2.0-only; tracepoints compile to nothing).
- **XD:**
  - `intel_acpi.c`;
  - `intel_display_trace.{c,h}`;
  - `drm_hdcp_helper.c`;
  - `drm_dp_mst_topology_internal.h`;
  - `drm_mipi_dsi.h` (GPL-2.0-only; desktop ARL has no DSI panel, but the header is included).
- **or-later** (14 files): `drm_lease.c`, `drm_simple_kms_helper.c`,
  `drm_gem_atomic_helper.c`, `drm_gem_framebuffer_helper.c`,
  `drm_gem_ttm_helper.c`, `drm_bridge_helper.c`, their headers,
  `drm_format_helper.h`, `drm_vblank_helper.h`, and
  `i915_hdcp_interface.h`.

The real hazard is the **Linux kernel API headers** (`<linux/*.h>`,
`<asm/*.h>`). Most of them are GPL-2.0 and none is imported. The
compatibility layer provides them, as FreeBSD's BSD-2-Clause LinuxKPI does.
FreeBSD's LinuxKPI is about 875 KB of `common/src` (51 files) and 925 KB of
`common/include/linux` (242 files), roughly 60k lines. It covers more than
DRM (802.11, networking). Its headers can be a starting point, retargeted
from FreeBSD kernel primitives to ObfuscationKernel exports. That retargeting
is a review item of its own: provenance and licence per file.

### Rules for the port

- **Licence scan in the build.** The import step fails on a file whose
  class is not `import`. Run the scan script (evidence below) over every
  file staged into `ObfuscationOS/external/linux-drm/` (proposed path) and
  every header it reaches, and commit its `summary.md` beside the import.
  The scan reads SPDX lines and licence texts. A new upstream file without
  a notice stops the rebase.
- **Clean room for excluded files.** The writer works from public
  documentation: kernel-doc of the MIT callers, `Documentation/driver-api/`
  pages, the uAPI headers and the observed ioctl behaviour. The writer must
  not have the GPL-2.0-only source open while writing. The imported MIT
  code that calls a function defines its contract. Record who wrote each
  reimplementation and from what.
- **No Kconfig and no Makefiles.** The import keeps upstream `.c`/`.h`
  files byte-identical where possible. xmake lists sources explicitly per
  stage (the `CONFIG_Y` set of the scan becomes a generated `autoconf.h`),
  and a script regenerates `xe_wa_oob.h`/`xe_device_wa_oob.h` from the
  `.rules` files, as `xe_gen_wa_oob` does upstream. That generator is MIT;
  the scan checks it.
- **Patch queue.** Changes to imported files live as a numbered patch queue
  (`external/linux-drm/patches/`), like the OS's existing `ports/*/patches`.
  The target is close to zero patches: differences belong in the
  compatibility layer.
- **Tracking upstream.** Pin `v6.18.N` (tarball SHA-256 from kernel.org's
  `sha256sums.asc`). Rebase when a stable point release fixes something we
  hit, at least once per quarter, and move to the next LTS within one
  quarter of its declaration (the 2026 LTS is expected to be 7.4). A rebase
  reruns the scan, the model tests and the QEMU gates.

### Ownership

AGENTS.md splits the work this way:

- **ObfuscationOS** owns Linux driver adaptation. The compatibility layer,
  the imported DRM core, TTM, the scheduler, dma-buf and the drivers are
  OS external driver modules, built against the Kernel SDK like
  `drivers/display/virtio_gpu.cpp` today.
- **ObfuscationKernel** owns the native driver interfaces those modules
  need, and routes the DRM uAPI to them from both personalities.

No Linux code and no Linux header enters the kernel tree.

| Piece | Owner | Notes |
| --- | --- | --- |
| Linux API compatibility layer (`<linux/*.h>` and its C++23 implementation) | OS (`compat/linux`, which today holds only models) | Built as one module, which the DRM modules import from |
| DRM core, KMS helpers, TTM, sched, exec, gpuvm, buddy, dma-buf/fence/sync_file | OS modules | Imported or reimplemented as above |
| virtio-gpu DRM driver, xe | OS modules | The 2D `virtio-gpu` seat0 module stays for boards and boots without the DRM stack |
| seat0 scanout bridge (a DRM driver's KMS presented as `ok.display.scanout.v1`) | OS module | Keeps the compositor on seat0; see "KMS" below |
| PCI/MMIO, IRQ/MSI, DMA/IOMMU, pages and vmap, firmware files, threads, timers, work queues, sleeping locks, RCU support | Kernel native driver interfaces | [Missing interfaces](#kernel-interfaces-missing-today) |
| Character devices, anonymous file descriptors, ioctl/mmap/poll dispatch to a module, driver-backed user mappings | Kernel | Shared by both personalities |
| `/dev/dri/*` nodes, `/sys/class/drm`, `/sys/dev/char/226:*` | Kernel (devfs, sysfs) with module registration | libdrm discovers devices through sysfs |

**Module linking.** Modules cannot import from each other through the SDK
export list today (`docs/modules/native-module-loader.md`; ObfuscationOS
`docs/DRIVER_MODULES.md`). The live-module export registry exists, so the
compatibility layer and DRM core export to the drivers through it. The OS
packaging check must accept imports satisfied by a named module dependency,
which is an SDK contract change (K1).

## Kernel interfaces missing today

Today the kernel export table (`src/core/module_exports.cpp`) has:

- module lifecycle and device publication;
- log, `mem*`/`strlen`;
- the clock and the CPU index;
- platform IRQ binding (`bind_platform_irq`, `pci_intx_line`, `virtio_mmio_line`, …);
- the SMP lock state, and `display::lend_rescue_input`.

OS drivers find PCI devices by writing configuration space directly. They
place 32-bit BARs at a fixed window (`0xc0000000 + slot * 1 MiB`,
`drivers/pci/pci.hpp`), use identity-mapped physical addresses, and keep
their buffers in static module memory. A DRM driver needs much more:

| # | Interface | Needed by | Today | Notes |
| --- | --- | --- | --- | --- |
| 1 | Kernel heap: fallible `kmalloc`/`kfree`-class allocation with contexts (may sleep, atomic) | all | Slab exists, not exported | Charges go to the module's account |
| 2 | Pages: allocate and free page frames, contiguous runs, refcounts, a page→physical lookup | TTM, GEM, rings | Frame allocator exists, not exported | `struct page` is the compatibility layer's own descriptor |
| 3 | Kernel virtual mappings: vmap of page arrays, `ioremap` (UC) and `ioremap_wc` (WC) of MMIO and BARs | all; GGTT, LMEM BARs and the virtio hostmem BAR are WC | Identity map only; no per-page kernel mapping layer ("W^X module mappings" is open for the same reason) | x86 needs PAT for WC; Arm needs device versus normal non-cacheable attributes |
| 4 | PCI bus service: enumeration owned by the kernel, config access, 64-bit and prefetchable BARs assigned or inherited from firmware, bus-master enable, a device claim | xe, virtio-gpu-pci, and every PCI driver | Each driver probes and assigns BARs itself (32-bit only) | Bare metal: ECAM from ACPI MCFG. Arm/RISC-V virt: map the PCIe ECAM and windows (gap already in WT2.6 notes) |
| 5 | MSI/MSI-X: vector allocation, message composition, per-vector handlers | xe (GuC, display and memirq interrupts), virtio-pci | INTx only, 32 GSIs (vectors 32..63) | x86 LAPIC first; GICv2m/ITS, IMSIC and so on per board later |
| 6 | DMA: map pages or scatter lists for a device (an identity domain initially), a coherent allocation, cache maintenance on non-coherent profiles, DMA masks (xe: 46 bits) | all | Physical = bus address, assumed | Per-device IOMMU domains come later (VT-d) |
| 7 | Firmware files: read a named file from `/lib/firmware` into kernel memory, with size limits | xe (GuC, HuC, GSC, DMC) | None | Through the VFS from the booted root; refuse paths outside the firmware root |
| 8 | Kernel threads and work: module-owned kernel threads, work queues (ordered and unbound), delayed work | DRM scheduler, xe (many work queues), fence callbacks | One deferred work queue drained by the main loop, not exported | Must allow sleeping |
| 9 | Timers: one-shot high-resolution timers with callbacks; `msleep`/`usleep_range` that block the thread | all | Deadlines in waits; no module timers | |
| 10 | Sleeping synchronization: mutexes and wait queues with interruptible and timed waits, completions, `ww_mutex` support (reservation objects) | DRM core, TTM, dma-resv | Spin locks are header-inline; waits are internal | `ww_mutex` itself is written in the layer, on these |
| 11 | RCU support: a grace-period primitive (`synchronize_rcu`, `call_rcu`) with quiescent-state reports from the scheduler | dma-fence, dma-resv, DRM file lookup | None | The layer can build RCU on an epoch counter if the kernel reports context switches and idle per CPU |
| 12 | Character devices owned by a module: register a major:minor range, then open, release, ioctl (raw command and user pointer), read, poll and mmap callbacks with per-open private data; both personalities route to it | `/dev/dri/card0`, `renderD128` | Display, input and seat nodes are kernel-routed special cases | DRM ioctls are not interpreted by the kernel; `drm_ioctl` copies arguments itself |
| 13 | User copies for modules: `copy_from_user`, `copy_to_user`, `get_user`/`put_user` with fault handling | all ioctls | Kernel-internal guarded copies | |
| 14 | Anonymous file descriptors: create an open file description backed by module callbacks and install it in the caller's descriptor table; get the module object back from a descriptor (`fget`) | dma-buf, sync_file, syncobj export, PRIME | None | Must work with `SCM_RIGHTS`, `poll`, `epoll`, `dup`, `close` and process exit |
| 15 | Driver-backed user mappings: an mmap whose pages come from a fault callback (insert pfn or page with a caching attribute), and zapping a range when a buffer moves | GEM mmap (`DRM_IOCTL_MODE_MAP_DUMB`, xe `mmap_offset`, virtio `MAP`), dma-buf mmap | The memfd path only (sealed or unsealed shared-memory files) | The largest kernel mm change in this plan |
| 16 | sysfs nodes for a module device: `/sys/class/drm/cardN`, `renderD128`, and `/sys/dev/char/226:N` links to the PCI or virtio device with `vendor`, `device`, `subsystem_*` and `uevent` | libdrm `drmGetDevice2`, the Mesa loader | Kernel sysfs exists (`docs/modules/sysfs.md`) | No udev needed |
| 17 | Power hooks: always-on stubs for runtime PM first; suspend and resume later | xe | None | |
| 18 | ACPI access for modules: table lookup (OpRegion via `ASLS`, VBT), `_DSM` evaluation later | xe display (opregion, backlight) | MADT parsing internal | Desktop ARL needs only the VBT path at first |

Each row becomes a module ABI export family with the usual `vN` interface
names (for example `ok.pci.device.v1`). Interfaces chosen at runtime (PCI
device, character device, file callbacks) are virtual. Allocation, mapping
and copy helpers are plain exported functions, selected statically per
architecture (AGENTS.md).

### Kernel stages and ABI impact

| Stage | Content | Module ABI | UAPI |
| --- | --- | --- | --- |
| K1 | Rows 1, 2, 3 (a kernel mapping window on x86_64, aarch64 and ppc; direct aliases on the other seven), 6 (identity), 8–11; the module-to-module import contract in the SDK | +1 at merge (exports, SDK manifest) | none |
| K2 | Rows 12, 13, 14, 15, 16; `/dev/dri` nodes on major 226; Linux and native routing; `/dev/displayN` moves off major 226 (decision 6) | +1 | display UAPI version 2 (node major); public UAPI 0.18.0 |
| K3 | Row 4 (kernel PCI service, 64-bit BARs, PCIe window on the Arm/RISC-V virt boards), virtio shared-memory regions (the hostmem BAR, `VIRTIO_PCI_CAP_SHARED_MEMORY_CFG`, virtio-mmio SHM registers), row 5 on x86 (MSI-X) | +1 | none |
| K4 (deferred, decision 4) | Bare metal x86_64: UEFI boot path and GOP framebuffer handoff, ACPI MCFG/DMAR/VBT access (row 18), row 7, PAT, x2APIC if firmware hands over in that mode | +1 | none |
| K5 | VT-d DMA remapping domains (row 6 complete), MSI on the other boards | +1 | none |
| K6 | seat0 zero-copy: present a dma-buf as a scanout buffer (import by descriptor) | +1 | display UAPI version 3 |

**K1 progress** (`feat/gpu-k1`, kernel `docs/modules/module-services.md`):

- Done: row 1 (heap), row 2 (page runs), row 6 (identity-domain DMA with the
  per-profile cache policy; Malta's mips and mips64 are the non-coherent
  profiles) and the module-to-module import contract (`OK_MODULE_REQUIRES`,
  manifest `module_import_profile` `okmod-requires-v1`).
- Done: row 3. `vmap`, `vunmap`, `ioremap`, `iounmap` report the attribute
  actually granted and refuse device ranges that overlap RAM.
  - x86_64: a 64 MiB window of global 4 KiB entries, PAT entry 4 as WC,
    UC as PCD|PWT, remote flushes by an IPI-driven generation.
  - aarch64: a 64 MiB window, MAIR Normal non-cacheable for WC and
    Device-nGnRE for UC, broadcast `tlbi vaae1is`.
  - ppc: one TLB0 entry per page (512 pages), WIMGE 0 / I / I|G.
  - i386, arm32, rv64, rv32, loongarch64, mips, mips64 run untranslated:
    mappings use the direct aliases, only physically contiguous page arrays
    map, and WC falls back to uncached.
  - Each mapping is followed by a guard page; a range is reused only after
    every online CPU has flushed it.
- Done: rows 8–11. Kernel tasks with their own stacks and a per-profile
  context switch run on CPU 0 (wakes from other CPUs send an IPI); ordered
  and unbound work queues with delayed work; one-shot timers, `msleep`,
  `usleep_range`; wait queues with timed and interruptible waits;
  completions; sleeping mutexes with FIFO handoff; RCU (`synchronize_rcu`,
  `call_rcu`, barrier) from per-CPU quiescent reports on every loop pass and
  task switch. Selected statically (`BasicKernelTasks<RunPolicy, Switch,
  Platform>`), no virtual interface.
- Each item has a hosted model and an in-guest fixture module on all ten
  profiles; the SMP lane shows a grace period and the window shootdown
  across CPUs on x86_64, aarch64 and rv64.
- Moved to K2: row 13. No module code runs on behalf of a calling process
  before K2's character-device ioctl, so a user-copy export now would have
  nothing in-guest to exercise it.
- Remaining:
  - discontiguous `vmap` on the seven untranslated profiles, which needs a
    kernel translation on each (arm32 MMU, LoongArch PG mode with a refill
    handler, a MIPS KSEG2 refill path, RISC-V S-mode or MPRV, i386 paging in
    the default lane);
  - larger windows: ppc beyond 512 pages, x86_64 and aarch64 beyond 64 MiB,
    2 MiB entries for large BARs;
  - per-CPU task runners, timers finer than one tick (about 10 ms), signal
    interruption (with K2) and guard pages for task stacks.
- The paired ObfuscationOS change adopts `check_module_imports` in its
  packaging step.

**K2 progress** (`feat/gpu-k2`, ObfuscationKernel#42, and the stacked
`feat/gpu-k2-mmap`; kernel `docs/modules/module-files.md`):

- Done (`feat/gpu-k2`, module ABI 95, UAPI 0.18.0): decision 6
  (`/dev/displayN` on major 240, display UAPI 2), row 12 (module character
  devices with `/dev/dri`-style nodes, the `ModuleFileOperations` runtime
  boundary, routing in both personalities off the kernel lock), row 13
  (user copies for the calling process), row 14 (anonymous files, `fget`,
  `get_file`, `fput`) and row 16 (the sysfs device records libdrm walks).
- Done (`feat/gpu-k2-mmap`, extending the unreleased ABI 95): row 15.
  `mmap` of a module file (`MAP_SHARED` only) makes an area; a touch asks the
  module's `fault` for a module page frame with no lock held and installs it
  with the attribute the profile grants; `native_module_unmap_mapping_range`
  zaps an object's pages in every process without taking any `mm` and
  returns after the shootdown; `munmap`, `fork`, exit, exec and `mprotect`
  keep `map_open`/`map_close` balanced. All ten backends map module frames
  into user space (leaf tables on x86_64, aarch64, rv64, i386; leaves plus a
  page cache on arm32 and rv32; record refill plus the cache on loongarch64,
  mips, mips64, ppc); no profile refuses.
- Done: positioned I/O, `readv`/`writev`, `lseek` (`noop_llseek`) and an
  anon_inode-style `fstat` on module files, in both personalities.
- Evidence: hosted models (the file table, the runtime in both
  personalities, row 15's table with a recording page-table backend and a
  race build), the debug kernel's `module-files` test point on all ten
  profiles, a device-page user-load probe on all ten profiles
  (`OK_NATIVE_DEVICE_PAGES`), the runtime's start check
  (`OK_MODULE_USER_MAPPINGS`), and the ObfuscationOS module files gate
  (`feat/gpu-k2-gate`): a fixture module plus native and musl probes in a
  booted guest: PASS with `mmap=pass` in both personalities on all ten
  profiles; with `-smp 4` on x86_64 the mapping readers race 24 evicts
  across CPUs without a stale read (`map_threads`), while the gate's
  SCM_RIGHTS step fails intermittently on a pre-existing AF_UNIX bug (a
  blocking `recvmsg` returns `EAGAIN`; it reproduces against `feat/gpu-k2`'s
  SDK too).
- Remaining: the AF_UNIX blocking `recvmsg` under SMP (above); signals
  interrupting a module's in-place wait
  (`-ERESTARTSYS`); device memory (BAR apertures) as a fault answer; more
  than 256 mapping areas or 256 cached device pages on the record-refill
  profiles; `mremap` of a module mapping; `fasync`/`SIGIO`; hardware checks
  of the write-combining and uncached user encodings; `/dev/dri` routing for
  real DRM drivers arrives with the OS's LinuxKPI layer.

The existing OS drivers move to the K1/K3 interfaces in their own
worktrees: virtio block, net, rng and input, and xHCI. That retires the
hard-coded PCI windows. They are not part of the graphics stages.

## DRM uAPI subset for the Linux personality

The DRM uAPI is Linux's own (`include/uapi/drm/*.h`, MIT). The kernel
neither redefines nor interprets it: the imported `drm_ioctl.c` dispatches
it inside the OS module. What the kernel must provide is the file and
memory machinery the ioctls create. Unmodified Mesa and libdrm need these,
in order:

| Step | Objects and fds | ioctls (generic DRM) | Kernel machinery |
| --- | --- | --- | --- |
| D1 Device | `/dev/dri/renderD128` (226:128); `/dev/dri/card0` (226:0) without modesetting at first | `VERSION`, `GET_CAP` (`PRIME`, `SYNCOBJ`, `SYNCOBJ_TIMELINE`), `SET_CLIENT_CAP`, `GET_UNIQUE`, `GET_MAGIC`/`AUTH_MAGIC` (card node) | Rows 12, 13, 16 |
| D2 Buffers | GEM handles per open file; a fake mmap offset per buffer | `GEM_CLOSE`, `GEM_FLINK`/`GEM_OPEN` (card only, legacy), driver create/mmap ioctls (`VIRTGPU_RESOURCE_CREATE[_BLOB]`, `VIRTGPU_MAP`; `XE_GEM_CREATE`, `XE_GEM_MMAP_OFFSET`) | Rows 2, 3, 15 |
| D3 PRIME | dma-buf fds | `PRIME_HANDLE_TO_FD`, `PRIME_FD_TO_HANDLE`; dma-buf `mmap`, `DMA_BUF_IOCTL_SYNC`, `DMA_BUF_IOCTL_EXPORT_SYNC_FILE`/`IMPORT_SYNC_FILE` | Rows 14, 15; dma-buf implementation (decision 1c) |
| D4 Sync | syncobjs (binary and timeline), sync_file fds | `SYNCOBJ_CREATE`, `DESTROY`, `HANDLE_TO_FD`, `FD_TO_HANDLE` (including `EXPORT/IMPORT_SYNC_FILE` flags), `WAIT`, `TIMELINE_WAIT`, `RESET`, `SIGNAL`, `TIMELINE_SIGNAL`, `QUERY`, `TRANSFER`, `EVENTFD`; sync_file `poll`, `SYNC_IOC_MERGE`, `SYNC_IOC_FILE_INFO` | Rows 9, 10, 11, 14; `poll`/`epoll` on module fds |
| D5 Driver | virtio-gpu: `GETPARAM`, `GET_CAPS`, `CONTEXT_INIT`, `EXECBUFFER` (with in/out fence fds and syncobjs), `TRANSFER_TO/FROM_HOST`, `WAIT`, `RESOURCE_INFO`. xe: `DEVICE_QUERY`, `VM_CREATE`/`DESTROY`, `VM_BIND`, `EXEC_QUEUE_CREATE`/`DESTROY`/`GET_PROPERTY`, `EXEC`, `WAIT_USER_FENCE`, `OBSERVATION` (optional) | Driver code, imported | Rows 5–9 |
| D6 KMS (none at first) | The compositor keeps seat0. The DRM driver's display is bridged into seat0 inside the OS (the scanout bridge), so userland sees no `MODE_*` ioctls until a later stage decides otherwise | `MODE_GETRESOURCES` returns no CRTCs on the render-only stages | none |

The dumb-buffer ioctls (`MODE_CREATE_DUMB` and the rest) are not needed,
because seat0 keeps its own dumb buffers.

Mapping onto existing kernel objects:

- **Open file descriptions.** The scheduler's open-file-description table
  gains a "module file" kind: callbacks, private data and a module
  reference. A DRM file, a dma-buf and a sync_file are each one of these.
  They inherit `dup`, `SCM_RIGHTS`, `close-on-exec` and retirement at
  process exit.
- **Mappings.** A process mapping whose backing is a module object, rather
  than a memfd page index, is added beside the shared-memory-file path.
  Faults call the module and teardown notifies it. A buffer move zaps the
  affected pages in every process mapping it.
- **Waits.** Poll and epoll readiness of module files goes through the
  device-read channels used by the display nodes today
  (`ThreadWaitReason::device_read`). The module signals readiness through
  an exported wake call. Blocking ioctls (`SYNCOBJ_WAIT`,
  `WAIT_USER_FENCE`) sleep on row-10 wait queues.
- **Accounting.** Buffer pages are charged to the creating process's
  memory account (WT1.1 charges), with a per-device limit. Buffers
  outlive their process only through dma-buf references held by another
  process.
- **Locking.** The DRM paths must not run under the big kernel lock: GPU
  ioctls sleep for milliseconds. Module files go to the free ioctl path
  with their own locks (rows 10, 11), unlike seat0, which bails out to
  the big lock. This is the main SMP review point of K2.

## virtio-gpu 3D

Spec: virtio 1.3 §5.7
([csd01](https://docs.oasis-open.org/virtio/virtio/v1.3/csd01/virtio-v1.3-csd01.html)).

- Feature bits: `VIRGL` (0), `EDID` (1), `RESOURCE_UUID` (2),
  `RESOURCE_BLOB` (3), `CONTEXT_INIT` (4, requires `VIRGL`).
  `BLOB_ALIGNMENT` (5) is in the spec master and in Linux.
- Capsets: VIRGL 1, VIRGL2 2, GFXSTREAM 3, VENUS 4, CROSS_DOMAIN 5. DRM 6
  (native contexts) is defined only in Linux's `virtio_gpu.h`.
- The host-visible shared memory region has ID 1 (`HOST_VISIBLE`).

| Piece | What it needs here |
| --- | --- |
| Context types | `CONTEXT_INIT` with a capset ID per context. VIRGL2 for Mesa's virgl Gallium driver (GL); VENUS for Mesa's Vulkan `virtio` driver; DRM native contexts (QEMU ≥ 11.0, virglrenderer ≥ 1.3, guest Mesa ≥ 26.1 for Intel) as a later option: the guest runs the real iris/ANV against the host's i915/xe |
| Blob resources | `RESOURCE_CREATE_BLOB` with guest memory (`BLOB_MEM_GUEST`) or host memory (`BLOB_MEM_HOST3D`), mapped through `VIRTGPU_MAP`. Venus requires them |
| hostmem BAR | A virtio shared memory region, exposed through a PCI capability on `virtio-gpu-gl-pci` (a 64-bit prefetchable BAR sized by `hostmem=`) or the virtio-mmio v2 SHM registers. The kernel maps it write-combined (K3); the driver maps host blobs into it and user space maps them through row 15 |
| Fences | Per-context fence IDs on the control queue (`VIRTIO_GPU_FLAG_FENCE`, ring indices with `CONTEXT_INIT`). The imported driver turns them into dma-fences, so they need the virtio interrupt bound (exists) and the fence machinery (D4) |
| Interrupts | The existing INTx/virtio-mmio line binding is enough at first; MSI-X later (K3) |

Per-board availability (QEMU machines as used by the OS today, ObfuscationOS
`docs/DRIVER_MODULES.md`):

| Profile | Machine, transport | virgl (GL) | Venus (Vulkan) | Notes |
| --- | --- | --- | --- | --- |
| x86_64 | pc, `virtio-gpu-gl-pci` | Yes | Yes: 64-bit hostmem BAR | Reference profile for G3–G6 |
| i386 | pc, `virtio-gpu-gl-pci` | Yes | Constrained: hostmem must fit below 4 GiB with the 32-bit paging model, so use a small `hostmem` | 32-bit Mesa |
| aarch64 | virt, `virtio-gpu-gl-device` (MMIO) | Yes | Unconfirmed over MMIO (QEMU's virtio-mmio SHM support must be checked); otherwise `virtio-gpu-gl-pci` once K3 maps the PCIe window | |
| arm32 | virt, MMIO | Yes | As aarch64, plus the 32-bit window constraint | |
| rv64 | virt, MMIO | Yes | As aarch64 | |
| rv32 | virt, MMIO | Yes | As arm32 | |
| loongarch64 | virt, `virtio-gpu-gl-pci` | Yes | Yes | |
| mips | malta, `virtio-gpu-gl-pci` | Not expected: big-endian guest; Mesa's virgl command stream is host-endian | No | 2D seat0 path stays the product path; a G4 gate failure here is recorded, not hidden |
| mips64 | malta, PCI | As mips | No | Malta's PCI memory window is small |
| ppc | ppce500, PCI | As mips | No | Big-endian |

On every profile, the 2D `virtio-gpu` seat0 module remains the default.
The DRM virtio-gpu driver binds only when the boot configuration selects
the GPU stack. A device has one driver.

## Intel Xe

### Licensing options

1. **Port Linux xe and its DRM dependencies through the compatibility
   layer** (recommended, decision 1). Import the permissive and dual-licensed
   files. Reimplement or take BSD-licensed replacements for the rest, and
   keep the scan in the build. The cost is the compatibility layer and the
   kernel interfaces above. In return we inherit Intel's hardware
   enablement, workarounds and GuC interface, and unmodified Mesa ANV/iris
   run on the xe uAPI.
2. **Port i915 instead** (decision 2). It is the same route with a larger
   import (about 365k lines). It is the default and best-tested driver for
   this chip. Its uAPI (`i915_drm.h`, MIT) is also supported by Mesa.
3. **Fallback: our own driver from Intel's public PRMs.** It implements the
   MIT xe uAPI so that unmodified Mesa ANV and iris run on it. The work
   covers GGTT/PPGTT page tables, GuC firmware load and the GuC submission
   ABI, which is documented mainly by the MIT xe source, so this is not a
   clean-room simplification. It also covers forcewake, MOCS/PAT, power
   wells, the workaround tables and, for display, the whole modesetting
   stack. That is several hundred thousand lines of the hardest code in the
   project, recreated without Intel's validation. Keep it only in case the
   import route becomes impossible.

### Firmware

- Files: `i915/mtl_guc_70.bin` (required by xe), `i915/mtl_dmc.bin`
  (display power states; needed by the display stage),
  `i915/mtl_gsc_1.bin` and `i915/mtl_huc_gsc.bin` (media authentication
  and PXP; not needed for rendering). They come from a pinned
  linux-firmware release, by SHA-256, with `LICENSE.i915` beside them.
- Licence ([LICENSE.i915](https://gitlab.com/kernel-firmware/linux-firmware/-/blob/main/LICENSES/LICENSE.i915)):
  - redistribution and use in binary form, without modification;
  - keep the notice; no endorsement;
  - no reverse engineering;
  - the patent licence is limited to use with an OSI-licensed OS;
  - not GPL-compatible as source, which is irrelevant for a blob loaded by
    DMA. It still belongs in a separate package (decision 5, decided).
- Loading: xe's `xe_uc_fw.c` calls `request_firmware`, the compatibility
  layer maps that to row 7, and xe performs the GuC DMA load and
  authentication itself. Missing GuC firmware fails the probe. That is the
  first bare-metal gate.

### IOMMU and DMA, interrupts, power

- **DMA.**
  - Start with an identity mapping: bus address = physical, xe's 46-bit
    mask satisfied by RAM placement.
  - If the firmware enabled VT-d DMA protection (the DMAR
    `DMA_CTRL_PLATFORM_OPT_IN` flag, Kernel DMA Protection in Windows-era
    firmware), the kernel must either take VT-d over with identity domains
    or document the BIOS setting.
  - K5 adds real per-device domains. An integrated GPU sits behind its own
    DMAR unit (the "GFX" DRHD), so it can be handled first.
- **Interrupts.**
  - xe requests MSI-X or MSI through `pci_alloc_irq_vectors`; INTx is a
    last resort.
  - The GuC-to-host interrupt and the display interrupts arrive through
    that vector.
  - K3 provides MSI-X on x86_64.
- **Power.**
  - GuC SLPC manages frequency, and RC6 is driver-managed.
  - Runtime PM is stubbed always-on (row 17).
  - No system suspend in this plan.
  - Display power wells and DMC are handled by the imported display code
    in stage XD.

### Kernel and OS split for Xe

| Kernel (native driver interfaces) | OS (external driver modules) |
| --- | --- |
| PCI service with BAR0 (GTTMMADR, 16 MiB, UC/WC split) and BAR2 (aperture) mapped by attribute; MSI-X; DMA identity, then VT-d; page allocation and vmap; firmware file reads; threads, work queues, timers, sleeping locks, RCU support; character devices, anonymous fds and driver-backed mappings; sysfs; ACPI table access; the UEFI boot path and GOP framebuffer handoff | The compatibility layer; DRM core, TTM, sched, exec, gpuvm, buddy, suballoc; dma-buf/fence/sync_file; `xe` (render in stage X, display in stage XD); the scanout bridge to seat0; the firmware package; the boot glue that selects the GOP scanout or xe display |

### Hardware execution lane (bare metal)

QEMU emulates no Intel GPU, so xe has no emulated lane: every xe execution
claim comes from this lane, and receipts say `scope=physical`.

1. **Boot.**
   - x86_64 UEFI boot (K4) on the Arrow Lake desktop, from a USB stick
     holding the OS image.
   - Serial console: a PCIe or USB serial adapter, or the board's COM
     header if it has one; a USB debug capture otherwise.
   - The GOP framebuffer is the rescue console and the first seat0 scanout.
2. **Gate X0:** the kernel enumerates PCI through MCFG and lists
   `8086:7D67`, with BARs and MSI-X capability. No GPU code runs yet.
3. **Gate X1:**
   - the xe module probes with force-probe enabled for 0x7D67;
   - the GuC firmware loads and authenticates ("GuC submission enabled"
     equivalent in our log);
   - `DRM_XE_DEVICE_QUERY` returns the engine list (RCS, BCS, CCS, VCS,
     VECS) and the GT/GMD versions, which also settles 12.70 versus 12.71.
4. **Gate X2:** Mesa ANV and iris render offscreen through the render node
   (ObfuscationOS GRAPHICS.md G7), and the digests match the reference
   images from the virtio lane.
5. **Gate X3 (stage XD):**
   - DMC loads;
   - xe display drives the monitor through the seat0 bridge;
   - the compositor presents;
   - a readback digest of the scanout buffer matches the frame;
   - the operator confirms the picture.
6. **Safety.** Booting an experimental OS on the workstation risks only the
   USB medium: no internal disk is written unless the receipt says so. The
   OS never writes firmware variables in this lane.

## Model tests and the hardware split

| Piece | Model tests (`scope=model`, hosted) | Emulated execution (`scope=hardware`, QEMU) | Physical (`scope=physical`) |
| --- | --- | --- | --- |
| Kernel interfaces K1–K3 | Allocation, vmap and attribute tables with fake page tables; module file lifecycle (open, dup, `SCM_RIGHTS`, exit); fault-backed mappings and zap with a fake module; character-device routing; sysfs link layout | A fixture module exercising each export on all ten profiles (as `module-loader` does today) | — |
| Compatibility layer | Host builds of the layer against fake kernel services: lists, kref, idr/xarray, ww_mutex deadlock-avoidance cases, work queues, timers, RCU grace periods, `request_firmware` paths | Loaded as a module with a self-test entry on all ten profiles | — |
| dma-buf/fence/sync_file (reimplemented or BSD) | Behaviour tests written from the documented contract: signalling order, callbacks, timeline points, chain and array composition, merge, `poll`; run under ASan/UBSan | Through virtio-gpu (G3) | Through xe |
| DRM core (imported) | Compiles on all ten profiles; ioctl table and GEM handle lifetime tests with a fake driver | Through virtio-gpu | Through xe |
| virtio-gpu DRM driver | A host-side virtio-gpu device model that answers control-queue commands (capsets, resources, fences) | QEMU `virtio-gpu-gl-*`: probe, capsets, execbuffer fences, PRIME round trips (G3), Mesa gates (G4–G6) | — |
| xe | PCI ID and firmware selection tables; GuC CSS header parsing on synthetic blobs; uAPI layout tests (LP64) | None: QEMU has no Intel GPU | Gates X0–X3 |
| Licence scan | Runs in the import step and in CI; a failure blocks | — | — |

Upstream kunit tests are not imported: they are "GPL-2.0 AND MIT". Our
tests are written against the uAPI and the documented contracts.

## SysToolchain QEMU requirement

Today's pinned QEMU 10.2.0 (`systoolchain-0.1.0`) has `virtio-gpu-device`
and `virtio-gpu-pci` on all ten system emulators, no `-gl` devices, and the
`sdl` and `none` displays only. For G3–G6 SysToolchain needs:

- `--enable-opengl` (libepoxy), and `--enable-virglrenderer` against
  virglrenderer ≥ 1.0.0 built with `-Dvenus=true`. Use ≥ 1.3.0 for DRM
  native contexts, which also need QEMU ≥ 11.0.
- QEMU ≥ 9.2 for `venus=on` (with `blob=true` and `hostmem=`; QEMU refuses
  Venus without both), so the existing 10.2.0 is enough for Venus. Mesa's
  `venus.rst` asks for QEMU ≥ 11.0 with `-accel kvm,honor-guest-pat=on`
  on Intel MTL-class or xe hosts.
- A GL display usable without a desktop: `egl-headless` needs a DRM render
  node on the host, which WSL2 lacks (probe), so CI on WSL2-like hosts needs
  `gtk,gl=on` (or `sdl,gl=on`) under Xvfb, or a `dbus` display. Ship
  `egl-headless` and `gtk` both.
- For Venus, a host Vulkan driver with external memory. This host has none
  for its real GPUs (no Dozen ICD; lavapipe only), so Venus gates need a
  Linux host with a GPU, or lavapipe as the host driver if it proves enough.
- Dynamic linking of epoxy and virglrenderer, as GLib, Pixman and SDL2
  already are; record the runtime packages for CI.

SysToolchain is not changed by this plan.

## Probe: virgl on this host (done)

Setup:

- The approved pinned Linux kernel, Debian 12 `linux-image-6.1.0-50-amd64`
  6.1.176-1 (the .deb verified by SHA-256 as pinned by
  `scripts/test_ext4_linux_roundtrip.py`).
- Its `drm`, `drm_kms_helper`, `drm_shmem_helper`, `virtio_dma_buf` and
  `virtio-gpu` modules.
- A static probe PID 1.
- The host's Ubuntu QEMU 8.2.2 (TCG; `/dev/kvm` is not accessible to this
  user), with `-device virtio-gpu-gl-pci`.

| Display | Result |
| --- | --- |
| `egl-headless` | Refused: "egl: no drm render node available" (no `/dev/dri` on WSL2) |
| `sdl,gl=on` (offscreen, X11, X11+EGL, Wayland) | QEMU aborted in `epoxy_get_proc_address` (no current GL context) once the guest loaded virtio-gpu |
| `gtk,gl=on` (WSLg) | **virgl works.** The guest's kernel log shows `features: +virgl +edid -resource_blob -host_visible`, `-context_init`, capsets 1 and 2. `GETPARAM 3D_FEATURES=1`, supported capsets 0x6. The VIRGL2 caps renderer string is `LLVMPIPE (LLVM 20.1.2, 256 bits)` |
| `gtk,gl=on`, `GALLIUM_DRIVER=d3d12` | virgl on the real GPU through D3D12: renderer `D3D12 (Intel(R) Graphics)` |
| same, `MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA` | Renderer `D3D12 (NVIDIA GeForce RTX 5090)` |

Not probed:

- **Venus.** QEMU 8.2 has no `venus` property (added in 9.2), and the host
  has no Vulkan ICD for its GPUs.
- **Blob and host-visible resources** (both `-` above). The `gtk` runs open
  a window on the WSLg desktop for their duration.

## Evidence

All of it is under ObfuscationEvidence
`receipts/ObfuscationKernel@92d4885/docs/graphics-plan/`, committed locally
and not pushed:

- `virgl-probe/`: `receipt.json` (host versions, the pinned kernel and
  initrd hashes, every run and its result), the probe init source, the
  initramfs builder and the QEMU logs.
- `licence-scan/`: `licence_scan.py`, `scan.json` (every file with its SPDX
  value, class, stages and line count, the Linux API headers per stage, the
  configuration), `summary.md`, and `receipt.json` (the Linux 6.18.68
  tarball SHA-256; the `sha256sums.asc` signature was not verified on this
  host).

## Size of the work

| Item | Imported (lines) | Written new (estimate) |
| --- | --- | --- |
| Linux API compatibility layer, DRM subset | — | 25–40k lines of C headers and C++23, measured against FreeBSD LinuxKPI's ~60k for a wider scope (149 headers needed by stage V, 243 by XD) |
| dma-buf, dma-fence (array, chain, unwrap), sync_file | 0 (or ~3–4k BSD from drm-kmod, adapted) | ~3–4k clean room otherwise |
| Other excluded files (stage V: shmem helper, managed, sysfs, writeback, `drm_device.h`; stage X: pt_walk, vsec; stage XD: ACPI, trace and DSI headers) | — | ~3–5k (traces become empty macros; vsec a stub) |
| virtio-gpu stage (V) | 89k (6.6k of them the virtio-gpu driver itself, 6.3k after the excluded files) | |
| xe render stage (X) | +134k | |
| xe display stage (XD) | +183k | |
| Kernel interfaces K1–K4 | — | 15–25k in the kernel, plus tests; K4's UEFI path and K2's driver-backed mappings are the large parts |
| Fallback: own Xe driver from PRMs | — | 150–300k, with no upstream validation |

The import route trades about 400k lines we do not write for 45–75k we do.
The written lines are infrastructure that every later Linux driver port
(network, storage, other GPUs) reuses.
