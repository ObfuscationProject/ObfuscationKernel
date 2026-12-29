# astra/4-zmem qualification notes

[Memory pressure](../modules/memory-pressure.md) records the original
shortage paths, policy, ownership changes and limits. Keep
`memory_pressure` off by default pending guest and SDK qualification.

## Hosted coverage

- `scripts/test_page_cache.py` exercises second chance, the promise
  shortfall, an allocation with a reserve, busy handoff, dirty and pinned
  exclusions, and an early storage callback. It models no device.
- `scripts/test_memory_pressure.py` builds the runtime VM fixture with
  hosted locks and lock-order checks. The codec tests cover all 4097
  random-prefix lengths in a 4 KiB page, output bounds, repeated periods
  1 through 256, truncated streams and malformed inputs. The VM checks
  corruption, rejected updates, packed aliases across a modeled fork,
  retirement, no-spare expansion, protection, discard, movement, locking,
  pins and queued waits. A deterministic byte model checks 4096 edits and
  touches, with exact tokens and user charges checked along the way.
  Host threads contend for pin versus isolate, and for mm during 600
  scans and 600 writes. The mock backend also injects a pin during
  withdrawal. A compile-time check covers a cleared access bit across
  an unchanged protection. There are no stale hardware translations in
  this model.
- Its separate `--pressure-turn` case runs the controller with four
  process records, a modeled process directory and a captured exit
  request. It checks early write-back, zero reclaim, absence of kills
  without outstanding demand, busy mm deferral, system UID, seat and
  init protection, a single victim, and release on teardown.
- `tests/host/procfs_tests.cpp` checks names, enumeration, adjustment
  parsing and permissions, process reason and the pressure text. The
  guest debug check in `tests/kernel/roadmap/unix_vfs_tests.cpp` reads
  live kernel values. It requires an actual guest to exercise it.

## Merge points

| Lane | Files and contracts to retain |
|---|---|
| astra/4-faultcost | `src/user/runtime/vm.cpp` includes `pressure.inc` and handles unfunded retry, packed retirement, fork, mlock and range edits. `demand.inc` dispatches packed supply before ordinary batches, rearms probes and marks recently resolved pages. `entry.cpp` calls CPU 0 service before SignalHold. `smp.cpp` times the existing cache wait. |
| astra/4-faultcost | `include/ok/arch/execution.hpp` and the five hardware `execution.cpp` files add reference sampling. In `include/ok/user/`, keep `native_mapping_pages.hpp` token transfer, `native_copy_on_write.hpp` intended access and `native_page_pool.hpp` exact isolation. `sched/resources.hpp` carries the scan cursor and try-only gate. The VM model includes the optional checks. |
| astra/4-blockio | `include/ok/memory/frames.hpp` and `src/memory/memory.cpp` set cache goals, second chances, handoff and counters. `include/ok/fs/page_cache.hpp` and `src/fs/page_cache.cpp` track hits, dirty transitions and the checkpoint request. `src/fs/ext4_fs.cpp` bypasses the batch timer only. Keep the active checkpoint ticket and the other lane's device continuation. `src/core/kernel_main.cpp` drains the pending log outside reclaim beside the storage slice. |

No module ABI number changes here. Rebuild consumers from matching
architecture and mode SDKs. The exported layout changes are present even
with the option off.

| Type | Change |
|---|---|
| `arch::execution::PageMapping` | Block ID, sampled rights, lock and age flags, new deferred kind. Any embedded mapping and directory capacity calculation must use the new size. |
| `memory::FrameAllocator::Cache`, `FrameAllocator` | Per-cache goal and second chance, allocator counters and requests. This changes `FilePageCache`, owners that embed it and `MemoryManager`. `PageKind` adds compressed. The 24-byte descriptor stays the same size. |
| `sched::ProcessResources` | OOM policy and victim record, sweep and cursor state, unfunded address. Propagates to embedded process records. `AddressSpaceGate` adds a method only. |
| `fs::ProcSystem`, `ProcProcess`, `ProcSource`, `ProcFileSystem` | System counters and wait samples, process policy, adjustment callback, node kinds and larger system and PID node arrays. |
| `Kernel` | Fixed pending OOM line as well as embedded allocator and process storage. The main loop adds a log drain entry point. |

## Guest and integration checks for the caller

1. Build all ten profiles in both configurations. Boot the standalone
   kernel and consume the corresponding SDK in the paired OS. Check
   the 64, 96 and 128 MiB desktop cases, actual available RAM, kernel
   image growth, table and stack headroom, and interactive latency.
2. Exercise clean cache hits and misses, dirty and submitted data,
   mapping pins, a slow and failed ext4 checkpoint and concurrent
   truncate. Verify bytes after sync and remount. Include RAM files,
   network traffic and a failed oversized mmap or fork.
3. On i386, x86_64, aarch64, arm32, rv64, rv32, loongarch64, mips,
   mips64 and ppc check hot and cold access, protection faults and
   restoration, including an unchanged mprotect between sampling and
   a software AF or A fault. On x86_64, aarch64 and rv64 run siblings on separate
   CPUs during withdrawal and reentry. Include active user copies,
   futex wait and requeue, pins, mlock, COW and eager fork, vfork,
   successful and failed exec, exit, DONTNEED and moving mremap.
   Compare complete data including incompressible pages. Require no
   lock violations, stale accesses, leaked owners or repeated fault loop.
4. Force real backing failure with competing ordinary processes, a
   system UID, the compositor and PID 1. Check the adjustment floor,
   -1000, score and tie break, group SIGKILL, serial output, kernel log
   mirror and the zombie's status before reaping. Check the remaining
   desktop still accepts input. Compare proc counters and overlapping
   cache wait times to actual events. Check recovery above high.

Keep receipts in ObfuscationEvidence.
