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
  their charge, after the buffer is gone. Both programs and the compositor
  start mappings at the exact opaque offset returned to them. Each offset is
  page aligned and fits in 32 bits even as a byte count. Adjacent offsets can
  name different pictures regardless of their lengths.
- **Events.** Most are kept in the window they are about: the newest size, a
  wish to close, a released buffer, where the pointer is, how far the wheel
  turned. A newer one updates an unread one in place. Keys, buttons
  and the focus are a history: they wait in a queue of 256 per connection, in
  their order. When it is full the program reads what is there and then
  `SYNC_LOST`. Overflow cancels the connection's press ownership, grabs and
  permission to act on a press. Physical codes stay down until release so
  repeats and unmatched releases are ignored. Recovery retains only the
  desktop's lock modifiers. Destroying a window drops its logical presses
  and queued events immediately and preserves the order of the others.
- **Copying answers.** For an event read or `GET_SCENE`, the node checks the
  destinations before taking anything. It then takes the events or scene once.
  If a thread removes write access during the copy, the call can return
  `EFAULT` and lose only that connection's answer. The node does not restore the
  records or retry. A failed copy of a newly created desktop, window or
  buffer still undoes the creation.
- **No log line** carries a title or an application id.

## Input

The compositor's connection is the holder of the seat lease. While it is
connected, each pass of the seat (`display-input.md`) hands the devices' records
to the service, and `/dev/input` delivers nothing: the compositor cannot read
keys. When the lease ends, by the rescue chord too, its connection ends (`ENXIO`,
`POLLHUP`) and every held key and button is released to its window. Without a
compositor nothing changes for `/dev/input`. Raw reads and readiness follow
the connection immediately, including between seat passes. The seat removes
each batch only when the service accepts it under the window lock. If the
compositor has left, the raw reader can still take the records.

- **Who gets it.** Only the shown desktop. Keys go to the window with the focus,
  the pointer to the uppermost window under it. From the first button's press to
  the last one's release the pointer belongs to the window it was pressed in.
  A release always goes where its press went, even after the focus moved or the
  desktop was hidden, unless the recipient was destroyed or lost sync.
  Press serials and modifiers belong to that desktop. Focus events have no
  serial. Each code tracks the devices holding it. Only the first press and
  final release reach the window, including for pointer buttons. Pointer and
  wheel events each keep the time, coordinates and modifiers of their last
  update. Wheel steps accumulate until read.
- **Focus.** A press on a window raises it with its popups and gives it the
  focus; `FOCUS` is told before the press. When the window goes, the next one on
  top has it. A new window takes the focus with its first picture, unless the user
  pressed something after the program made it. In that case it opens right
  behind. An explicitly minimized window stays minimized on first presentation.
  Restoring it with `SET_WINDOW` puts its group behind the focused group.
- **Asking for attention.** `ACT` needs the serial of the newest press, and that
  press must have gone to the same connection. So no program comes to the front,
  or moves its window, by itself. Switching desktops cancels that permission.
  Starting a move or resize also notifies the compositor of the cursor change.
- **The frame.** The compositor draws it and says how large its parts are
  (`SET_SCREEN`); the service knows from that what a press hits. The title bar
  moves the window and stays within reach, an edge or corner resizes, two presses
  on the title within 400 ms maximize, and the three buttons act on the release if
  the pointer is still on them. Only complete buttons count, from the right
  in close, maximize, minimize order. While a left or top edge is dragged,
  the opposite edge stays in place whatever size the program's next picture has.
- **Popups** close when a press lands outside them or their window loses the
  focus. `DISMISSED` has that press's serial, so a menu's button can tell that the
  same press closed the menu.
- **Clipboard.** One item per desktop, at most 1 MiB, with its media type. The
  kernel keeps a copy, charged to the desktop, so the item outlives its program
  and cannot change under a reader. `SET_CLIPBOARD` needs the newest press, as
  `ACT` does; `GET_CLIPBOARD` is for the program with the focus, which `CLIPBOARD`
  tells of an item it does not know. The node copies out the proposed number
  before replacing or clearing the item. It rechecks the press and the item
  number under the lock. A concurrent replacement wins and the stale writer
  gets `EBUSY`. Content is never written to a log.
- **Lock.** `LOCK` hides the desktop and shows the login screen's in one step.
  Until `UNLOCK` it cannot be shown. Its last picture may stay on the screen for
  a moment; see "The scene".

Key codes are evdev's; turning them into text and repeating them is the
program's (`lib/gui`).

## The scene

The compositor keeps nothing that a window needs. It asks for the scene,
composes it and reports completion. Another compositor can take over at any
time and find every window as it was.

1. `SCENE` is readable when anything it can see has changed.
2. `GET_SCENE` copies the shown desktop as it is at one moment: its visible
   windows from the bottom up with place, state, picture and focus, the pointer
   and its shape, and which parts of each picture changed since the scene before.
   Without room for all windows it fails with `ENOSPC` and takes nothing. Moves
   and a new order are not damage; the compositor compares two scenes for those.
   The node checks both the array and the header for writing. If either check
   fails, damage, frame requests and the cover stay as they were. Once taken,
   the snapshot consumes damage and advances the serial even if a later copy
   faults. The connection keeps up to 22 separate pages for the snapshot.
   Overlapping calls use separate storage. The node fills the whole snapshot
   under the lock and copies it out a page at a time after dropping the lock.
3. It maps a picture at the scene's `offset` read only. A writable mapping
   fails with `EACCES`, as does a later `mprotect` of the whole picture with
   `PROT_WRITE` or `PROT_READ | PROT_WRITE`. A picture's number names no other while
   a mapping of it exists, so mappings can be kept from frame to frame. Only what
   the last scene shows can be mapped, and nothing of a desktop hidden since.
   Each compositor mapping uses a separate view shared by its forked copies.
   On lease loss the node redirects picture faults to one shared read-only
   zero page reserved at startup. It invalidates the old translations and
   waits for them to retire outside the window lock before releasing the
   scene. A fault prepared before invalidation cannot reinstall an old pixel.
   Program mappings keep their access. The ended compositor gets `ENXIO` on
   scene, title, screen and frame requests.
4. `FRAME_DONE` completes the newest scene by serial. Programs whose new
   picture was in it get `FRAME`, the notice to draw the next picture. The
   scene was shown or its turn passed. This does not prove the picture was
   visible, for example if the compositor could not map it. Hidden windows
   stay out of new scenes. Replaced pictures are released on completion.
   Superseding an unfinished scene or substituting black returns the frame
   requests to the windows. A vblank for black produces no `FRAME`.

A title is read apart (`GET_TITLE`), when its number in the scene changes.

After `LOCK`, the manager reads `LOCKED` only when the session has left every
screen. A post-lock scene and `FRAME_DONE` count once every display that might
show the old picture has had a full successful present. A partial update or a
failed flush cannot clear that display's obligation.

`LOCK` returns without waiting. The first pending lock sets a monotonic
deadline one second from acceptance. Overlapping locks keep that deadline.
The service requests black on the first pass at or after the deadline, or
as soon as the compositor connection ends with a picture still on screen.
The seat clears and flushes each active display outside the window lock. The
service checks the lock generation again before publishing `LOCKED`. A failed
flush keeps the request pending for another pass. This also applies if the
connection closed before `LOCK` and the lease is still held. With no compositor
and no remaining image the service can acknowledge immediately. The second
`LOCKED` value is 1 when the kernel blanked an active display, including
during lease release or a later retry.

Blanking requests a fresh `SCENE` even when the compositor already read the
greeter scene and is waiting for vblank. Presents from the old scene show
black until a new `GET_SCENE` succeeds.

## Limits

`ok/uapi/window.h` has the counts. Buffer memory: half of the frames together, a
quarter for one desktop, an eighth kept for the login screen's desktop. One user
other than root may have 128 connections open; the system has 256.

## Locking

One lock, `window` (rank 41), guards the state. Under it no memory is
allocated, cleared or freed, nothing is copied from or to a program and nobody
is woken. It takes `module_files` for file references and samples the clock
for `LOCK`. One pass collects references for all pending wakes, at most one
per connection. The node wakes that batch outside the lock. Later changes
belong to the calls that made them. Creating a buffer charges it
under the lock, finds and clears its pages without it, and attaches it under the
lock again, so a large buffer does not hold up other programs. The design's one
lock per desktop waits for a measurement that asks for it.

## Tests

- Model: `scripts/test_window_service.py`. Every rule and limit above; 20 random
  request sequences, each step checked against the counts, charges and links, and
  against a scene the test derives by itself: nothing on the screen may change
  without `SCENE`; the node over the real file table and page runs, including
  memory that runs out inside a buffer; the seat's input handed over and taken
  back, two fake screens with failed flushes, late copy faults and a mapping
  table with a recording backend for fork and revocation. Scene tests
  fragment free memory and take another scene during copy. Five threads use
  the real lock while desktops end under their programs and the compositor.
  `--sanitize` adds the address, undefined behaviour and thread sanitizers.
- Guest: the ObfuscationOS window probe, on the ten profiles.
