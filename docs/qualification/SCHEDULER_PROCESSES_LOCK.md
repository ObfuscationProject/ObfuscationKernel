# Unlocked process scan on ppc and mips64

Superseded: a mapping change now updates the address space in place
(`arch::execution::update_space`), so no signal state follows a new space and
`user::resources_owner` with its test is gone. The rest is the record of the
earlier fix.

Slice of `fix/scheduler-processes-lock`. Debug guests on ppc and mips64
reported `OK_SMP_KERNEL_ASSERT ... site=SchedulerState::processes` and about
150 `bkl_asserts` whenever a Linux program changed its mappings (seen with
the guest `mke2fs` of the OS recovery image, also at kernel main 92d4885).

## Cause

`replace_native_pages` (src/user/runtime/vm.cpp) publishes a new address
space holding only the process's `mm`; a free mmap, munmap, mprotect or brk
runs it without the kernel lock. On ppc (`private_ppc_space_update`, for Linux
processes) and mips64 (`private_n64_space_update`, for every process) it then
moved the private signal state to the new space after finding the process with
`SchedulerState::processes()`, a scan of the process slots that needs the
kernel lock or the task table (`check_lookup`). Each call counted one
`bkl_assert`. The other eight profiles have no such per-space signal state.

## Change

`user::resources_owner` (`src/user/resources_owner.hpp`) answers the caller's
own process from this CPU's slot, which pins it (spec 3.2 (b)), and keeps the
checked scan for any other process. Both update functions use it. This is the
assumption `SyscallOriginTable::commit_space` already makes for the free path
(the caller's own single-threaded process, else the kernel lock). No exported
header changed; module ABI stays 88.

## Tests

- `scripts/test_resources_owner.py` (model, ten profile selections,
  OK_HOSTED_LOCK_MODEL with the kernel lock check armed): 150 lookups of the
  caller's own resources count no `bkl_assert`; a scan of another process
  without the kernel lock is still counted at `SchedulerState::processes`, and
  admitted under the lock.
- Guest (scope=hardware, QEMU 10.2, debug, one vCPU; OS recovery image with the
  guest `mke2fs`, no NIC), in the ObfuscationEvidence receipt: at 92d4885 ppc
  and mips64 report 146 and 150 `bkl_asserts` at `SchedulerState::processes`;
  with this change every `OK_SMP_KERNEL_CHECKS` counter is 0, with
  `lock_violations=0` and no `OK_SMP_KERNEL_ASSERT`.
