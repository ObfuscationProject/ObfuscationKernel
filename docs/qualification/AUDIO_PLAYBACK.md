# Playback interface and character node

The [subsystem contract](../modules/audio.md) covers the single output,
stream state machine, file operations and session handover. This slice
stops at the kernel SDK. It supplies no hardware driver or user program.

## Hosted checks

- `python3 -B scripts/test_audio.py` checks C layout, hosted module client
  declarations under ten profile selections, counted attachment, fake
  completions, file lifetime, copy faults, poll races and randomized
  stream and file histories. Profile selection alone uses the host ABI.
  `scripts/test_run_queues.py` checks the one-turn refill preference and
  its fairness bound.
- `scripts/test_devfs_terminals.py` covers checked device ownership.
  `scripts/test_module_files.py` includes runtime dispatch, poll, epoll,
  filesystem-hook attachment before init lookup, edge-triggered drain,
  last owner close with a parked poll, exec retirement, inherited and passed
  files, exit, desktop transitions and shutdown.
  `scripts/test_irq_wait_time.py` models concurrent event accounting, pending
  events and the consumer IPI.
- `python3 -B tests/host/test_native_signal_export.py` checks SDK rejection
  and the emitted manifest with fixture inputs. The archive model is
  `python3 -B tests/host/sdk_boot_archive_receipt_tests.py --exporter tools/export_sdk.py`.

## Coordinated merge

Raise the native module ABI once for the combined exported header changes.
The starting value here is 103. Keep audio version 1 distinct from the
global UAPI and manifest schema. Update these together.

1. Change `kernel_module_abi_version` in `include/ok/core/module.hpp` and
   the matching `*_module_abi` values in these headers under `include/ok/`.
   - `fs/ext4_directory_create_sdk_profile.hpp`, `fs/ext4_mounted_common_profile.hpp`
   - `net/native_{tcp,udp}_sdk_profile.hpp`, `sched/unix_pathname_sdk_profile.hpp`
   - `user/native_{console_control,group_signal,job_control,metadata,pty,sessions,tty}_profile.hpp`
   - `user/native_{futex_requeue,futex_wake_operation,shared_files}_sdk_profile.hpp`
2. Update `tools/export_sdk.py` validation and manifest generation, the
   module roadmap check, hosted SDK fixtures and compile assertions, and
   the current generation in the module documentation.
3. In the paired ObfuscationOS worktree update `tools/kernel_sdk.py` and
   matching declarations. Require `native_audio_profile=ok.audio.playback.v1`
   and validate header hashes. Reject stale and mismatched exports. Rebuild
   consumers and modules with the matched architecture, mode and compiler.
   Consume the SDK without embedding kernel sources.

Keep all four event sources when integrating the scheduler. Preserve
per-CPU accounting and the pending-bit exchange before the driven check.
Keep the scheduler's return-work publication before the remote wake and
the audio busy-gate retry in CPU 0's work decision. Preserve the local
fairness bound on refill preference. Polled playback relies on bounded
idle maintenance wakes. Add a playback deadline if that bound increases
or goes away.

## Target and guest checks

Build and boot the standalone kernel without a driver on i386, x86_64,
aarch64, arm32, rv64, rv32, loongarch64, mips, mips64 and ppc. Expect no
audio node. Run the debug `audio/playback-model` point. Check target C and
C++ layouts, absence of new 64-bit atomic helpers, stack use, native-endian
control records and unchanged S16LE bytes on big-endian guests. Export each
SDK and separately boot its OS consumer.

For a later optional module, budget one of 16 module slots and one of 32
device publications. Attach before the module code synchronization check.
Check node permissions, service ownership and silence before admission.
Check consumption racing refill, DRAIN and STOP, including devices without
XRUN events. Exercise edge-triggered status, mixer close with a parked
poll, exec with a retained descriptor, exit, lock at the beginning of
SS_LOCKING, user switch, logout, rescue while inactive, loss and shutdown.
Verify fresh generations and empty buffers on re-entry.
Check the optional audio field of `OK_IRQ_EVENTS` against actual line
delivery and polling. Measure latency and residual sound separately.
Hosted models cannot qualify DMA, hardware interrupts or audible output.
Store qualification receipts only in ObfuscationEvidence.
