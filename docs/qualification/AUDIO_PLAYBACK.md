# Playback interface and character node

The [subsystem contract](../modules/audio.md) covers the single output,
stream state machine, file operations and session handover. This slice
stops at the kernel SDK. It supplies no hardware driver or user program.

## Hosted checks

- `python3 -B scripts/test_audio.py` checks C layout, hosted module client
  declarations under ten profile selections, counted attachment, fake
  completions (including withheld publication), stop flags, idle loss,
  lease timing, ignored late XRUN, deferred reset, drain expiry with a
  frozen or missing clock, coarse RTC and a silent device,
  typed shared IRQ retirement, memory pressure, copy faults, poll races
  and randomized stream and file histories. It limits individual hosted
  node frames to 1 KiB. Profile selection alone uses the host ABI.
  `scripts/test_run_queues.py` checks the one-turn refill preference and
  its fairness bound.
- `scripts/test_devfs_terminals.py` covers checked device ownership.
  `scripts/test_module_files.py` includes runtime dispatch, poll, epoll,
  filesystem-hook attachment before init lookup, edge-triggered drain,
  last owner close with a parked poll, exec retirement, inherited and passed
  files, exit, desktop transitions and shutdown.
  `scripts/test_irq_wait_time.py` models concurrent event accounting, pending
  events, coalesced return work and the consumer IPI.
- `scripts/test_pci_config.py` checks serialized configuration and probe
  rollback. The `--power` arm of `scripts/test_native_shutdown_runtime.py`
  exercises the native loader inventory with model module records, real
  page charges and a mock reset. It covers missing callbacks, failed probe,
  attached and unattached shutdown and missing reset acknowledgement.
- `python3 -B tests/host/test_native_signal_export.py` checks SDK rejection
  and the emitted manifest with fixture inputs. The archive model is
  `python3 -B tests/host/sdk_boot_archive_receipt_tests.py --exporter tools/export_sdk.py`.

## Coordinated merge

The combined SDK advances the released ABI 102 once to 103 with global
UAPI 0.23.0. Playback v1 and manifest schema 1 stay independent. Do not
mix a pre-merge driver with a new kernel. Verify these as one cohort.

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
   Consume the SDK without embedding kernel sources. Check hashes for the
   playback, module ABI, PCI configuration, IRQ router and platform headers.
   Compare the rebuilt module's imports with the SDK export table, including
   typed IRQ bind and unbind, PCI read, write and update, and shutdown
   registration. Replace raw IRQ imports in all paired consumers.

Keep all four event sources when integrating the scheduler. Preserve
per-CPU accounting and the pending-bit exchange before the driven check.
Keep the scheduler's return-work publication before the remote wake and
the audio busy-gate retry in CPU 0's work decision. Keep one owner for
`return_work.begin()` before inspecting work. Retain the incoming minimum
of scheduler, module-timer and network deadlines and the bounded maintenance
wake for polled playback. Preserve normal charging and the same-CPU 2 ms refill preference.
Keep retirement on last owner close and committed exec.

Carry the native inventory into the merged producer sequence exactly once.
Every live module must register, even without an attached consumer. Run
playback shutdown before the module callbacks. Keep source-specific IRQ
masking, bounded removal, the locked bound-line query and the audio gate.
Preserve the PCI service's shared lock and both halves of saved BARs.
The paired transport must retain checked four-queue setup and notification,
DMA bus addresses, bounded stalled-clock handling, checked activation and
reset acknowledgement before rollback or DMA reuse.

## Target and guest checks

Build and boot the standalone kernel without a driver on i386, x86_64,
aarch64, arm32, rv64, rv32, loongarch64, mips, mips64 and ppc. Expect no
audio node. Run the debug `audio/playback-model` point. Check target C and
C++ layouts, absence of new 64-bit atomic helpers, stack use, native-endian
control records and unchanged S16LE bytes on big-endian guests. Export each
SDK and separately boot its OS consumer.

For the optional module, budget one of 16 module slots and one of 32
device publications. Check actual coherent storage and rounded page charges
at probe and after reset. Check a networked desktop without the module
and a genuine hardware discovery miss with the module present. Attach
before the module code synchronization check.
Check node permissions, service ownership and silence before admission.
Exercise PCI, MMIO and forced polling. Delay publication across refill,
DRAIN, STOP and RELEASE. Leave XRUN negotiation disabled. Inject a late
underrun through STOP and after the next START. Check that only published
TX exhaustion causes recovery. With outstanding TX and no notification,
freeze or disable monotonic time after DRAIN. Verify RTC fallback,
error wake and reset, then test a final published completion at expiry.
Check that ordinary IRQ-driven playback needs no timeout recovery.
Verify the lower bound,
fresh exact PREPARE, lost interrupts, duplicate responses and shared-line
retirement. Test committed guest shutdown with active playback, an
unattached device, failed probe and unacknowledged reset. Verify the
retained DMA charge and refusal of a clean action on failed quiescence.
Exercise edge-triggered status, mixer close with a parked poll, exec with
a retained descriptor, exit, lock at the beginning of
SS_LOCKING, user switch, logout, rescue while inactive, loss and shutdown.
Verify fresh generations and empty buffers on re-entry.
Use lock diagnostics for SMP close, exec, revocation and drain races.
Check function-specific queue acknowledgements independently of watchdog
recovery. Shared-line counts and `OK_IRQ_EVENTS` alone cannot attribute
delivery to sound. Measure latency and residual sound separately.
Hosted models cannot qualify DMA, hardware interrupts or audible output.
Store qualification receipts only in ObfuscationEvidence.
