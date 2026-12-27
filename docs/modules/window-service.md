# Window service

`/dev/windows` gives user programs desktops, windows and window buffers. It is
the kernel's part of the native desktop, as `win32k.sys` is on Windows; the
design and its later steps are in ObfuscationOS,
`docs/plans/NATIVE_WINDOWS.md`. It is not the rescue GUI of `src/gui`.

Here are desktops, windows, buffers and their events (step 1), input, focus,
move and resize, the clipboard and the lock (step 2), and what the compositor
composes from (step 3). The compositor itself is a program of ObfuscationOS.

| File | |
| --- | --- |
| `ok/uapi/window.h` | The records, requests, limits and errors |
| `ok/window/service.hpp`, `src/window/service.cpp` | The state, without memory, users' addresses or processes |
| `ok/window/input.hpp` | From a device's records to the pointer and the keys |
| `ok/window/node.hpp`, `src/window/node.cpp` | The node: memory, copies, wakes, mappings |

## The node

The node is a character device (10, 243) of the module file table
(`module-files.md`) that the kernel owns itself. Both personalities, `poll`,
`epoll`, `fork`, descriptor passing and process exit therefore work as for a
driver's node, and no path of the kernel needed a new case.
`start_service` publishes it before the first user program.

An open is a connection. A mapping holds a reference on the file, as on Linux,
so the connection lasts through the last descriptor and the last mapping.
If a fault is still running when a sibling unmaps the buffer, the mapping
keeps the file and buffer alive until the fault finishes (`module-files.md`).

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
  it, or while the compositor's scene shows it. A mapping keeps the pages, and
  their charge, after the buffer is gone.
- **Events.** Most are kept in the window they are about: the newest size, a
  wish to close, a released buffer, where the pointer is, how far the wheel
  turned. A newer one replaces an unread one, and none can be lost. Keys, buttons
  and the focus are a history: they wait in a queue of 256 per connection, in
  their order. When it is full the program reads what is there and then
  `SYNC_LOST`, after which no key or button counts as held.
- **A refused request changes nothing.** When the answer cannot be written to
  the caller, what the request made is taken back.
- **No log line** carries a title or an application id.

## Input

The compositor's connection is the holder of the seat lease. While it is
connected, each pass of the seat (`display-input.md`) hands the devices' records
to the service, and `/dev/input` delivers nothing: the compositor cannot read
keys. When the lease ends, by the rescue chord too, its connection ends (`ENXIO`,
`POLLHUP`) and every held key and button is released to its window. Without a
compositor nothing changes for `/dev/input`.

- **Who gets it.** Only the shown desktop. Keys go to the window with the focus,
  the pointer to the uppermost window under it. From the first button's press to
  the last one's release the pointer belongs to the window it was pressed in.
  A release always goes where its press went, even after the focus moved or the
  desktop was hidden, and a hidden desktop learns nothing else.
- **Focus.** A press on a window raises it with its popups and gives it the
  focus; `FOCUS` is told before the press. When the window goes, the next one on
  top has it. A new window takes the focus with its first picture, unless the user
  pressed something after the program made it; then it opens right behind.
- **Asking for attention.** `ACT` needs the serial of the newest press, and that
  press must have gone to the same connection. So no program comes to the front,
  or moves its window, by itself.
- **The frame.** The compositor draws it and says how large its parts are
  (`SET_SCREEN`); the service knows from that what a press hits. The title bar
  moves the window and stays within reach, an edge or corner resizes, two presses
  on the title within 400 ms maximize, and the three buttons act on the release if
  the pointer is still on them. While a left or top edge is dragged, the opposite
  edge stays in place whatever size the program's next picture has.
- **Popups** close when a press lands outside them or their window loses the
  focus. `DISMISSED` has that press's serial, so a menu's button can tell that the
  same press closed the menu.
- **Clipboard.** One item per desktop, at most 1 MiB, with its media type. The
  kernel keeps a copy, charged to the desktop, so the item outlives its program
  and cannot change under a reader. `SET_CLIPBOARD` needs the newest press, as
  `ACT` does; `GET_CLIPBOARD` is for the program with the focus, which `CLIPBOARD`
  tells of an item it does not know. Content is never written to a log.
- **Lock.** `LOCK` hides the desktop and shows the login screen's in one step.
  Until `UNLOCK` it cannot be shown. Its last picture may stay on the screen for
  a moment; see "The scene".

Key codes are evdev's; turning them into text and repeating them is the
program's (`lib/gui`).

## The scene

The compositor keeps nothing that a window needs. It asks for the scene,
composes it, and says when it is on the screen, so another compositor can take
over at any time and finds every window as it was.

1. `SCENE` is readable when anything it can see has changed.
2. `GET_SCENE` copies the shown desktop as it is at one moment: its visible
   windows from the bottom up with place, state, picture and focus, the pointer
   and its shape, and which parts of each picture changed since the scene before.
   Without room for all windows it fails with `ENOSPC` and takes nothing. Moves
   and a new order are not damage; the compositor compares two scenes for those.
3. It maps a picture at the scene's `offset` read only. A writable mapping
   fails with `EACCES`, as does a later `mprotect` of the whole picture with
   `PROT_WRITE` or `PROT_READ | PROT_WRITE`. A picture's number names no other while
   a mapping of it exists, so mappings can be kept from frame to frame. Only what
   the last scene shows can be mapped, and nothing of a desktop hidden since.
4. `FRAME_DONE` with the scene's serial says that it is on the screen. Programs
   whose new picture was in it get `FRAME`, the time to draw the next one, and
   those that replaced a picture meanwhile get it back. A hidden window gets no
   `FRAME`, so its program rests.

A title is read apart (`GET_TITLE`), when its number in the scene changes.

After a `LOCK` the manager reads `LOCKED` once the desktop's picture has left the
screen: when a scene read after the `LOCK` is on it, or at once when no
compositor holds the screen. `LOCK` itself does not wait: a request that waits in
place holds its CPU, and the only CPU of a machine is the one the compositor
needs. If no such frame comes within a second, the seat's pass blanks the
screens, and the event says so. From then on every present shows black until the
compositor has read a scene again, because what it had composed was the locked
desktop.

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
  request sequences, each step checked against the counts, charges and links, and
  against a scene the test derives by itself: nothing on the screen may change
  without `SCENE`; the node over the real file table and page runs, including
  memory that runs out inside a buffer; the seat's input handed over and taken
  back, and a screen the kernel blanks; five threads as CPUs with the real lock
  while desktops end under their programs and the compositor. `--sanitize` adds
  the address, undefined behaviour and thread sanitizers.
- Guest: the ObfuscationOS window probe, on the ten profiles.
