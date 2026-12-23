# Window service

`/dev/windows` gives user programs desktops, windows and window buffers. It is
the kernel's part of the native desktop, as `win32k.sys` is on Windows; the
design and its later steps are in ObfuscationOS,
`docs/plans/NATIVE_WINDOWS.md`. It is not the rescue GUI of `src/gui`.

Step 1 is here: desktops, windows, buffers and their events. Not yet: input,
focus, move and resize, clipboard and lock (step 2), and the compositor
(step 3), so a presented buffer reaches no screen.

| File | |
| --- | --- |
| `ok/uapi/window.h` | The records, requests, limits and errors |
| `ok/window/service.hpp`, `src/window/service.cpp` | The state, without memory, users' addresses or processes |
| `ok/window/node.hpp`, `src/window/node.cpp` | The node: memory, copies, wakes, mappings |

## The node

The node is a character device (10, 243) of the module file table
(`module-files.md`) that the kernel owns itself. Both personalities, `poll`,
`epoll`, `fork`, descriptor passing and process exit therefore work as for a
driver's node, and no path of the kernel needed a new case.
`start_service` publishes it before the first user program.

An open is a connection. A mapping holds a reference on the file, as on Linux,
so the connection ends when its last descriptor is closed *and* its buffers are
unmapped; at process exit both happen.

Mode 0666: anyone may open it. What a connection may do depends on the role it
takes, and the kernel decides that from the caller's effective uid.

## Rules

- **Desktops.** Only the manager (root, one at a time) makes, ends and shows
  them. They outlive it. A program joins one only with that desktop's uid, and
  no request names a window or buffer of another connection.
- **Stacking.** A new toplevel goes on top. A popup goes above its toplevel's
  other popups and leaves with its parent.
- **Buffers.** The kernel allocates and clears the pages, so no program sees
  another's picture and nobody can shorten a buffer that is being read. A
  presented buffer cannot be presented or destroyed until the next one replaces
  it. A mapping keeps the pages, and their charge, after the buffer is gone.
- **Events.** An event is kept in the window it is about: the newest size, a
  wish to close, a released buffer. A second `CONFIGURE` replaces an unread one.
  Nothing can be lost and there is no queue to fill. Keys will need one (step 2).
- **A refused request changes nothing.** When the answer cannot be written to
  the caller, what the request made is taken back.
- **No log line** carries a title or an application id.

## Limits

`ok/uapi/window.h` has the counts. Buffer memory: half of the frames together, a
quarter for one desktop, an eighth kept for the login screen's desktop. One user
other than root may have 128 connections open; the system has 256.

## Locking

One lock, `window` (rank 41), guards the state. Under it no memory is
allocated, cleared or freed, nothing is copied from or to a program and nobody
is woken; the only lock inside is `module_files`. Creating a buffer charges it
under the lock, finds and clears its pages without it, and attaches it under the
lock again, so a large buffer does not hold up other programs. The design's one
lock per desktop waits for a measurement that asks for it.

## Tests

- Model: `scripts/test_window_service.py`. Every rule and limit above; 20 random
  request sequences, each step checked against the counts, charges and links;
  the node over the real file table and page runs, including memory that runs
  out inside a buffer; four threads as CPUs with the real lock while desktops
  end under their programs. `--sanitize` adds the address, undefined behaviour
  and thread sanitizers.
- Guest: the ObfuscationOS window probe, on the ten profiles.
