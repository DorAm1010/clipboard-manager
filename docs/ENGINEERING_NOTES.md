# Engineering Notes

Background material that does not belong in source comments: bugs that were
hit and fixed, options that were considered and rejected, and constraints
discovered the hard way. Source files document *what the code does now*; this
file records *how it got there and why*.

Nothing here is required to read the code. It exists so a decision is never
re-litigated from scratch, and so a fixed bug is not accidentally reintroduced.

---

## Core (`ClipboardManager`)

### Start/stop race could hang shutdown permanently

`start()` used to begin with `m_running.store(true)`. If a caller invoked
`stop()` (which stores `false`) *before* the freshly spawned polling thread
reached that store, the `store(true)` clobbered the `stop()`, the poll loop
never exited, and `join()` blocked forever.

**Fix:** `stop()` is the single writer. `m_running` is initialised `true` at
construction and `start()` never writes it.

**Consequence:** restart-after-stop is unsupported. That was already the
documented contract.

**Covered by:** `tests/race_regression_test.cpp`, which hammers the
launch-then-immediately-stop sequence 300 times. The original bug reproduced
roughly 1-in-3, so a surviving regression is virtually certain to hang, and
CTest's per-test `TIMEOUT` turns that hang into a failure. This is a
stress/timing test, not a proof — a ThreadSanitizer build would catch it
deterministically and would be a worthwhile addition.

### Clipboard read outside the lock corrupted MRU order

The poll loop used to call `readClipboard()` *outside* the mutex, to avoid
holding it during a slow platform call. That left a race with `pasteEntry()`,
which writes the clipboard and updates `m_lastSeen` under the same lock: if
the poller's read landed before that update but its lock acquisition landed
after, it overwrote the fresh `m_lastSeen` with a stale pre-paste value, then
re-captured and re-promoted the pre-paste clipboard content — visibly
corrupting MRU order.

**Fix:** the read happens inside the same critical section as the
compare-and-update, making read + compare + update atomic.

**Trade-off accepted:** a slow read can briefly delay other manager calls.
Only really a concern on the Linux `xclip` subprocess path, which is bounded
by its own ~2s timeout wrapper. Correctness wins.

### Index-based paste had a stale-index race

Activating a row by *position* could act on the wrong entry if the background
poller mutated history between the UI rendering a snapshot and the user
clicking. Search results made this worse: they have no stable position in the
full history at all.

**Fix:** `pasteEntryByContent()` looks the entry up by its exact text. Both
the paginated and search views carry a parallel array of raw contents, so a
row always maps to "the entry with this text". Uniqueness is guaranteed by the
poll loop's dedup (a repeat copy promotes the existing entry rather than
inserting a duplicate).

### `copyCount` was removed

It existed only to render an `(xN)` suffix and a CLI column. MRU ordering
already conveys recency, so it was cost without benefit.

**Breaking change:** the on-disk format went from `TIMESTAMP|content|count` to
`TIMESTAMP|content`, and parsing changed from splitting on first-and-last `|`
to splitting on the first only. A history file written by an older build will
have its trailing `|N` absorbed into the content on load. No migration was
written — pre-release, single known user, cosmetic one-time effect.

---

### Image entries: one format, stored inline, text wins

Images were added as a second entry kind rather than a separate history.
Decisions, and what they replaced:

- **PNG is the only format the core sees.** Each backend converts its native
  format (TIFF on macOS, `CF_DIB` on Windows) to PNG on read and offers both
  again on write. History, dedup, labels and persistence are then identical
  on every platform. The cost is an encode per copied image, which the macOS
  and Windows backends cache against the clipboard's change counter
  (`changeCount`, `GetClipboardSequenceNumber`) so a sitting image is not
  re-encoded every 500 ms poll. Linux has no cheap counter through `xclip`,
  so it re-reads the PNG each poll while an image is on the clipboard.
- **Images live inside `history.txt` as base64, not in separate files.**
  A separate `images/<id>.png` per entry was the first design. It was dropped
  because history is only written on exit and read at startup, so a single
  file gives the same result without orphan-file cleanup, a second set of
  permissions, or two files that can disagree after a crash. Base64 costs
  ~33% more disk. The line form is `I|TIMESTAMP|<base64>`: text lines always
  start with a digit, so this is unambiguous, and an older build skips these
  lines (its timestamp parse fails) instead of misreading them.
- **Storing an absolute path to the image was rejected.** A path read back
  from `history.txt` would let anyone who can edit that file make the daemon
  read arbitrary files, and it breaks when the data directory moves. Many
  images (screenshots, browser copies) also have no file at all.
- **When the clipboard holds text and an image, only the text is recorded.**
  That is what happened before image support (e.g. spreadsheet cells), so no
  existing behaviour changed. Recording both was rejected as noisy.
- **Identity is a key, not the display text.** Two images of the same size
  have identical labels, so the popup activates rows by
  `ClipboardEntry::key()` (the text itself, or a hash for images) through
  `pasteEntryByKey()`. Dedup also compares bytes after a hash match, so a hash
  collision cannot merge two different images.
- **Limits:** 16 MB per image, 64M pixels per image (a small PNG can decode to
  gigabytes), and 64 MB of images in total, evicting least-recently-used
  images first and never text. These bound both memory and `history.txt`.
- **Windows 32-bit DIBs are treated as opaque.** Their fourth byte is often
  zero rather than real alpha, which would make the whole image transparent.
  Apps that care about alpha also offer the `"PNG"` format, which is read
  first.

**Covered by:** `tests/image_entry_test.cpp` (core, fake clipboard). The
platform conversions are not covered by CI: they were checked by hand on
macOS against the real pasteboard; Linux and Windows are compiled in CI but
their image paths need a manual copy/paste check.

### Deleting entries: a versioned snapshot, then all or nothing

Positions in the history are only meaningful at a moment in time: every new
copy pushes every entry down by one. The CLI shows a numbered preview and
asks for confirmation, which can take seconds — long enough for a copy to
land and make "entry 3" a different entry. The same stale-index problem
paste-by-index had, with a worse outcome.

So the history carries a version, incremented by every mutation (load,
capture, promotion, both paste paths, clear, removal).
`removeEntries(indices, version)` refuses with `HistoryChanged` if the version
moved since the snapshot the indices were resolved against. The alternative
— resolving numbers to entry keys and deleting by key — would also be
correct, but a text entry's key is its full text, which can be megabytes.

Selection is all or nothing at every layer: one out-of-range or malformed
item refuses the whole request. Partial application would leave the user
guessing what happened.

### The history is saved after every deletion, atomically

The daemon used to write `history.txt` only at clean shutdown. For deletion
that is wrong: the usual reason to delete an entry is that it is a secret,
and it would linger in the file until shutdown — or reappear on the next
start if the daemon were killed. Deletions are therefore saved immediately,
which made `saveHistory()` run often enough that a crash mid-write matters:
it now writes a temporary file (owner-only permissions set before any
content) and renames it over the original.

### The CLI asks the daemon first, then falls back to the file

A running daemon owns the history in memory and overwrites the file when it
saves, so a change made to the file underneath it would be undone. The PID
file cannot decide this alone: `--foreground` writes none. So the CLI tries
IPC first; only if nothing answers does it check the PID file, to tell "not
running" (edit the file) from "running but not answering" (touch nothing,
exit 1). Accepted race: a daemon starting during an offline edit can load the
old file first. Not handled: interactive mode also holds the history in
memory and saves at exit, so an offline deletion made while it is open is
undone when it quits.

### Interactive search results were numbered 1..N

…while `p N` acts on history position N, so `p 2` after a search pasted the
second history entry, not the second result. Harmless enough for paste; with
`c N` it would delete the wrong entry. Listings that show a subset (search
results, deletion previews) now number rows by their real history position.

### Clipboard text is untrusted when printed to a terminal

Any application can put anything on the clipboard. Printed raw, escape
sequences in an entry could move the cursor and overwrite lines — redrawing
a deletion preview so it no longer shows what is being confirmed — retitle
the window, or write the clipboard via OSC 52. `CliTable::truncate()` decodes
strict UTF-8 and replaces C0 controls with Control Pictures (ESC → ␛), DEL
with ␡, and C1 controls, bidi overrides and malformed bytes with U+FFFD. It
works on code points, not bytes: a lone 0x9B is invalid UTF-8 but a one-byte
CSI to a terminal reading 8-bit, and an earlier byte-level version let it
through. Interactive `p N` still prints the full text raw, since that output
is the paste.

### `--kill` returned before the daemon had exited

It sent the stop signal and immediately deleted the daemon's PID and socket
files, while the daemon still needed about a second and a half to shut down
(its request server notices the stop on a one-second poll, and the history is
saved last). So `--kill && -d` — the restart the app's own error message
recommends — started a second daemon alongside the first:

- **The new daemon read the history before the old one saved it.** Because
  history is saved at shutdown, everything copied since the old daemon
  started was lost, every time. Measured in a Linux container: a copy made
  just before restarting survived 0 of 10 restarts.
- **The old daemon's cleanup could delete the new daemon's socket file**,
  leaving it running but unreachable (`--history` and `--clear` fail until
  the next restart, and that restart can repeat it). 1 of 10 in the same
  test; the user hit it on the first try on macOS. How often it happens
  depends on which thread receives the signal: if it lands on the request
  server's thread, poll() returns at once and the socket is removed before
  the new daemon creates one.

`--kill` now waits (up to 10s) until the process has gone, then removes the
PID file only if it still names that process, and never touches the socket —
the daemon removes its own, and a new daemon clears a stale one at startup.
Until the process has gone the PID file stays, so `-d` refuses to start a
second daemon. With this change: 10/10 reachable, 10/10 copies kept. CI now
runs a back-to-back restart with a copy made just before it, and that check
was confirmed to fail against the previous `--kill`.

A zombie counts as exited. A detached daemon is reparented to init, and in a
container whose init never reaps, the exited daemon stays a zombie — which
`kill(pid, 0)` reports as alive. Without reading the state from
`/proc/<pid>/stat`, `--kill` waited the full 10s there and then wrongly
called the daemon stuck.

**Open on Windows:** `--kill` uses `TerminateProcess`, which skips the
daemon's shutdown, and the history is only saved at shutdown. So on Windows
every `--kill` discards everything copied since the daemon started. Found by
reading the code; not reproduced on Windows hardware. `--kill` there now
waits for the process to be gone, but a graceful stop needs a separate
mechanism (for example a "stop" request over the authenticated IPC channel).

## macOS

### `fork()` without `exec()` pegged a full CPU core

The worst bug in the project. Symptom: the daemon burned >100% CPU whenever
the popup was open. `sample` showed the main run loop stuck in an infinite XPC
retry cycle — `SPCompletionListRemoteViewController` requests the
completion-list view service, the service terminates with an error,
`viewServiceDidTerminateWithError:` immediately re-requests it, forever.

**Actual cause:** `daemonize()` called `fork()` and then kept running without
ever calling `exec()`. A forked child that never execs may only call
async-signal-safe functions — only the forking thread survives, so locks held
by other threads stay locked forever and library state is left inconsistent.
Apple's libdispatch (which XPC, and therefore all of AppKit, is built on) is
explicitly not fork-safe. Everything worked until AppKit first needed an XPC
service, which then failed against the broken state and retried in a loop.

**Fix:** `daemonize()` re-executes the binary after fork/setsid/redirect.
`exec()` replaces the process image, so libdispatch and XPC initialise clean.
PID, session, working directory, umask and the `/dev/null` fd redirections all
survive `exec()` by design, so the PID file written by the parent stays valid.
An environment marker tells the re-executed process to skip both daemonizing
again and the duplicate-instance check (which would otherwise match its own
PID file and refuse to start).

**How it was isolated:** identical binary, identical popup — `-d` (forks) spun
at ~124%, `-d --foreground` (does not fork) sat at 0.0%. That contrast pinned
`fork()` as the only variable.

**Two earlier attempts were wrong**, both chasing the symptom:

1. Disabling `automaticTextCompletionEnabled` on the search field. No effect.
2. Sending `setAutomaticSpellingCorrectionEnabled:` to the search field.
   **Actively harmful.** `NSSearchField` does not implement that selector (it
   is `NSTextView`-only); the resulting `NSInvalidArgumentException` was
   swallowed by AppKit mid-panel-construction, so the popup silently stopped
   being created at all. CPU read 0% — not because anything was fixed, but
   because the window no longer existed. The compiler warned
   ("may not respond to"); the warning was overridden with a protocol cast.

**Lesson:** when a fix is validated only against the symptom (CPU), confirm
the feature still works (the window still opens). Both bad attempts would have
been caught immediately by that one extra check. `respondsToSelector:` is the
cheap way to verify a selector exists before forcing it past the compiler.

### `NSApplication` is required for global hotkey delivery

`RegisterEventHotKey` returning `noErr` only means the Carbon Event Manager
accepted the registration *in this process*. System-wide key routing goes
through the WindowServer, which only talks to processes with a real GUI
connection — which a bare CLI binary does not have.

**Fix:** create an `NSApplication` and set activation policy to
`NSApplicationActivationPolicyAccessory` — no Dock icon, no menu bar, but a
full WindowServer connection. This is what menu-bar utilities (Alfred,
Rectangle) do.

### Carbon `RegisterEventHotKey` over the `NSEvent` global monitor

`RegisterEventHotKey` needs no permission and works immediately.
`addGlobalMonitorForEventsMatchingMask` requires Accessibility/Input
Monitoring, a heavy first-run prompt for a background daemon with no UI to
explain itself. Carbon is largely deprecated, but this call has no replacement
and remains the standard mechanism (MASShortcut, HotKey wrap the same call).

### `requestStop()` must not touch AppKit

Signals can interrupt `malloc` or the Objective-C runtime at arbitrary points,
so calling `[NSApp stop:]` from a signal handler's context is unsafe.
`requestStop()` only performs an atomic flag write; a `CFRunLoopTimer` polls
that flag and does the AppKit work during normal main-run-loop execution.

### Auto-paste needs Accessibility, the hotkey does not

Injecting a keystroke another app receives as if typed is more sensitive than
registering to receive our own hotkey, so macOS gates it behind Accessibility.
Without permission the code degrades to clipboard-only (the entry is still
written; only the synthesized Cmd+V is skipped).

---

## Linux

### GTK3 instead of raw Xlib

Unlike Cocoa and Win32, Xlib provides no widgets at all — no list, no text
field, no scrollbar, not even anti-aliased text. Matching the macOS/Windows
"native, no new dependency" approach would have meant hand-rolling a widget
toolkit. GTK3 is effectively a system library on most Linux desktops and is
what native apps there use. Approved as a deliberate exception.

### `gtk_init_check()`, never `gtk_init()`

`gtk_init()` aborts the process if it cannot open a display. That would break
the graceful degradation the daemon already provides on headless/Wayland
systems. `gtk_init_check()` returns false instead, leaving the hotkey grab and
daemon fully functional with only the popup disabled.

### `XGrabKey` matches modifiers exactly

A grab registered for `Mod4Mask` alone silently stops firing when NumLock or
CapsLock is on, because the server reports those as extra modifier bits. The
combination must be grabbed once per lock-state permutation.

### Keyboard focus must target the row, not the list

`gtk_widget_grab_focus()` on the `GtkListBox` container does not reliably move
focus off whatever GTK's focus-on-map chose (typically the search entry). The
`GtkListBoxRow` is the focusable unit and must be targeted directly.

This produced two visible bugs: the popup opened with the search box focused
instead of the list, and the "s" shortcut then leaked into the search box as a
typed character. A related case was fixed pre-emptively: page changes rebuild
all row widgets, which silently drops focus unless it is re-established.

### Wayland

Wayland deliberately prevents arbitrary clients from grabbing global keys, and
`XTestFakeKeyEvent` only reaches X11/XWayland clients. The supported path is a
compositor-level custom shortcut that invokes the binary. Not a bug to
engineer around — no portable API exists.

---

## Windows

### One request per connection, bounded in time

The IPC server serves one connection at a time, so any single client can
stall every later request and the daemon's own shutdown. A per-read timeout
is not enough: a client sending one byte just inside each timeout holds the
loop as long as it likes. The whole request must now arrive within one 2s
deadline (poll on the remaining time), and a send timeout stops a client that
asks for a large reply and never reads it. Measured with a 10 MB history: a
normal request issued while such a client was connected waited 11.6s before
(the length of the test), 1.5–3.6s after. This matters most on Windows, where
any local process can reach the loopback port and the token can only be
checked once the request line has arrived.

### `SO_NOSIGPIPE` on macOS

macOS has no `MSG_NOSIGNAL`, so it falls back to 0, and a `send()` to a peer
that has gone raises SIGPIPE — whose default action terminates the daemon.
Confirmed with a minimal program (exit 141), and that `SO_NOSIGPIPE` turns it
into an ordinary EPIPE. A daemon crash could not be reproduced end to end: a
client that closes with unread data produces a connection reset, which
raises no signal. Kept as the documented equivalent of Linux's flag rather
than as a fix for an observed crash.

### Loopback TCP instead of `AF_UNIX`

Windows does support `AF_UNIX`, and it was used originally. But the socket
file is a reparse point that cannot be deleted from user space once orphaned —
and `--kill` uses `TerminateProcess`, which orphans it every time. Every
subsequent start then failed to `bind()` with `WSAEINVAL`, permanently
breaking `--history` until reboot.

Loopback TCP has no on-disk artifact; the OS frees the port on process death.
The cost is that any local process could connect, so the daemon writes a
random token alongside the port and serves only clients presenting it.

**Explicit scope boundary:** this does not defend against another process
running as the *same* user, which could read the port file. That is accepted —
such a process can already call `GetClipboardData()` directly or read
`history.txt`, both with the same unenforced permissions. Hardening only the
smallest, most ephemeral artifact while leaving the persistent one exposed
would not be a coherent posture.

### `NOMINMAX`

`windows.h` defines `max`/`min` as macros, which mangle every `std::max` /
`std::min` call into invalid syntax (MSVC error C2589). Defined project-wide
for the Windows target.

Notably this did **not** reproduce under local mingw-w64 cross-compilation —
MinGW's headers behave differently. Cross-compiling locally is a useful smoke
test but is not a substitute for the real MSVC build in CI.

### `UNICODE` / `_UNICODE`

Without them, `MAKEINTRESOURCE`-based constants such as `IDC_ARROW` resolve to
their ANSI form and fail to compile against the explicitly `W`-suffixed APIs
used throughout.

### One parser defines the hotkey syntax for every platform

Each backend used to have its own spec parser, so the same `config.txt` could
be valid on one OS and silently rejected on another — Linux accepted anything
`XStringToKeysym()` knew, while macOS and Windows had small hardcoded tables.

`platform/hotkey_spec.*` now owns the syntax, the accepted key names and the
validation rule (one key plus at least one modifier). Each backend only maps a
platform-neutral `HotkeySpec::Key` to its native code, which is the part that
genuinely differs. `tests/hotkey_spec_test.cpp` pins the syntax down so it
cannot drift.

**Punctuation is deliberately excluded.** Its key codes are layout-dependent
(Win32 `VK_OEM_*` in particular), so supporting it would either reintroduce
per-platform divergence or behave differently on non-US keyboards.

**Ctrl+Alt+F1..F12 is reserved on Linux.** F-keys work fine, but that one
modifier combination is the long-standing virtual-terminal switch: the system
consumes it before any X client's grab, so `XGrabKey` succeeds and the hotkey
then never fires — indistinguishable from a broken application.

Isolated by testing key classes and then modifier combinations: letters,
digits, space, escape, arrows and home all fire with Ctrl+Alt, and F9 fires
with ctrl+shift, alt+shift, super+shift and shift alone. Only Ctrl+Alt+F<n>
fails. `describeConfiguredHotkey()` on Linux now flags that combination so it
is reported rather than discovered.

### The config is re-read by polling, not by a file watcher

Each backend's event loop already wakes periodically — a `CFRunLoopTimer` on
macOS, a `select()` timeout on Linux, and on Windows a `SetTimer` added for
this, since `GetMessage` otherwise blocks indefinitely. Re-reading a small
file once a second there is far less machinery than three native file
watchers (FSEvents, inotify, `ReadDirectoryChangesW`).

The comparison is against the **resolved spec**, not the file's timestamp.
That sidesteps coarse mtime granularity entirely, and avoids re-registering
when an edit does not actually change the hotkey.

A failed re-registration keeps the hotkey that is already working rather than
leaving none. An unusable config value falls back to the built-in default,
which matches both startup behaviour and what `--check-config` reports —
deliberately, so the live daemon and that command can never disagree.

---

---

## Testing and CI

### Tests substitute the clipboard rather than using the real one

`ClipboardManager::readClipboard()` / `writeClipboard()` are `protected
virtual` purely so tests can subclass and swap in an in-memory clipboard.

Before that, `paste_entry_by_content_test` drove the real system clipboard,
which caused two problems. It **overwrote whatever the user had copied** — its
own header admitted this — and on Linux it made `ctest` **hang whenever a
display was present**: writing shells out to `xclip`, which forks a process
that holds the selection until another application claims it, so the test
never exited and CTest timed it out.

That trap was invisible in CI, which runs `ctest` with no `DISPLAY` (xclip
fails fast), but would hit any developer running the suite on a real Linux
desktop. Confirmed both ways in one container: without `DISPLAY` all suites
passed in 0.5s; with `DISPLAY` set, `paste_entry_by_content` timed out.

The seam also made the write observable, so the test now asserts *what* was
put on the clipboard and that a failed paste writes nothing — neither of
which was checkable before.

`~ClipboardManager()` is virtual because the class is now a base. Neither
seam function is called from the constructor or destructor, so virtual
dispatch is always safe.

### `assert()` is compiled out in Release

`CMAKE_BUILD_TYPE=Release` defines `NDEBUG`, which strips `assert()` — and
Release is exactly what CI builds. An assert-based test would silently pass no
matter what. Tests use explicit `check()` calls that always run.

### Hardcoded `/tmp` broke Windows CI

`/tmp` does not exist on the Windows runner's drive, so the seed file was
never written, the `ofstream` failure went unchecked, and all five assertions
cascaded from one root cause. Now uses
`std::filesystem::temp_directory_path()`.

### Fixed sleeps flake on shared runners

A 2-second wait for the daemon to log "Registered" failed twice on CI while
the daemon was still starting normally (confirmed by the orphan-process
cleanup log showing it alive at job end). A cold Xvfb/GTK start — xkbcomp
compiling the keymap, GTK scanning icon themes and fontconfig — can exceed it.
Replaced with polling up to a generous ceiling.

### `kill -0` reports zombies as alive

A process that has exited but not been reaped is a zombie, and `kill -0`
succeeds on it. The daemon-shutdown check has to inspect process *state* and
treat `Z` (and a vanished `/proc` entry) as exited.

This surfaced in Docker, where PID 1 is a plain shell that does not reap
orphans. Under a normal init — or `docker run --init` — the process is reaped
properly. Clean shutdown takes ~1.5s, because the IPC accept loop waits on a
1-second `poll()` timeout before re-checking the stop flag.

### `--history` used to exit 0 even when it failed

It printed "Failed to connect to daemon socket" and returned success, so CI's
IPC readiness check grepped for that text. Since `--history` learned to read
the saved file when no daemon runs, that text no longer appears. It now exits
1 when a daemon is running but not answering, and CI checks the exit status
plus the absence of the "not running" fallback note, so a regression in the
fallback cannot pass for a successful round trip. The socket is still bound
on a background thread after the PID file appears, so the retry loop stays.

### Mutation testing found two races in the poller test

The test for "a deleted entry still on the clipboard is not re-captured"
passed even with the behaviour deliberately broken. It deleted the entry
straight after starting the poller thread, and the poller's startup records
the current clipboard as already seen — when that ran after the deletion it
silently undid the mutation. The first fix then failed every time for the
opposite reason: a value set before the poller has started is recorded as
already seen and never captured. The test now offers a fresh value until one
is captured, proving the poller is running before relying on it.

Every new suite was checked this way: break a behaviour on purpose, confirm a
test fails. Beware GNU Make 3.81 (macOS) comparing timestamps to the second —
a file restored within the same second as the mutated build is not
recompiled, so the "restored" run uses the mutated binary.

### C++ hex escapes are greedy

`"\x07b"` is one byte, 0x7B, not BEL followed by `b`; `"\xac10"` does not
compile. Split the literal (`"\x07" "b"`) whenever a hex escape is followed by
a hex digit. This bit the terminal-sanitiser tests twice.

### `--foreground` skips `daemonize()` entirely

The original Linux smoke test only ran `--foreground`, so it exercised none of
the fork/setsid/re-exec path — it could never have caught the CPU bug above.
A separate job now starts a genuinely detached daemon and asserts it survives
the re-exec, answers over IPC, and stops cleanly.

---

## Architecture

### The popup's behaviour lives in PopupModel, not in the backends

Pagination, live search, status text, placeholder rows and newline collapsing
were originally implemented separately in each of the three window backends —
`totalPages()` was character-identical between the Linux and Windows copies.
Three implementations of one behaviour meant three chances to drift, and the
logic could only be exercised by opening the popup by hand on each OS.

It now lives in `PopupModel`, which holds the view state (current page,
current query) and turns a `ClipboardManager` into a ready-to-render `View`.
The backends keep only widget construction and event plumbing. Because the
model touches no UI toolkit, `tests/popup_model_test.cpp` covers that
behaviour on every platform without a GUI.

Two deliberate details:

- The page-navigation hint ("  (← / →)") is passed in by each backend rather
  than baked into the model. Windows uses an ASCII "  (<- / ->)" to avoid
  depending on the STATIC control's font covering U+2190/U+2192, and that
  difference predates the refactor — it was preserved rather than silently
  unified.
- A placeholder row ("(no matches)", "(clipboard history is empty)") is
  represented by an empty `Row::content`. Real entries can never be empty,
  because the poll loop never stores empty clipboard content, so an empty
  value unambiguously means "nothing to activate". Each backend guards on it
  before calling `pasteEntryByContent()`.

---

## Local development

### Docker bind mounts from macOS `/tmp`

`/tmp` is not shared into Docker Desktop by default, so `-v /tmp/x.sh:/x.sh`
silently yields a missing/empty file and the container hangs or no-ops. Use
`docker cp` into a running container instead.

### Automated GUI testing on macOS vs Linux

Linux is fully automatable: Xvfb plus `xdotool` can synthesize real input, so
the popup can be driven and screenshotted end to end. `docker/` contains both
a headless test image and a VNC image for manual inspection.

macOS is not comparably automatable here. `osascript`-synthesized keystrokes
make System Events frontmost, which triggers click-outside-dismiss and closes
the popup before it can be measured — and a non-activating panel opened that
way never becomes key, which is precisely the state the CPU bug required.
Reproducing it needed a real human keypress.
