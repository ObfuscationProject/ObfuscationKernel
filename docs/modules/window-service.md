# Window service

`/dev/windows` gives user programs desktops, windows and window buffers. It is
the kernel's part of the native desktop, as `win32k.sys` is on Windows; the
design and its later steps are in ObfuscationOS,
`docs/plans/NATIVE_WINDOWS.md`. It is not the rescue GUI of `src/gui`.

Here are desktops, windows, buffers and their events (step 1), input, focus,
move and resize, the clipboard and the lock (step 2), and what the compositor
composes from (step 3), plus desktop and session requests (steps 4 and 5). The compositor itself is a program of ObfuscationOS.

| File | |
| --- | --- |
| `ok/uapi/window.h` | The records, requests, limits and errors |
| `ok/window/service.hpp`, `src/window/service.cpp` | State, indexes and owner accounting without allocation or user copies |
| `src/window/desktops.cpp`, `layers.cpp`, `tasks.cpp` | Session state, layer placement, work areas, task enumeration and deadlines |
| `src/window/popups.cpp`, `method.cpp` | Popup placement, field lifetime, key return and candidates |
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
A waiting poll holds the original description across close and descriptor
reuse. An epoll watch disappears on the description's last release. Both
link the file's generation and slot to the caller's thread ticket, including
when a native poll also watches child exits.
The window lock protects mutable state. The service takes file references
under it and sends wakes after dropping it, outside RCU read sections.
If a fault is still running when a sibling unmaps the buffer, the mapping
keeps the file and buffer alive until the fault finishes (`module-files.md`).

Mode 0666: anyone may open it. What a connection may do depends on the role it
takes, and the kernel decides that from the caller's effective uid.

Manager, shell, compositor and input method belong to the opening
process image. A different process cannot take a role on that open,
issue its requests, read its events or create mappings (EPERM). Poll
and epoll use the waiting process and return POLLERR without disclosing
readiness. Revoked roles hang up. Duplicates in the opener still work. Both the original one-argument `ok_start_userland(archive)` SDK
entry and the standard kernel startup install window identity retirement.
Exit, successful exec and a change of effective UID retire that identity
under the window lock. Passed files and mappings retain charges against
the opening PID. Even with the same PID a new image needs a fresh open.
Retiring a program with a pending or live field or an unread reset ends
that connection with POLLHUP. Windows and private input are withdrawn.
Ordinary program files without private input retain their usual lifetime.
The node revokes [playback](audio.md) when the visible desktop changes,
including when a lock selects the greeter. It also revokes on manager close
or seat loss. The device operation runs outside the window lock. Neither
showing a desktop nor unlocking one grants playback.

## Rules

- **Desktops.** Only the manager (root, one at a time) makes, ends and shows
  them. They outlive it. A program joins one only with that desktop's uid, and
  a program operates on its own windows and buffers.
- **Stacking.** A new toplevel goes on top. A popup goes above its toplevel's
  other popups and leaves with its parent.
- **Client decorations.** Set `OK_WINDOW_CREATE_UNDECORATED` in
  `ok_window_create.flags` for a toplevel. The compositor must omit
  its frame when the scene carries `OK_WINDOW_SCENE_UNDECORATED`. Hit testing
  stops at the content edge. Maximization reserves no frame space. A client
  can still use `ACT` with a content press for move and resize.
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
  turned. A newer one updates an unread one in place. Keys, decisions,
  buttons, candidate wheels, repeat stops and focus wait in order in a queue
  of 256 per connection. Short reads resume a pass through window state, the history
  present at its start, the clipboard, then pointer and wheel updates.
  A toplevel CLOSE follows the input and confirmed edits already queued
  at its first request, even with a full queue. If presses for that window
  are still undecided, the request ends interception and recovers them
  before CLOSE. Repeated requests coalesce. Short reads resume the close
  scan at each input boundary. Replacing a field drops obsolete engine
  history without restarting output, release or dismissal delivery.
  An overlay outside CLOSE still precedes its click.
  Each pass first visits the engine field, output and task list once.
  A program reset waits for all earlier decisions, even if they joined
  a previous pass late. It precedes later direct input in the same
  read. At a shared boundary CLOSE comes first. A terminal SYNC_LOST
  precedes the reset after a lost queue.
  Manager reads rotate through lock slots and desktop notifications.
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
  records. A lost scene answer requests a fresh scene. Desktop creation reserves a
  slot and number privately, including the greeter limit. Publication
  requires successful copyout and the same live manager. Failed desktop
  and window replies cancel their reservations without notification.
  A new buffer stays private until the reply succeeds. A failed reply
  cancels the slot and charge.
- **No log line** carries a title or an application id.

Record sizes include the size word. Supply sizeof the zero-initialized
record. A smaller size fails with EINVAL. Up to 4,096 bytes are taken if
all beyond the known end are zero. A reply writes the known record and
retains the caller's size. A later version of this interface may lengthen a
record. It keeps taking the sizes of today and reads what they lack as zero.
Scene entries are 336 bytes. Events and array elements have fixed strides within version 3.

## Names and lifetimes

Use complete native-endian identifiers. Zero means absent unless specified.
Never infer order from the magnitude of an identifier. Serials advance
modulo 2^32, skipping zero. For PRESENT, serial zero answers no configure.
A nonzero answer is current or older when unsigned current minus answer
is below 2^31. Discard old state before that half-range expires. Other
matches use equality within the lifetimes below.

| Name | Scope and retirement |
| --- | --- |
| Open file, PID, UID | One connection per open until final release. A descriptor number can be reused on close. PID and UID describe the opening process and user, never proof of a live role. Exec, exit or effective UID change retires authority. |
| Desktop | System number through END_DESKTOP. Numbers are never recycled before reboot. The greeter is a separate desktop. |
| Shell generation | Nonzero 64-bit counter per desktop, valid for one shell connection. Never wraps. Use the desktop and generation together. |
| Window, task cursor | System window number valid from publication to destruction, including destruction by an ancestor or teardown. Numbers can recur after wrap. The low byte is a slot, never a handle. Enumeration cursors belong to one walk, restart at zero after changes. |
| Field | Nonzero system-wide 64-bit generation for one activation, never reused. Bind to the window and authenticated peers. A reset ends it, earlier ordered decisions retain their original tag. |
| Press | Desktop serial for one physical press through release or cancellation, shared with its offer, decision, repeat stop, dispatch and associated outside dismissal. Only the latest delivered press grants attention, until another press, sync loss or desktop switch. Match the field as well for composition. |
| Configure, token | Per window. CONFIGURE supersedes the previous geometry. The caller's nonzero reposition token belongs to one outstanding popup request until its reply or termination. |
| Title, clipboard item | Title revision per window, zero until first change. Clipboard revision per desktop, including clear. Requery on change. Neither a serial nor a timestamp is a permanent cache key. |
| Buffer, picture, offset | Buffer number local to a connection until detachment. System picture number held through the final buffer reference, including mappings. Map only the exact offset in the corresponding descriptor. Existing mappings keep the old object alive, but a delayed first compositor map can fail after destruction. |
| Scene | System serial for the compositor's latest capture. Use a successfully delivered scene for display PRESENT and its FRAME_DONE. A new capture, completion or lease loss ends that use. Display flip sequences belong to the display interface. |
| Output, time | Single output zero, scale one. Input device codes are not press identities. Milliseconds wrap modulo 2^32, including zero. Compare elapsed intervals by unsigned subtraction. Activity uses monotonic nanoseconds. |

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
the press in order without clicking. Withdrawal of a fitted popup can
also cancel its held buttons. Losing the last button cancels the grab without clicking a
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
- **Popups.** Ask for a parent-relative rectangle at creation or with
  `REPOSITION`. `CONFIGURE` values are width, height, resolved x and y. The
  service slides each axis into the work area, reducing an oversized extent.
  A move, new work area or screen can change that answer. The original
  preference survives. Supply a nonzero token to REPOSITION. Until read,
  its CONFIGURE retains that token through refits, even for unchanged
  geometry. Another request gets EBUSY. Unsolicited configurations use
  zero. Dismissal or destruction ends outstanding placement and frame
  waits without requiring a final FRAME. Wait for CONFIGURE
  before drawing, including the first picture. A picture exceeding the
  current extent returns EAGAIN on an older or zero serial and EINVAL
  on the current serial. The client keeps the buffer on failure.
  Shrinking below a presented picture withdraws it, hides descendants
  and cancels their grabs. A pending FRAME completes even if the scene
  still holds the buffer. Wait separately for BUFFER_RELEASED.
  Use GRABBED with the newest press serial received for this root to reject
  delayed openings. A press outside dismisses a grabbed or flagless popup.
  PASSIVE inherits survival from its parent. Outside presses mark the
  target ancestry once, then visit each popup once, parent first.
  Only GRABBED takes a serial. Ancestor dismissal
  and root focus loss still close descendants. The toolkit handles keyboard
  navigation at the root.
  `DISMISSED` carries the outside press serial, or zero when no
  press caused the dismissal.
- **Clipboard.** One item per desktop, at most 1 MiB, with its media type. The
  kernel keeps a copy, charged to the desktop, so the item outlives its program
  and cannot change under a reader. `SET_CLIPBOARD` needs the newest press, as
  `ACT` does; `GET_CLIPBOARD` is for the program with the focus, which `CLIPBOARD`
  tells of an item it does not know. The offer ends with the focus, read or
  not. Regaining focus offers the current item again until the program has
  got it with `GET_CLIPBOARD`, unless it set the item itself. A GET counts only
  after copying both the requested bytes and the reply, and only for the
  observed item. The node copies out the proposed number
  before replacing or clearing the item. It rechecks the press and the item
  number under the lock. A concurrent replacement wins and the stale writer
  gets `EBUSY`. Content is never written to a log.
- **Lock.** `LOCK` hides the desktop and shows the login screen's in one step.
  Until `UNLOCK` it cannot be shown. Its last picture may stay on the screen for
  a moment; see "The scene".

Key codes are evdev's; turning them into text and repeating them is the
program's (`lib/gui`).

## Shell and output

One manager-designated opener with the desktop UID may take `ROLE_SHELL`.
It can also perform ordinary window operations. Only it can create `KIND_LAYER`
(zero width and height), at most eight. Call `SET_LAYER` before presenting
and wait for `CONFIGURE`. Repeat to change options. Output and scale inputs
are reserved and must be zero. Extents, margins and zones are at most 8192.
An axis with both edges anchored and zero extent stretches to the available
size. A fixed extent fits between margins, centered unless one edge is
anchored. All layers use the whole screen as reference, without frames.

Bottom to top, the bands are background, applications, panel, overlay and
lock. Only the greeter desktop permits lock. Each root keeps its popups
together. NONE leaves keyboard focus alone, ON_DEMAND takes it on a click
and the highest mapped EXCLUSIVE layer overrides normal focus until it
leaves. An outside press asks a focused overlay to close. Its CLOSE
carries the first such press serial until read. Compare it with the panel
BUTTON serial to avoid reopening the same launcher or power menu. An
ordinary CLOSE has serial zero. The shell decides whether to close.

`GET_OUTPUT` returns output 0, scale 1, the pixel extent (zero before
`SET_SCREEN`) and this desktop's work rectangle. Reading once subscribes
the connection to coalesced `OUTPUT_CHANGED`. Query again on that event.
A mapped layer with an exclusive zone reserves a depth from its single
anchored edge, including any margin. It can also anchor both perpendicular
edges. The greatest depth at each edge wins. Left and top have priority
when space runs out. Keep at least one framed content pixel. A change
reconfigures maximized windows using the desktop's eight-word slot mask,
including on hidden desktops. Output resizes also reconfigure layers.
Observers are linked per desktop and removed on disconnect or desktop end.

## Text fields and keys

The kernel routes physical keys. The program owns widget focus, the document
and the choice of which fields can use composition. The designated engine
owns conversion and the candidate window. Preedit, surrounding text,
selections, commits, deletion and candidate strings stay on a private Unix
socket. The window service sees key records, geometry, identities and
decisions. For a PTY field the program also passes the confirmed bytes
to the kernel for conditional delivery. No client-side key offer,
50 ms key timer, key replay or injection is part of this contract.

### Selecting the interface

Use `<ok/uapi/window.h>` with `OK_WINDOW_UAPI_VERSION == 3` for every
role. CONNECT rejects any other version with EOPNOTSUPP before taking
the role. Rebuild all endpoints with the matching SDK. A failed CONNECT
is terminal for that startup attempt. Never wait for events or presentation
after a version error.

Open `/dev/windows` with `O_RDWR | O_NONBLOCK | O_CLOEXEC`. Initialize
each record to zero and set `size = sizeof(record)`. Pass a pointer to
each of these ioctls. All fields are native-endian. The field number is
a nonzero uint64_t, distinct from the uint32_t window and press serial.
Keep all 64 bits, including in socket messages.

| ioctl | Record | Bytes | Use |
| --- | --- | ---: | --- |
| `IOC_DESIGNATE_SHELL`, `IOC_DESIGNATE_INPUT_METHOD` | `ok_window_designate` | 16 | Manager sets desktop, pid and flags for either designation. |
| `IOC_SET_TEXT_FIELD` | `ok_window_text_field` | 40 | Window, field, action, peer_pid, caret rectangle. Only BEGIN writes a reply. |
| `IOC_BEGIN_PTY_FIELD` | `ok_window_pty_field` | 40 | Program begins a field bound to a writable PTY master. Returns the generation. |
| `IOC_WRITE_PTY_TEXT` | `ok_window_pty_text` | 280 | Program submits one conversion for that generation and master. |
| `IOC_RETURN_KEY` | `ok_window_return_key` | 24 | Serial, field, action. Reserved zero. |
| `IOC_CREATE_WINDOW` | `ok_window_create` | 48 | A candidate carries field at offset 40. All other kinds leave it zero. |

Read up to 16 whole 56-byte `ok_window_event` records per call.
Release flags occupy offset 40 and the field generation starts at 48.
Poll the window fd alongside the socket. POLLIN is normal,
including on the engine fd. Drain reads through EAGAIN and dispatch the
records in order. POLLHUP ends the role even without a readable event.
DESKTOP_ENDED ends the connection. Stop work, unmap pictures and close
the descriptors. A later ioctl cannot reclaim the role on this open.

### Admission and revocation

For guaranteed admission use the [next-open handshake](#protected-service-pictures)
below. With flags zero the manager can also select an existing open.

1. After exec, as the desktop UID, the engine opens the node and signals
   readiness to the session manager. Keep that open unconnected. The
   manager should use its own child identity and startup channel.
2. On its own ROLE_MANAGER connection the root manager designates the live
   opener's positive PID on the ordinary desktop. Wait for success before
   letting the engine CONNECT. An absent opener fails with ENXIO. A wrong
   UID or the greeter fails with EPERM. Invalid replacements leave the
   existing engine alone.
3. The designated opener calls CONNECT with ROLE_INPUT_METHOD and that
   desktop number. Only one engine can connect (EBUSY for a second).
   Passing the file cannot delegate CONNECT as the engine, engine reads,
   candidate operations, field operations or key decisions to another
   process. Only the program opener can read its event stream from a
   pending BEGIN through the last field reset. Ordinary programs use
   ROLE_PROGRAM. The engine has no clipboard, ordinary window, task or
   scene rights.
4. PID zero clears the designation. A successful replacement, clearing,
   engine exit, exec, change of effective UID or desktop end revokes the
   role and field under the window lock and wakes the old file with
   POLLHUP. This works even if another descriptor or mapping keeps the
   file alive. Final engine file release clears the designation too.
   A restart needs a fresh open and designation. Hiding or locking a
   desktop ends the field but retains the engine. The greeter can never
   acquire an engine.

### Field operations and socket authentication

Use the program's own connection and focused KIND_TOPLEVEL on the shown,
unlocked, non-greeter desktop with a compositor and a connected engine.
The caller must be the live opener with the same effective UID. A layer,
popup, shell toplevel or another program's window cannot start a field.
Keep a local binding from (window, field) to the specific widget and
document or terminal recipient. Never BEGIN on a password or other
private recipient. End the old field before a programmatic change of
recipient. The kernel cannot infer widget privacy. For a terminal use
only the [PTY field operations](#pty-fields).

| action | Inputs in addition to window | Result |
| --- | --- | --- |
| `FIELD_BEGIN` | field zero, caret | Replace the old activation. Return a new field, never reused during this boot. Exhaustion fails with ENOSPC. |
| `FIELD_UPDATE` | exact field, caret | Move the caret without changing generation. |
| `FIELD_END` | exact field | Owner only. End this activation. A stale END cannot affect its successor. |
| `FIELD_CHECK` | exact field, positive peer_pid | Either endpoint. Verify the opposite live opener, exact connection pair, focus, desktop, window and generation. No state change. |

Unused inputs must be zero. Caret x, y, width and height are unsigned
content-relative pixels. Each right or bottom edge must be at most
MAX_EDGE. Send UPDATE on caret movement, scrolling or relayout.
Malformed records fail with EINVAL, wrong authority or peer with EPERM,
absent or stale endpoints and generations with ENXIO. Drain queued input
before BEGIN. EBUSY can mean an earlier dispatch still needs completion.
BEGIN validates the destination, reserves a generation under the lock,
copies it out without the lock and publishes only if still current.
A failed copy never publishes the reservation. A newer BEGIN, input
transition, focus loss or revocation can invalidate it during the copy.
Ignore the output on any failure. A competing successful BEGIN survives.

Use a fresh private stream per activation, for example
`$XDG_RUNTIME_DIR/ime.sock` in a user-owned mode 0700 directory. Both
ends obtain SO_PEERCRED, require the desktop UID and a positive PID and
supply that PID to CHECK. The client checks the engine before disclosing
anything. The engine checks the program before accepting the binding.
Check again before sending context, acting on requests or accepting
edits. A packet's PID, a matching UID alone or knowledge of the field
number proves nothing. Use a bounded, versioned socket protocol with
window, field, increasing sequence and the relevant press serial. Reject
malformed, duplicate and obsolete records. Close on mismatch or reset.
Use nonblocking I/O. Never transfer these streams between processes.

### PTY fields

A terminal that uses transparent composition needs both PTY requests.
They belong to interface version 3 and have no version of their own.
Leave `reserved` zero. A kernel without them answers ENOTTY. Fall back
to direct typing then, and while the terminal is private or activation
fails.
Never substitute ordinary FIELD_BEGIN or decide eligibility by polling
termios.

The line discipline tells the kernel how the program reads:

| ICANON | ECHO | Meaning | Field |
| --- | --- | --- | --- |
| on | on | a line, shown while it is typed | allowed |
| off | either | the program draws its own input: shells with line editing, editors, full-screen programs | allowed |
| on | off | a hidden password: getpass, login, su, ssh asking on this terminal | refused, keys go to the program directly |

This is a convention of programs, not proof of a secret. Two cases look
like any program that draws its own input, and the kernel offers their
keys to the engine:

- a program that reads a password with ICANON and ECHO both off, for
  example to draw a star for every letter (sudo with pwfeedback, Python's
  getpass with echo_char)
- a password prompt on the far side of ssh, telnet, a serial line or a
  terminal multiplexer. The local terminal stays raw the whole time and
  the remote mode is not visible here.

For these the user switches the input method off. A terminal program
offers that as a private mode which ENDs the field and does not BEGIN
until it is left, and programs may ask for the same mode. Letters typed
before a program turns ECHO off were typed into a visible line and may
have reached the engine.

1. Set `window`, `master_fd` and `caret` in `ok_window_pty_field`, leaving
   `field` zero. BEGIN_PTY_FIELD has the same focus, identity, ordering
   and reply rules as FIELD_BEGIN. The kernel resolves a writable master
   in the calling opener's descriptor table. Both raw and ptmx pairs
   need an open slave that does not hide its line, a session and a
   positive foreground group with a live thread in that session. A zombie
   alone cannot qualify. A refusal with ENXIO for one of these reasons has
   already ended the connection's earlier field, so no key typed at a
   private terminal goes to the engine under the field of another one.
2. Use the returned field for CHECK, UPDATE, END, peer authentication,
   decisions, dispatch and candidate windows as above. This single
   never-reused generation also names the terminal input binding. It
   identifies the pair by slot and lifetime generation, plus its session
   and foreground group. The binding keeps neither endpoint open.
3. Every change of ICANON or ECHO, also between two modes that both allow
   a field, a different foreground group or session, loss of the last live
   group member, hangup or last close of either endpoint invalidates even
   a pending activation. Restoring the old state or reopening a slave
   cannot restore the field. The kernel dismisses the
   candidate, withdraws unread offers and actions, rejects late replies
   and forwards undecided input in order. The program gets a reset
   after earlier decisions and recovery, before subsequent direct keys.
   Discard preedit and outstanding proposals. Already decided keys are
   never replayed. A read that took events before revocation may still
   be copying its answer. Check the generation on both endpoints.
   A stopped group keeps its terminal and its field until the shell takes
   the terminal back, as it keeps typed-ahead keys. Programs of one
   foreground group share the field too: a script that runs one program
   after another in its own group is one recipient unless a mode changes.
   Another process that holds the master, by fork or by passing, cannot
   use the field. It can still change the mode, which ends the field, and
   the terminal hangs up only when the last holder closes the master.
   A key that was still undecided when a program flushed its input
   arrives after the flush, like any key still on its way.
4. To deliver a confirmed conversion, issue WRITE_PTY_TEXT on the same
   window connection. Supply a writable master descriptor for that pair,
   the original `field`, byte `length` from 1 through 256 and those bytes
   in `text`. An alias of the master works. Reusing its number for another
   pair fails. Success is zero and enqueues the entire conversion in the
   slave line discipline. The guarantee ends at enqueue. Subsequent
   canonical editing, reads and flushes follow normal terminal rules.
5. EAGAIN leaves input and echo untouched. Retain the entire record in
   order and retry with the original generation. Writability of a single
   byte need not mean the conversion fits. Bound retries and avoid a
   busy loop. Never put converted bytes on a plain write queue, split a
   conversion, retag it or replay a rejected conversion as direct input.
   ENXIO means an unavailable recipient or stale field, EBADF a missing
   or unwritable descriptor and ENOTTY a descriptor other than a master.
   EINVAL covers malformed records, control characters in every mode and
   text the current line discipline would interpret as commands or
   transform. Send physical editing keys and line delimiters through the
   ordinary terminal path. The program remains responsible for text
   encoding and proposal order.

### Ordered decisions

The engine gets coalesced TEXT_FIELD before offers. The event names the
window and field, with caret x, y, width, height in values[0..3].
A new pair replaces any earlier binding, even if no intervening zero
arrived. An update of the same pair only changes geometry. A zero pair
means reset. The former program gets a zero reset after its ordered input
unless a successful new activation already superseded it.

1. Only the engine receives an offered KEY press. Use window, field,
   serial, values[0] (evdev code), values[1] (1 down, 0 up), modifiers
   and milliseconds. Keymaps and repeats belong to user space. Never
   return releases or generate synthetic presses. Stop repeat on release,
   reset, focus loss or lost sync. If another press delays a program
   release, EVENT_REPEAT_STOP names the released serial immediately or
   just after its forwarded press. Stop its timer without dispatching a
   release. The real KEY release follows in order. Drain through EAGAIN
   before firing timers, including after a one-event read.
2. For an edit the engine sends a proposal tagged with the press serial.
   The program verifies the peer and original widget, validates the edit
   and reserves space before acknowledging it on the socket. Stage it
   without modifying the document. If it cannot be staged, agree to pass
   the key without an edit. Never send the physical key back over the
   socket. A plain pass needs no proposal.
3. After reading the press and obtaining any required staging acknowledgement,
   the engine calls RETURN_KEY exactly once with its serial and field.
   KEY_FORWARD queues a program KEY with the original code, field, serial
   and values[2] = KEY_FORWARD. KEY_CONSUME queues KEY_CONSUMED with that
   field and serial and values[2] = KEY_CONSUME. The marker carries no key
   to dispatch. A stale, duplicate, unread or out-of-order decision fails.
4. The ordered decision is the commit point for the matching staged edit.
   Apply it once to the original widget before dispatching a forwarded
   press. A recovered press has its original field and values[2] zero.
   Discard its unconfirmed proposal and handle the original key once.
   Presses that were never offered are direct and carry field zero.
   Never route a tagged event to a different widget, even when already
   copied into a user-space batch. Track releases by press serial.
   Only forwarded or direct keys get program releases. These always carry
   field zero, including cancelled releases. Engine releases keep the field.
5. After processing either decision, if still in that field, the program
   calls RETURN_KEY with KEY_DISPATCHED and the same field and serial.
   This acknowledges dispatch, without selecting a different key outcome.
   If handling the event changed widgets, END instead. The next press
   cannot reach the engine before this step. Keys waiting behind a decision
   that changes widgets go directly to the program on END. Never acknowledge
   a recovery, direct key, release or stale decision.

### Transitions and failure

- Tab, including Shift+Tab, resolves older keys first and is itself direct.
  A button delivered to the owner also resolves older keys before the
  button. Wheel input to the owner ends interception. In all three cases
  the old field ends immediately. Following input stays direct. Finish
  the entire read batch and update widget focus before trying BEGIN again.
  Ignore a reset belonging to a batch already superseded by a new binding.
- When the focus moves on the shown desktop, by a click, the task list or
  an exclusive layer, the old program gets its unanswered presses back
  before FOCUS, tagged and with values[2] zero. The new focus never sees them.
- The seat holds at most 64 intercepted presses and releases. On capacity
  pressure, three seconds of waiting for the oldest pending press, engine
  queue loss or engine disappearance, the kernel forwards undecided input
  in order and returns to direct typing. Already decided presses are never
  replayed. An unread offer is withdrawn. A release may arrive before
  the decision or be delayed behind a later press. The service matches it
  automatically. A stalled socket does not grant the client a key timeout.
  On socket failure stop accepting proposals. Keep an acknowledged
  proposal until the ordered decision, recovery or reset reaches the
  program. A decision can already be queued when the socket closes.
  Apply only a confirmed edit to its original recipient. The engine
  can pass a pending press or release its role.
- Explicit field replacement, END with an unanswered offer, owner exit,
  destroying or minimizing the window, loss of the seat, desktop switch,
  lock or end cancels unanswered offers. Returning to the same window
  never revives them. Neither endpoint can validate the retired generation.
- Either endpoint overflowing its ordered queue revokes the field before
  the service unlocks. The owner's overflow cancels pending input.
  SYNC_LOST follows surviving queued events. Clear press and repeat state,
  reset preedit and discard pending proposals on loss. Drain the affected
  queues before retrying. A reset alone is never an instruction to commit
  spelling or re-send a key. Resume with a fresh BEGIN and socket only
  after checking eligibility again.

### Candidates

Only the engine creates KIND_CANDIDATE. Set field to the exact live
generation and supply desired width and height. Leave parent, offsets,
flags and serial zero. At most one candidate is live. It follows the
caret below or above, slides into the output work area and shrinks to fit.
It stacks above overlays and below lock, receives pointer input on the
engine connection and never takes keyboard focus. It has no access to
the program's buffers.

Wait for CONFIGURE. Values[0..3] are resolved width, height and screen
x and y. Use the resolved extent to lay out rows, hit-test in window
coordinates and allocate a fitting picture. Use CREATE_BUFFER, shared
mmap and PRESENT on the engine fd with the configure serial. A larger
picture follows the same EAGAIN and EINVAL rules as a popup. Drain
new configurations and redraw. Withdrawing an oversized candidate completes
its outstanding FRAME independently of BUFFER_RELEASED. The original
preferred extent is retained for later growth.

Candidate BUTTON and WHEEL records wait for KEY_DISPATCHED on every
earlier press and precede the next offer. Motion alone is advisory.
At most 64 actions can wait, for three seconds. Overflow reports SYNC_LOST.
Field termination discards pending and unread candidate actions.
Bind pointer actions to the current candidate window and field. Sequence
candidate edits on the same authenticated socket after earlier key
decisions. Field end withdraws the candidate and sends DISMISSED to the
connected engine. Ignore obsolete clicks and configurations. Dismissal
alone never commits text. A held picture is released when the compositor
lets go. Wait for BUFFER_RELEASED before reuse, then unmap and destroy
unused buffers and the dismissed window. Destroy the window directly to
withdraw a page while retaining the field. On hangup the kernel removes
the windows, and the engine drops mappings and closes the file.

### Example

The following numbers illustrate one session.

1. Engine PID 19 opens the node. Manager PID 1 designates PID 19 on
   desktop 3. The engine connects and listens. Program PID 17 has focus
   on window 42 and begins field 81 with caret (12, 15, 1, 16).
2. The engine reads TEXT_FIELD(42, 81). The program opens a stream and
   CHECKs (42, 81, 19). The engine CHECKs (42, 81, 17). They exchange
   context on that stream.
3. The engine reads a press with serial 90. It proposes preedit, waits for
   staging, then returns CONSUME(81, 90). The program reads KEY_CONSUMED,
   applies the preedit, updates the caret and returns DISPATCHED(81, 90).
   The engine creates a candidate for 81. If it requests 320 × 160 and
   CONFIGURE gives 240 × 120, it draws within 240 × 120.
4. The engine stages a commit for serial 91 and returns FORWARD. The program
   applies the commit, handles KEY 91 and acknowledges dispatch if the
   widget is unchanged. Its release follows automatically.
5. Press 92 is unanswered when the user clicks a password entry in window
   42. The program reads recovered KEY(81, 92) before BUTTON. It handles
   92 in the original entry, changes focus on BUTTON and types locally.
   The next character never reaches PID 19. A late return for 81 fails.
   The candidate disappears. The engine handles the reset and dismissal.
6. The manager replaces PID 19 with a fresh opener. PID 19 observes
   POLLHUP. Returning to the first entry requires a new generation and
   reciprocal checks on a new stream.

## Task list

The shell alone enumerates presented toplevels on its desktop, including
minimized ones. Start `GET_TOPLEVEL` at cursor zero. Each answer gives the
next cursor, window number, opening PID, application, title, state and scene
flags. Window zero ends the list. The slot mask bounds a pass to 256 results
and one end record, without staging an array of strings. Each answer is
current at one instant. Read coalesced `LIST_CHANGED` and repeat the pass
when the list changes. Use the full window number for `TASK`. ACTIVATE
restores and raises, MINIMIZE hides, CLOSE asks the owner to save and exit.
The session chooses its grace period and whether to end a process or desktop.
The opening PID may identify a bridge shared by several clients.
Use the full window number for operations and never infer a bridged
application process from that PID alone.

For `lib/gui/shell.h`, translate SCENE_FOCUSED to GUI_TOPLEVEL_ACTIVATED
and STATE_MINIMIZED to GUI_TOPLEVEL_MINIMIZED. Pass `application` as the
app ID. The desktop matches it to the icon in the local launcher entries.
Diff complete passes by window number for removals. The list covers one
desktop including minimized tasks, excluding the shell's layers. Use its
count for logout confirmation. Send the logout request to the session
manager. Only that manager can END_DESKTOP, which wakes the clients with
DESKTOP_ENDED and hangup. The shell can ask individual tasks to close.
Use the output's work rectangle for the area left by the panel. Translate
the toolkit's anchor bits by edge name, since their numeric values differ.

The oldest unread ordered event makes its connection UNRESPONSIVE after
five seconds on the seat's monotonic clock. The mark appears in both list
and scene and clears as soon as the remaining queue is younger or empty.
The seat checks only waiting queues at a deadline. Each internal event still
fits 28 bytes, including the enqueue time in milliseconds modulo 2^32.
No event payload or client timestamp controls the timeout.

## Session manager

`GET_DESKTOPS` returns up to nine numbered desktops, their UIDs and flags.
A replacement manager can distinguish the greeter, the shown desktop,
locked desktops and locks still awaiting a frame or blank. BLANKED reports
a kernel blank during this lock. READY means at least one unminimized
root has presented a picture, even on a hidden desktop. It clears when the
last goes away. It makes no claim about scanout or application startup.

A manager and each shell connect on their own opens. Retirement of the
opening image hangs up either role even if a file or mapping survives.
A new manager inherits pending locks. Desktop lifetime is independent.
Each 40-byte desktop entry reports the shell opener PID and a 64-bit
shell generation (zero if absent). SHELL_UNRESPONSIVE tracks its ordered
queue. INPUT_METHOD indicates an attached engine. Use a separate service
handshake to establish readiness. A live root manager opener can send
RETIRE_SHELL with desktop number and observed generation to withdraw a
stalled shell including exclusive layers. A stale generation gets ENXIO.
Existing mappings retain their charges. Use DESIGNATE_SHELL for the
initial and replacement shell. Until designation no shell may connect.
Both designations use the 16-byte ok_window_designate. With flags zero,
name the child after it opens an unconnected file (the newest eligible
open wins). With OK_WINDOW_DESIGNATE_NEXT_OPEN name a supervised child
after exec and UID setup but before it opens the node. Use this order
under pressure. Wait for a private ready signal, designate, then allow
exactly one open and CONNECT. Exec, exit or UID change cancels either
grant. Successful connection consumes it. Zero PID and flags clear a
pending grant. DESIGNATE_SHELL returns EBUSY for an active shell.

The first query subscribes that manager to coalesced `DESKTOPS_CHANGED`
on membership, visibility, lock, role, shell responsiveness and readiness
changes. Read the event and query again. `LOCKED` stays separate. Key, button
and pointer reports advance only the shown desktop's `activity_ns` on the monotonic seat clock,
without a wake on each input. Zero means no recorded input. Session policy
chooses when to sample it and how to handle idle time or a new session.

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
The compositor passes the `GET_SCENE` serial in `ok_display_present.scene`
on every display `PRESENT`. The service rejects a missing or superseded serial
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

A busy mapping revocation keeps the seat service due even with no holder
and all devices idle. Until the retry succeeds the service keeps the old
picture pinned, redirects faults to the zero page and withholds the wake.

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

`OK_WINDOW_MAX_CONNECTIONS` now gives the service's limit of 212 programs
per desktop. That constant sizes no wire array. The compositor uses
`OK_WINDOW_MAX_DESKTOP_WINDOWS` for its scene, picture and title arrays.
A desktop still has at most 256 windows, including popups and hidden windows.
The 32-bit window number includes an eight-bit index. Lookups check the
whole number and the connection. Picture and buffer numbers use values
1 through 65,535, so page offsets still fit a 32-bit byte count.

| Admission | Bound | Charge and release |
| --- | --- | --- |
| Connections | 64 per opening PID, 212 per non-root opening UID, 212 programs per desktop | Ordinary opens, the compositor's too, only while fewer than 220 of the 256 kernel files are open, whoever holds them. The 256 kernel files leave two each for the manager, nine shells and eight engines. A protected open can only connect as its intended role. |
| Windows | 64 per connection, 128 per opening PID, 247 ordinary per desktop plus eight for its shell and one for its engine | One record on creation, returned on destruction, parent removal, desktop end or final file release. |
| Buffer storage | Half of managed RAM less the shared revocation page globally, a quarter per desktop, an eighth reserved within the global allowance for the greeter | Data and table pages count together at every level. One opening PID can hold half a desktop allowance across all its connections. Clipboard storage counts against the desktop and global limits. Mapping lengths cover data only. |
| Module mappings | 1,024 per address space, 2,048 ordinary slots per non-root effective UID, 4,096 ordinary slots system-wide, 256 additional compositor views, 34 service picture mappings and eight temporary replacement slots | Charged from reservation through the last fault pin. Split tails and fork copies take ordinary slots. See [module files](module-files.md). |

GET_BUDGET returns a 20-byte snapshot. Compare width times height to
max_pixels, the permanent limit per picture for two equal pictures with
empty accounts. CREATE_BUFFER refuses larger buffers with EOVERFLOW before
charging. available_pixels
and pair_pixels give the current maximum for one additional picture or
each of two additional equal pictures within that safe limit. The counts
include rounding and table charges, available PID, desktop, ordinary and
global quotas. They reserve nothing. Edge and slot limits still apply.
On ENOSPC release idle buffers and check the budget before retrying.
Budget all surfaces of one PID together. For a mode requiring a full
background, leave room for the panel, overlay and other desktop clients.

### Protected service pictures

Programs cannot use up the memory that a user needs to get a working
desktop back. Every desktop keeps a share for its shell and every ordinary
desktop one for its engine:

| Share | Size | Also at most |
| --- | --- | --- |
| Shell of an ordinary desktop | one output | an eighth of all buffer storage |
| Engine of an ordinary desktop | a quarter of its shell's share | |
| Greeter's shell | one output | the greeter's reserve, a quarter of all |

Set ok_window_buffer.flags to OK_WINDOW_BUFFER_SERVICE on a shell layer or
a candidate to take the picture from the share. A share holds at most two
pictures of any size that fit it together. That is a panel with two buffers,
or one picture of the whole screen. A single picture is never enough for
something that changes: a presented buffer cannot be drawn again until
another one replaces it. service_pixels is what one more such picture may
have now, zero without a share or with two pictures. A picture larger
than the whole share fails with EOVERFLOW, one that does not fit now with
ENOSPC. Use flags zero for backgrounds and everything else that a desktop
can do without. Shares are not charged to the PID or the desktop's quarter.

A successor uses the same share. Its predecessor's pictures count until
their last mapping goes, so recover in this order: RETIRE_SHELL, end the old
process, start the new one. The compositor drops its view with its next
scene. If CREATE_BUFFER still gives ENOSPC, wait a few milliseconds and try
again, or start with what service_pixels allows.

CREATE_DESKTOP fails with ENOSPC if the new shares do not fit. SET_SCREEN
describes what the display already shows, so it never fails for memory. If
larger shares do not fit then, ordinary programs get nothing more until they
have given enough back. Before the first SET_SCREEN the shares are empty.

At 1024 × 768 an output is 768 data pages plus two tables on 64-bit
profiles, one on 32-bit profiles. With 64 MiB of managed RAM and 64-bit
tables the shares and what they leave are, in pages:

| Screen | Shell | Engine | Greeter | Left for ordinary desktops |
| --- | --- | --- | --- | --- |
| 800 × 600 | 470 | 117 | 470 | 5,556 |
| 1024 × 768 | 770 | 192 | 770 | 5,181 |
| 1280 × 1024 | 1,023 | 255 | 1,283 | 4,865 |
| 1920 × 1080 | 1,023 | 255 | 2,029 | 4,865 |

One desktop may use 4,096, so its shares never cost its own programs anything.
Four programs beside a full background at 1024 × 768 have 3,326 pages, or
two pictures of 800 × 529 each. A second user at 1024 × 768 can still log in
while the first desktop is full.

At 16,384 managed pages a single PID has 2,048 pages. A 1280 × 1024
pair is too large. Each of two pictures may use 1,022 data pages on
64-bit profiles or 1,023 on 32-bit profiles. Two 1024 × 768 pictures
and two 1024 × 40 panels cost 1,622 pages on 64-bit profiles.

With 64 MiB of managed RAM, the module page allowance is 8,192 pages.
The shared revocation page leaves 8,191 for storage. Ordinary desktops
can use at most 6,143, leaving 2,048 for the greeter. The global limit
counts both classes. Only ordinary allocations count against the ordinary
ceiling, in either order. Each charge keeps its original class until refund,
even after desktop destruction. A 64 × 48 picture
uses three data pages and one table page. The reserve protects quota.
Physical allocation, record allocation and the other admission limits
can still prevent creation. The first direct mapping
of a protected picture has a service slot even if ordinary mappings are
full. Other mappings, including fork copies, use ordinary capacity.
Two pictures per shell and engine give 2 × (9 + 8) = 34 direct mappings
and 34 picture numbers. With two manager files that makes 36 files, so
ordinary opens end at 256 − 36 = 220 open files. Per desktop
256 − 8 − 1 = 247 windows are available to ordinary users. Withdrawal frees the role's windows before its successor
connects. It need not wait for a surviving mapping to release the old file.

For NEXT_OPEN, have the supervised child report readiness after exec and
UID setup. Designate its PID, then signal it to open and connect. This
protects a service file even at the ordinary PID and UID limits. At saturation a root open is restricted to the manager. Use the
canonical /dev/windows path without O_CREAT. A designated open can
use the scheduler's system description reserve. POSIX verifies the
resolved device and the node rechecks the grant before consuming it.
The opener's account follows the file through
duplication, passing and fork. A process using connections from two
opening PIDs can therefore hold more than 128 windows.
A mapping charges its own address space for the area. A compositor mapping
can keep the opener's buffer charge even after the program file is gone.
The last buffer reference releases the opener and desktop charges. The
system charge stays until the node frees the pages. Failed buffer reservations,
allocations and buffer reply copies leave no new charge. Old compositor
views occupy their slots until the last pin drops. Apart from the
repaint limit, a service limit or quota gives `ENOSPC`.
A failed allocation or mapping gives `ENOMEM`,
and full process or global file tables give `EMFILE` or `ENFILE`. A short
scene array gives `ENOSPC` without taking the previous scene.

### Storage inventory

Bytes below are hosted x86_64 C++23 `sizeof` values, excluding allocator
headers and page fragmentation. Nested arrays are included in their
enclosing record. Pointer and native word sizes vary by profile. The
page size is 4,096 bytes on all ten. The wire layout uses fixed widths.
Together, the service and empty mapping table occupy 25,064 B in this model.
The desktop index and mapping pages are extra only while allocated.

| Service storage (`ok/window/service.hpp`, `src/window/node.cpp`) | Entries and bytes |
| --- | --- |
| Service | 23,280 B resident. Includes nine 864 B desktop slots with eight 64 B layers each and two 32 B slot masks per desktop. Two shared rings of 64 × 32 B each for intercepted keys and waiting candidate actions. |
| Desktop index | One 4,032 B object per created desktop, freed on desktop end. 256 pointers (2,048 B) and eight 248 B blocks for geometry, visibility, focus and stacking rank. |
| Connection and account | One 7,600 B record per open, charged as two pages. One 32 B account per distinct opening PID with live charges. No preallocated client array. |
| Ordered and coalesced events | 256 × 28 B = 7,168 B per connection for keys, decisions, repeat stops, buttons, candidate wheels and focus, plus two 32 B modifier validity masks. Other events are fields in live records. A read stages 16 × 56 B = 896 B. A wake batch holds 256 file pointers (2,048 B). |
| Input | 32 simultaneous press records × 24 B = 768 B. Eight device decoders × 36 B = 288 B. |
| Native windows and surfaces | One 1,024 B record per window in a 1,024 B allocation, including two 260 B text records, three buffer pointers (24 B) and 16 × 16 B damage rectangles. A native surface is the presented buffer. No separate surface pool. |
| Buffer records and pictures | Each buffer is 80 B, a 128 B slab charge. A compositor view is 16 B, shared on fork. The picture bitmap has 1,024 × 8 B = 8,192 B for 65,535 usable numbers. Ordinary pictures may occupy 65,501 numbers, leaving 34 for services. The current scene uses 256 picture bucket heads (2,048 B). |
| Buffer pages | At most 8,192 × 8,192 × 4 B = 256 MiB each. For P data pages and W bytes per pointer, allocate T = ceil(P / (4,096 / W)) table pages and T × W bytes for their pointers. At maximum, 128 tables and 1,024 B on 64-bit, 64 tables and 256 B on 32-bit. One shared zero page for revoked views. |
| Clipboard | One item per desktop, at most 1 MiB of data and a 64 B media type. Same page layout as buffers. |
| Scene snapshot | 256 × 336 B = 86,016 B payload. Each connection has 22 page pointers (176 B). The compositor grows its snapshot by one page of 12 records at a time, at most 90,112 B cached. Concurrent copies borrow separate pages. |

| Other bounds | Entries and bytes |
| --- | --- |
| Module mappings (`ok/user/module_mappings.hpp`) | 1,784 B fixed, including 69 directory entries × 24 B with owner and UID summaries. Up to 69 shared pages (276 KiB), each holding 64 areas of 64 B. A pending batch of 16 calls and eight roots is 472 B. A zap collects eight distinct roots in 96 B. More roots select one quiescence of all CPU windows. A placement pass sorts up to 32 areas in 512 B. Commit indexes the pinned slot directly. |
| Translation cache (`ok/arch/execution_spaces.hpp`) | Where used, 256 × 32 B plus counters = 8,208 B. Eviction causes a refault and frees no area. |
| Module files (`ok/fs/module_file_table.hpp`) | 256 kernel and 128 module slots × 72 B = 27,648 B. One window node uses one of 16 node records (80 B each) and one of eight regions (120 B each). |
| Scheduler (`ok/sched/resources.hpp`, `scheduler.hpp`) | 1,024 stable process slots. Live processes allocate their control blocks and owner rows on demand. The default descriptor limit is 64. The shared table has 4,096 descriptions in groups of eight, including 64 reserved system descriptions. The ordinary VM area limit does not count module mappings. |
| Optional descriptor events (`ok/sched/desktop_objects.hpp`) | 16 epolls with paged registrations (64 per set by default), 32 eventfds × 24 B, 64 timerfds × 48 B and 16 signalfds × 24 B. Native windows require none of these. |
| Seat (`ok/display/seat.hpp`) | Eight input queues of 512 × 16 B = 65,536 B total. Four displays each have 16 flips × 16 B and 16 events × 32 B. The 16 display buffers use 72 B each plus up to 8,294,400 B of pixels each. These are scanout buffers. The 1,024 revocation slots use 16 B each plus one byte per display mask and a shared count. Input drains in batches of 16, up to 16 batches per device per pass. |
| ObfuscationOS window compositor | 256 scene answers × 336 B, two scenes of 256 × 336 B items, 256 × 40 B picture entries and 256 × 40 B title entries plus masks. Damage merges at 24 rectangles (408 B including bounds and count). |
| Rescue GUI (`ok/gui`) | Separate from the native node. 12 surfaces × 518,488 B including 480 × 270 × 4 B of pixels each, one 518,400 B frame and one pending 20 B event. Eight shared buffers × 4,120 B including 4,096 B of data each. Clipboard text has 256 B of room. |
| Rescue diagnostics (`ok/core/kernel.hpp`, `ok/apps/shell.hpp`) | Four vectors of 12 entries each. The shell window, file manager, task manager and close attempt records take 4,536, 176, 3,440 and 6 B respectively, excluding vector counts and padding. |

### Lookup and delivery

For each block of 32 slots the index stores each bit of the four clipped
rectangle edges in a separate word. Comparisons give a mask of hits.
Eight rank bits select the uppermost hit, including when all rectangles
overlap. A second mask selects the next focusable toplevel. Moving a group
updates its own rectangles and shifts ranks with word operations.
Parent-first indexing caches screen positions and visibility. Work-area
changes refit descendants once after updating maximized roots. Seat
handover keeps chronological order and drops the window lock between
spans of at most 16 records. A press outside menus visits the live popups.
Key releases use the recorded number.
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
desktop, parent, opening press, candidate generation and available layer
slot as applicable does the node publish the window. Layers get their first
`CONFIGURE` after layout. A failed reply releases the reservation. Creating a
buffer charges it under the lock and finds and clears its pages without it.
The node reserves a number and slot under the lock and holds a reference
during copyout.
Mapping, presentation and destruction reject the pending buffer. The node
then publishes it or cancels it under the lock. If the window disappeared,
the node drops the reply reference without touching a reused number.
The node frees retired data and table pages outside the lock, then takes
it once to refund the batch's system charge. Failed allocations and
cancelled clipboard writes follow the same order. Allocation and disposal
report RCU checkpoints for each data page outside the service lock.

PTY activation and delivery pin the master's open description before
taking `tty` (36) then `window` (41). The scheduler registers the pending
generation before reply copy. It revokes that generation under `window`
before changing the recipient under `tty`. Thus the live field itself
authorizes interception, initial and delayed offers, engine reads and
decisions throughout their window lock hold. These paths take no new
lock and scan no tasks. Neither does a write to the terminal, which
checks only that the watch still stands. An activation looks once for a
live group member under `task_table` and the member's task lock. The
scheduler also checks for surviving members at departure. Both locks are dropped
before the window callback. The node copies user records and wakes files
outside the terminal and window locks.

## Tests

- `scripts/test_module_files.py` parks a window client on a mixed poll
  with child events and on epoll. It checks descriptor close during a wait,
  the desktop end wake and removal of both sets of wait links. It also
  checks an inherited manager file, a leading empty readv segment and a
  designated shell open with the ordinary description table full.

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
  still count before disposal and only the first direct mapping of a
  service picture gets the mapping grant. A panel is redrawn and replaced while
  programs hold all they can get. It also checks seat input handoff, two fake screens with
  failed flushes, late copy faults and a mapping table with a recording
  backend for fork and revocation. Scene tests fragment free memory,
  take another scene, present black and attempt completion during copy.
  Five threads use the real lock while desktops end under their programs
  and the compositor.
  The large node model fills two desktops with 494 program windows, 212 program
  opens on the shown desktop and 1,235 mappings. It checks quota isolation,
  stale numbers, short snapshots and reclamation. A separate
  run tries all 120 orders of closing the client, unmapping the two views,
  ending the desktop and completing the frame. The state model holds all
  65,501 ordinary picture numbers through retirement and still paints a panel.
  Four randomized runs fill ordinary files, mappings, windows, PID and
  desktop storage and the global page allowance. They vary service order,
  copy faults, inherited callers and teardown, replacing the manager,
  panel, lock screen and engine with old mappings and files still held.
  `--sanitize` adds the address, undefined behaviour and thread sanitizers.
- The same runner compiles `tests/native/window_wire_compile.c` as C11.
  `tests/host/window_shell_tests.hpp` exercises the shell, menus, desktop
  recovery and ordered engine return. `window_shell_random.hpp` adds 20
  sequences of 600 steps mixing panel zones, modes, tasks, keys, candidates,
  engine restarts and switches. It checks resolved geometry, task membership,
  pressure on the queues and release pairing. Each seed also runs 96
  field scenarios varying press and release timing, peer checks, staging,
  delayed decisions, replacement and retirement, click and Tab into private
  input, queue loss, candidate geometry and lock. A node pass goes through
  ioctl, poll, read and the modeled seat, including opening PID, activity,
  descriptor passing, competing activation replies and copy faults. The
  scheduler wait model checks retirement on exec, exit and UID change.
  These models supply identities. They do not run a session or a socket.
- `window_pty_tests.hpp` runs the node against scheduler descriptors and
  PTYs. Twenty seeds of 128 exchanges vary ICANON and ECHO, foreground, session,
  endpoint close and reuse from activation copy through dispatch. The
  threaded pass races a password prompt against initial offers, delayed offers
  and conditional writes. It also races activation against the last member
  leaving a group and checks that unrelated group changes and key offers
  take no terminal lock. The PTY owner and scheduler wait models cover
  input capacity, command characters, stopped groups, group membership and
  endpoint lifetime.
- Guest checks belong to the paired ObfuscationOS `tests/native/window_steps.h`
  in the module-files gate. Exercise both personalities and the window
  compositor on all ten profiles. Check the locked scene, engine fallback,
  output changes, client frames and focus with real input. Switch ICANON
  and ECHO without producing output, delay engine decisions and PTY writes, change
  foreground twice and reuse descriptors. Verify that private keys stay
  direct and stale writes leave the slave untouched. Hosted layout and
  state checks do not demonstrate execution or isolation.
