# Native child event checks

The [contract](../modules/process-resources.md#native-child-events) uses the
same wait4 probe and any-child wake as ordinary collection. The UAPI 0.21.0
header adds a scalar call on every profile. The module ABI change and paired
OS SDK consumption belong to integration.

## Hosted model

`scripts/test_native_poll.py` exercises the native dispatcher and scheduler
with a mock clock and user copies. A clock callback publishes a child exit
between the initial readiness check and channel registration. The call must
return immediately and leave no pending poll. Other cases cover an ordinary
parent, PID 1 adoption of a zombie and a live orphan, stop and continue,
competing collection, multiple descriptors, a pipe, deadline races, resource
exhaustion, locked retry, ownership, teardown and native procfs enumeration.
`scripts/test_static_dispatch.py` checks the serialized syscall row for all ten
profile selections. The kernel roadmap checks the number and fork omission.

## Guest checks for integration

- Build and boot each profile, export the SDK and build the paired OS against
  it. Check the C header, the native return value and the six reserved words.
- Poll a control pipe and the event fd with no child, then with a live child.
  Check control-only, exit-only and simultaneous readiness, zero timeout,
  finite expiry and an indefinite wait. Verify that no observer process or
  periodic child retry is needed. Reap twice after one exit and expect the
  second call to find no status.
- Repeat with a stopped and resumed child, a signalled exit, and adoption of
  both a zombie and a running child. Verify the wait status and the shutdown
  [procfs sweep](../modules/procfs.md#native-shutdown-enumeration).
- On SMP profiles put the parent and child on different CPUs. Race exit,
  pipe traffic and expiry against poll entry, then race two collectors.
  Check for stranded waits, duplicate results, unexpected poll audit counts
  and lock violations. Exercise fork, exec, close and owner exit under load.
