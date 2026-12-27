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
| `ok/window/service.hpp`, `src/window/service.cpp` | State, indexes and owner accounting without allocation or user copies |
| `ok/window/input.hpp` | From a device's records to the pointer and the keys |
| `ok/window/node.hpp`, `src/window/node.cpp` | The node: memory, copies, wakes, mappings |

## The node

The node is a character device (10, 243) of the module file table
(`module-files.md`) that the kernel owns itself. Both personalities, `poll`,
`epoll`, `fork`, descriptor passing and process exit therefore work as for a
driver's node. Mapping admission reserves slots for compositor picture views.
`start_service` publishes it before the first user program.

An open is a connection. A mapping holds a reference on the file, as on Linux,
so the connection lasts through the last descriptor and the last mapping.
A waiting poll or epoll holds the original description across close and
descriptor reuse. It links the file's generation and slot to the caller's
thread ticket, including when a native poll also watches child exits.
The window lock protects mutable state. The service takes file references
under it and sends wakes after dropping it, outside RCU read sections.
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
  their order. Short reads resume a pass through window state, the history
  present at its start, the clipboard, then pointer and wheel updates.
  A refilled field waits for the next pass. Each pass preserves focus before
  press, dismissal before its click and queued history before `SYNC_LOST`.
  History queued meanwhile starts the next pass at once, so no pointer place
  comes before the older button that it follows.
  When it is full the program reads what is there and then
  `SYNC_LOST`. Overflow cancels the connection's press ownership, grabs and
  pending title clicks and permission to act on a press, even if the
  focus event itself overflowed. Physical codes stay down until release so
  repeats and unmatched releases are ignored. Recovery retains only the
  desktop's lock modifiers. Destroying a window drops its logical presses
  and queued events immediately and preserves the order of the others.
  A frame press owns the whole button sequence even when it starts no drag.
  Destroying its window frees the pointer without sending a client a release
  for a press it never saw.
- **Copying answers.** For an event read or `GET_SCENE`, the node checks the
  destinations before taking anything. It then takes the events or scene once.
  If a thread removes write access during the copy, the call can return
  `EFAULT` and lose only that connection's answer. The node does not restore the
  records. A lost scene answer requests a fresh scene. On a failed desktop
  or window reply the node requests destruction. A new buffer stays private
  until the reply succeeds. A failed reply cancels the slot and charge.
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
compositor has left, the raw reader can still take the records. Both paths
merge queue heads by timestamp, breaking ties by device number and keeping
each device's order. Loss immediately clears that device's queue and counts
its unread records as dropped. At the loss timestamp the service resets
the decoder and releases the device's held codes before processing later
input.
A shared key or button stays down until the last device releases it or
reports loss. A desktop change discards unfinished relative movement and
wheel reports through the next SYN, including a switch away and back. Key and
button releases and absolute places still go through. A release that the user
did not make carries `OK_WINDOW_RELEASE_CANCELLED`: its device was lost, the
compositor left, or the desktop was hidden while the button was down. It ends
the press in its order among the other events and is not a click. Losing the last button cancels the grab without clicking a
frame button. A move, a resize or a press on a frame button also ends when
the device that began it is lost, whatever other devices hold.

- **Who gets it.** Only the shown desktop. Keys go to the window with the focus,
  the pointer to the uppermost window under it. From the first button's press to
  the last one's release the pointer belongs to the window it was pressed in.
  A release always goes where its press went, even after the focus moved or the
  desktop was hidden, unless the recipient was destroyed or lost sync.
  Switching ends the grab even on an immediate return with buttons held.
  Press serials and modifiers belong to that desktop. Focus events have no
  serial. Each code tracks the devices holding it. Only the first press and
  final release reach the window, including for pointer buttons. Pointer and
  wheel events each keep the time, coordinates and modifiers of their last
  update. Screen and window geometry changes also report any change in
  relative coordinates or inside state, including during a content grab.
  Wheel steps accumulate until read.
- **Focus.** A press on a window raises it with its popups and gives it the
  focus; `FOCUS` is told before the press. When the window goes, the next one on
  top has it. A new window takes the focus with its first picture, unless the user
  pressed something after the program made it. In that case it opens right
  behind, even when the first picture arrives on a hidden desktop.
  An explicitly minimized window stays minimized on first presentation.
  Restoring it with `SET_WINDOW` puts its group behind the focused group.
- **Asking for attention.** `ACT` needs the serial of the newest press, and that
  press must have gone to the same connection. So no program comes to the front,
  or moves its window, by itself. Switching desktops cancels that permission.
  Destroying the popup that started a parent drag ends the drag.
  Starting a move or resize also notifies the compositor of the cursor change.
- **The frame.** The compositor draws it and says how large its parts are
  (`SET_SCREEN`); the service knows from that what a press hits. The title bar
  moves the window. Moves and accepted size changes keep up to 48 pixels
  of title within reach beside the three button cells. A narrow title
  can consist entirely of buttons. An edge or corner resizes, two presses
  on the title within 400 ms maximize, and the three buttons act on the release if
  the pointer is still on them. Only complete buttons count, from the right
  in close, maximize, minimize order. While a left or top edge is dragged,
  the opposite edge stays in place until the resize configure is answered
  or another size supersedes it. Release alone leaves an outstanding answer anchored.
  Each further resize motion that changes the size sets a new anchor.
- **Popups** close when a press lands outside them or their window loses the
  focus. `DISMISSED` carries the outside press serial, or zero when no
  press caused the dismissal.
- **Clipboard.** One item per desktop, at most 1 MiB, with its media type. The
  kernel keeps a copy, charged to the desktop, so the item outlives its program
  and cannot change under a reader. `SET_CLIPBOARD` needs the newest press, as
  `ACT` does; `GET_CLIPBOARD` is for the program with the focus, which `CLIPBOARD`
  tells of an item it does not know. The offer ends with the focus, read or
  not. Regaining focus offers the current item again until the program has
  got it with `GET_CLIPBOARD`, unless it set the item itself. The node copies out the proposed number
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

1. `SCENE` is readable when visible state changes or a frame or cover
   requires work. Delivering ordinary keys alone, changing hidden desktops
   or replacing a minimized picture does not request a scene.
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
   After the final header store it checks the connection, serial and cover
   generation under the lock. Only a complete, current answer can lift the
   cover and qualify a scene for lock completion. A failed or stale copy
   requests another `SCENE` without restoring consumed damage. A failed copy
   of the current scene also releases its pictures and returns its frame requests.
3. It maps a picture at the scene's `offset` read only. A writable mapping
   fails with `EACCES`, as does a later `mprotect` of the whole picture with
   `PROT_WRITE` or `PROT_READ | PROT_WRITE`. A picture's number names no other while
   a mapping of it exists, so mappings can be kept from frame to frame. Only what
   the last scene shows can be mapped, and nothing of a desktop hidden since.
   Each compositor mapping uses a separate view shared by its forked copies.
   On lease loss the node redirects picture faults to one shared read-only
   zero page reserved at startup. It invalidates the old translations of all
   pictures in one traversal of the mapping table (`zap_file`) and waits for them to retire outside the window lock before releasing the
   scene. A fault prepared before invalidation cannot reinstall an old pixel.
   Program mappings keep their access. The ended compositor gets `ENXIO` on
   scene, title, screen and frame requests.
4. `FRAME_DONE` completes the newest scene by serial. It returns `EAGAIN`
   while that scene is being copied, even if the serial is already visible
   to another thread. Only the matching copy can finish delivery. Repeating
   completion cannot send a second `FRAME`. Programs whose new
   picture was in it get `FRAME`, the notice to draw the next picture. The
   scene was shown or its turn passed. This does not prove the picture was
   visible, for example if the compositor could not map it. Hidden windows
   stay out of new scenes. Replaced pictures are released on completion.
   Superseding an unfinished scene returns the frame requests to the windows.
   A black substitute belongs to the current serial even during copy. A full
   successful presentation on that display can replace it. If black remains
   at completion, the service returns the requests and asks for another
   `SCENE`. A vblank for black produces no `FRAME`.

A title is read apart (`GET_TITLE`), when its number in the scene changes.

## Lock and display transitions

`LOCK` hides the desktop immediately. The first lock waiting for the current
lease sets a one-second deadline. Overlapping locks keep that deadline.
The compositor passes the `GET_SCENE` serial in the former reserved word
of display `PRESENT`. The service rejects a missing or superseded serial
with `EAGAIN` before copying pixels. While covered it substitutes black.
A fresh scene and `FRAME_DONE` can satisfy the lock once every exposed
display has had a full successful present of that same scene. A partial update or failed flush
leaves the display outstanding.

| State | Trigger | Result |
| --- | --- | --- |
| Open or covered | Watchdog deadline, or no compositor with an exposed image | Start blanking the current lease. |
| Open | Compositor closes with no exposed image | Enter covered without a flush. |
| Blanking | Failed flush | Keep substituting black. Retry only the displays still outstanding for this generation. |
| Blanking | Generation changes | Discard earlier confirmations and clear all active displays for the new generation. |
| Blanking | All current scanouts cleared for the same generation | Enter covered, advance the generation and request a fresh scene. |
| Covered | Present or incomplete, stale or failed scene copy | Keep showing black. A failed or stale copy requests a new scene. |
| Covered | Current scene copied out in full | Open. A copy finishing during blanking cannot open the cover. |
| Any cover state | Lease ends | Open for the successor. Transfer outstanding blanks to the affected locks. |
| Idle scanout | First present | Flush black before activation. On failure stay idle. On success enter active. |
| Active scanout | Lease ends | Start the retirement blank. |
| Retirement blank | Flush black | On failure retry this step. On success proceed to deactivate. |
| Deactivating scanout | Driver confirms | Return to idle. On failure retry only deactivation. |

`LOCK`, `UNLOCK`, lease loss and confirmed cover advance the cover generation.
The seat flushes outside the window lock. Only active displays of the current
lease participate in its watchdog. A display activated or switched to a new
mode during retries needs its own blank. Housekeeping retries retirement separately.
A retiring display refuses `PRESENT` and `SET_MODE` with `EAGAIN`. Other
displays can show the new owner's pictures immediately.

Each lock waits for the current image to leave and for the retirement blanks
it depends on. A later lease cannot add displays to a finished lease's lock.
With no compositor or remaining image the manager can read `LOCKED` immediately.
Its second value is 1 if the kernel actually blanked an active display for
the lock, including on a retirement retry. With no display to blank it is 0.
A confirmed blank suffices even if deactivation is still pending.
The next manager gets a `LOCKED` that the last one left unread, and a poll
that began before it connected wakes. `END_DESKTOP` returns `EBUSY` while the lock still awaits a frame or
retirement blank. Retry after `LOCKED`. Ending another desktop has no
effect on the deadline.

## Limits and memory

The native GUI in ObfuscationOS (`lib/gui/native/window.c` and `window.h`)
opens one file per toplevel and has two pictures. A compositor view adds a
third mapping when both program pictures are mapped. The former system table
of 256 mappings held at most 85 such windows, or 64 with three program
buffers and a view, before other mappings and fork copies. The desktop also
admitted only 64 program connections. A failure around 50 alone does not
identify which resource ran out. Check the failed operation and errno.
A program opening one descriptor per window can still hit its file limit.
Starting a new process per window can still fill the process table.

The v1 records, request numbers and offsets are unchanged.
`OK_WINDOW_MAX_CONNECTIONS` now gives the service's limit of 224 programs
per desktop. That constant sizes no wire array. The compositor uses
`OK_WINDOW_MAX_DESKTOP_WINDOWS` for its scene, picture and title arrays.
A desktop still has at most 256 windows, including popups and hidden windows.
The 32-bit window number includes an eight-bit index. Lookups check the
whole number and the connection. Picture and buffer numbers use values
1 through 65,535, so page offsets still fit a 32-bit byte count.

| Admission | Bound | Charge and release |
| --- | --- | --- |
| Connections | 64 per opening PID, 224 per non-root opening UID (formerly 128), 224 programs per desktop (formerly 64) | All roles count on open. A desktop counts a program on connection. The 256 kernel files include the manager and compositor. |
| Windows | 64 per connection, 128 per opening PID, 256 per desktop | One record on creation, returned on destruction, parent removal, desktop end or final file release. |
| Buffer storage | Half of managed RAM less the shared revocation page globally, a quarter per desktop, an eighth reserved within the global allowance for the greeter | Data and table pages count together at every level. One opening PID can hold half a desktop allowance across all its connections. Clipboard storage counts against the desktop and global limits. Mapping lengths cover data only. |
| Module mappings | 1,024 per address space, 2,048 ordinary slots per non-root effective UID, 4,096 ordinary slots system-wide, 256 additional compositor views, eight greeter mappings and eight temporary replacement slots | Charged from reservation through the last fault pin. Split tails and fork copies take ordinary slots. See [module files](module-files.md). |

With 64 MiB of managed RAM, the module page allowance is 8,192 pages.
The shared revocation page leaves 8,191 for storage. Ordinary desktops
can use at most 6,143, leaving 2,048 for the greeter. The global limit
counts both classes. Only ordinary allocations count against the ordinary
ceiling, in either order. Each charge keeps its original class until refund,
even after desktop destruction. A 64 × 48 picture
uses three data pages and one table page. The reserve protects quota.
Physical allocation, record allocation and the other admission limits
can still prevent creation. Even when users fill all ordinary mapping slots,
programs on the greeter desktop share eight slots for direct mappings of
their own buffers. The node checks the desktop at mmap time, so this also
works for a non-root greeter. Old mappings occupy their slots until released.

The two 224 limits leave 32 of the kernel's 256 file slots outside
any one desktop or non-root UID. Several users together can still fill
the kernel file table. The opener's account follows the file through
duplication, passing and fork. A process using connections from two
opening PIDs can therefore hold more than 128 windows.
A mapping charges its own address space for the area. A compositor mapping
can keep the opener's buffer charge even after the program file is gone.
The last buffer reference releases the opener and desktop charges. The
system charge stays until the node frees the pages. Failed buffer reservations,
allocations and buffer reply copies leave no new charge. Old compositor
views occupy their slots until the last pin drops. A service limit
or quota gives `ENOSPC`, a failed allocation or mapping gives `ENOMEM`,
and full process or global file tables give `EMFILE` or `ENFILE`. A short
scene array gives `ENOSPC` without taking the previous scene.

### Storage inventory

Bytes below are hosted x86_64 C++23 `sizeof` values, excluding allocator
headers and page fragmentation. Nested arrays are included in their
enclosing record. Pointer and native word sizes vary by profile. The
page size is 4,096 bytes on all ten. Only the v1 wire sizes are portable.
Together, the service and empty mapping table dropped from 27,504 to
14,528 B in this model. The desktop index and mapping pages are extra
only while allocated.

| Service storage (`ok/window/service.hpp`, `src/window/node.cpp`) | Entries and bytes |
| --- | --- |
| Service | 12,744 B resident, formerly 10,504. Includes nine desktop slots of 160 B (1,440 B), one manager and one compositor pointer. |
| Desktop index | One 4,032 B object per created desktop, freed on desktop end. 256 pointers (2,048 B) and eight 248 B blocks for geometry, visibility, focus and stacking rank. |
| Connection and account | One 7,528 B record per open (formerly 7,424 B), charged as two pages. One 32 B account per distinct opening PID with live charges. No preallocated client array. |
| Ordered and coalesced events | 256 × 28 B = 7,168 B per connection for keys, buttons and focus, plus two 32 B modifier validity masks. Other events are fields in live records. A read stages 16 × 48 B = 768 B. A wake batch holds 256 file pointers (2,048 B). |
| Input | 32 simultaneous press records × 24 B = 768 B. Eight device decoders × 36 B = 288 B. |
| Native windows and surfaces | One 1,024 B record per window (formerly 1,000 B), including two 260 B text records, three buffer pointers (24 B) and 16 × 16 B damage rectangles. A native surface is the presented buffer. No separate surface pool. |
| Buffer records and pictures | Each buffer is 72 B (formerly 64 B), a 128 B slab charge. A compositor view is 16 B, shared on fork. The picture bitmap has 1,024 × 8 B = 8,192 B for 65,535 usable numbers. A full bitmap refuses attachment. The current scene uses 256 picture bucket heads (2,048 B). |
| Buffer pages | At most 8,192 × 8,192 × 4 B = 256 MiB each. For P data pages and W bytes per pointer, allocate T = ceil(P / (4,096 / W)) table pages and T × W bytes for their pointers. At maximum, 128 tables and 1,024 B on 64-bit, 64 tables and 256 B on 32-bit. One shared zero page for revoked views. |
| Clipboard | One item per desktop, at most 1 MiB of data and a 64 B media type. Same page layout as buffers. |
| Scene snapshot | 256 × 336 B = 86,016 B payload. Each connection has 22 page pointers (176 B). The compositor grows its snapshot by one page of 12 records at a time, at most 90,112 B cached. Concurrent copies borrow separate pages. |

| Other bounds | Entries and bytes |
| --- | --- |
| Module mappings (`ok/user/module_mappings.hpp`) | 1,784 B fixed, including 69 directory entries × 24 B with owner and UID summaries. Up to 69 shared pages (276 KiB), each holding 64 areas of 64 B. A pending batch of 16 calls and eight roots is 472 B. A zap collects up to 64 roots in 544 B. A placement pass sorts up to 32 areas in 512 B. Commit indexes the pinned slot directly. |
| Translation cache (`ok/arch/execution_spaces.hpp`) | Where used, 256 × 32 B plus counters = 8,208 B. Eviction causes a refault and frees no area. |
| Module files (`ok/fs/module_file_table.hpp`) | 256 kernel and 128 module slots × 72 B = 27,648 B. One window node uses one of 16 node records (80 B each) and one of eight regions (120 B each). |
| Scheduler (`ok/sched/resources.hpp`, `scheduler.hpp`) | 64 process slots × 19,680 B. Each descriptor table has 64 × 32 B = 2,048 B. The 512 shared open descriptions use 512 × 336 B = 172,032 B. The ordinary VM area limit does not count module mappings. |
| Optional descriptor events (`ok/sched/desktop_objects.hpp`) | 16 epolls × 2,064 B including 64 registrations each, 32 eventfds × 24 B, 64 timerfds × 48 B and 16 signalfds × 24 B. Native windows require none of these. |
| Seat (`ok/display/seat.hpp`) | Eight input queues of 512 × 16 B = 65,536 B total. Four displays each have 16 flips × 16 B and 16 events × 32 B. The 16 display buffers use 72 B each plus up to 8,294,400 B of pixels each. These are scanout buffers. The 64 revocation records use 24 B each. Input drains in batches of 16, up to 16 batches per device per pass. |
| ObfuscationOS window compositor | 256 scene answers × 336 B, two scenes of 256 × 336 B items, 256 × 40 B picture entries and 256 × 40 B title entries plus masks. Damage merges at 24 rectangles (408 B including bounds and count). |
| Rescue GUI (`ok/gui`) | Separate from the native node. 12 surfaces × 518,488 B including 480 × 270 × 4 B of pixels each, one 518,400 B frame and one pending 20 B event. Eight shared buffers × 4,120 B including 4,096 B of data each. Clipboard text has 256 B of room. |
| Rescue diagnostics (`ok/core/kernel.hpp`, `ok/apps/shell.hpp`) | Four vectors of 12 entries each. The shell window, file manager, task manager and close attempt records take 4,536, 176, 3,440 and 6 B respectively, excluding vector counts and padding. |

### Lookup and delivery

For each block of 32 slots the index stores each bit of the four clipped
rectangle edges in a separate word. Comparisons give a mask of hits.
Eight rank bits select the uppermost hit, including when all rectangles
overlap. A second mask selects the next focusable toplevel. Moving a group
updates its own rectangles and shifts ranks with word operations. A press
outside menus visits the live popups. Key releases use the recorded number.
`PRESENT` looks up the window and checks only its three buffers. `GET_SCENE`
still walks stacking order to produce the snapshot. Completion visits only
members of that scene still alive, including pictures replaced since capture.
Destroying a member unlinks it before its storage goes away.

## Locking

One lock, `window` (rank 41), guards the state. Under it no memory is
allocated, cleared or freed, nothing is copied from or to a program and nobody
is woken. It takes `module_files` for file references and samples the clock
for `LOCK`. One pass over the connections with news, each listed once, collects
their file references. The node wakes that batch outside the lock. Later changes
belong to the calls that made them. Creating a window reserves its number
and quota privately. Only after a successful reply and a fresh check of the
desktop and popup parent does the node publish the window and its initial
`CONFIGURE`. A failed reply releases the reservation. Creating a buffer charges it
under the lock and finds and clears its pages without it. The node reserves
a number and slot under the lock and holds a reference during copyout.
Mapping, presentation and destruction reject the pending buffer. The node
then publishes it or cancels it under the lock. If the window disappeared,
the node drops the reply reference without touching a reused number.
The node frees retired data and table pages outside the lock, then takes
it once to refund the batch's system charge. Failed allocations and
cancelled clipboard writes follow the same order. Allocation and disposal
report RCU checkpoints for each data page outside the service lock.

## Tests

- `scripts/test_module_files.py` parks a window client on a mixed poll
  with child events and on epoll. It checks descriptor close during a wait,
  the desktop end wake and removal of both sets of wait links.

- The hosted model in `scripts/test_window_service.py` runs 20 random
  request sequences, each step checked against the counts, charges and links, and
  against a scene the test derives by itself. Nothing on the screen may change
  without `SCENE`. Three devices report in parts and get lost, two displays show
  scenes of any age, reads are short, and the manager and the compositor come
  and go. `LOCKED` may only be told once no display shows an older scene, and
  whoever has something new to read is woken. Before each sequence, the orders
  that went wrong once run with random details. Node tests use the real file table and page runs, including
  memory that runs out inside a buffer, a failed create reply with a sibling
  attempting to use the buffer, and a window closed during copyout. On 64 MiB
  of modeled RAM it fills the ordinary allowance and allocates the full
  greeter reserve. The model checks that retired and cancelled buffers
  still count before disposal and that only greeter programs get the
  mapping grant. It also checks seat input handoff, two fake screens with
  failed flushes, late copy faults and a mapping table with a recording
  backend for fork and revocation. Scene tests fragment free memory,
  take another scene, present black and attempt completion during copy.
  Five threads use the real lock while desktops end under their programs
  and the compositor.
  The large node model fills two desktops with 512 windows, 224 program
  opens on the shown desktop and 1,280 mappings. It checks quota isolation,
  stale numbers, short snapshots and reclamation. A separate
  run tries all 120 orders of closing the client, unmapping the two views,
  ending the desktop and completing the frame. The state model holds all
  65,535 picture numbers through retirement, frees one and reuses it.
  `--sanitize` adds the address, undefined behaviour and thread sanitizers.
- Guest: the ObfuscationOS window probe, on the ten profiles.
