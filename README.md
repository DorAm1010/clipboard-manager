# Clipboard Manager

A lightweight, cross-platform clipboard history manager written in C++.
Copy anything — the manager quietly records it — then press a global
hotkey anywhere on your system to search, browse, and paste from your
history.

## Features

- Background daemon that polls the clipboard and keeps up to 50 recent entries
- **Text and images**: copied images (screenshots, images from a browser, etc.)
  are kept too, shown as e.g. `[Image 1280x720, 340 KB]`, and pasted back as
  images. Searching `image` finds them. If a copy contains both text and an
  image, the text is kept. Images over 16 MB are skipped, and image history is
  capped at 64 MB in total (oldest images dropped first)
- **Global hotkey popup** (configurable; default `Cmd+Shift+V` on macOS,
  `Win+Shift+V` on Windows, `Super+Shift+V` on Linux) showing your history in a
  small window, paginated 10 entries per page
- **Live search** as you type
- Click or press Enter to paste an entry — it's promoted to the top of your
  history and auto-typed into whatever app you were using, with no manual
  paste keystroke (on macOS this needs Accessibility permission; see below)
- Click outside the popup, or press Escape, to dismiss it
- Persists history to disk across restarts
- Single-instance guard — starting a second daemon refuses to run and tells you
- Cross-platform: **macOS**, **Windows**, **Linux** — same features, same
  config file format, on all three

## Requirements

| Platform | Toolchain | Extra |
|----------|-----------|-------|
| macOS | Xcode Command Line Tools (`xcode-select --install`) | — |
| Windows | MSVC (Visual Studio) or MinGW | — |
| Linux | GCC / Clang | `xclip`, `libx11-dev`, `libxfixes-dev`, `libxtst-dev`, `libgtk-3-dev`, `pkg-config` |

All platforms need **CMake ≥ 3.16**.

## Build & Install (CLI, all platforms)

```bash
# 1. Clone
git clone https://github.com/DorAm1010/clipboard-manager.git
cd clipboard-manager

# 2. Configure
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release

# 3. Compile
cmake --build build --config Release

# 4. Install globally (makes `clipboard-manager` available system-wide)
sudo cmake --install build          # macOS / Linux  → /usr/local/bin
cmake --install build               # Windows (run as Administrator)
```

### Run without installing

```bash
./build/clipboard-manager          # macOS / Linux
build\Release\clipboard-manager.exe  # Windows
```

## Usage

```bash
clipboard-manager -d          # start the background daemon
clipboard-manager -d --foreground  # same, but keep logs on this terminal (debugging)
clipboard-manager -H          # print the numbered history and exit
clipboard-manager -C 3        # delete entries (see "Deleting history entries")
clipboard-manager --kill      # stop the running daemon
clipboard-manager             # interactive terminal mode (no daemon needed)
clipboard-manager --check-config   # show the config path and active hotkey
```

Interactive mode accepts these commands:

| Command | Does |
|---------|------|
| `h` | show the numbered history |
| `s` | search (results keep their history numbers) |
| `p N` | paste entry *N* |
| `c N` | delete entries — `c 3`, `c 2-5`, `c 1,3,5-7` |
| `c` | delete everything |
| `cm TEXT` | delete every entry containing *TEXT* |
| `q` | quit |

Deletions follow the same rules as `--clear` below: a preview, a `[y/N]`
question, all or nothing, and saved to disk immediately.

Once the daemon is running, press the hotkey anywhere on your system to open
the popup. The default spec is `cmd+shift+v`, and `cmd` means the Command key
on macOS and the **Super / Windows key** elsewhere — so out of the box that is:

| Platform | Default hotkey |
|----------|----------------|
| macOS | **Cmd + Shift + V** |
| Windows | **Win + Shift + V** |
| Linux | **Super + Shift + V** |

Not sure what is active? Run `clipboard-manager --check-config`.

- **Arrow keys** move the selection, **Enter** or a click pastes it
- **Left/Right** flip pages
- **"s"** jumps focus to the search box; type to filter live
- **Escape**, or clicking outside the popup, dismisses it

### Deleting history entries

`--history` (`-H`) numbers every entry, newest first — the same order as the
popup. Use those numbers with `--clear` (`-C`):

```bash
clipboard-manager -C 3          # entry 3
clipboard-manager -C 2-5        # entries 2 through 5, inclusive
clipboard-manager -C 1,3,7-9    # any mix of numbers and ranges
clipboard-manager -C            # everything
clipboard-manager --clear-matching password   # every entry containing "password"
```

Every form shows exactly which entries will be deleted and asks
`[y/N]` first; add `-y` / `--yes` to skip the question (required when input is
not a terminal, e.g. in a script).

- **All or nothing.** If any number is outside the history — say `-C 11` when
  there are 10 entries, or `-C 8-12` — nothing is deleted and the valid range
  is shown. Input that is not a number or range (`abc`, `5-3`, `1,,2`) is
  rejected the same way.
- **The numbers you saw are the numbers that get deleted.** Each new copy
  pushes every entry down by one, so if something is copied between the
  preview and your "y", the deletion is refused and you are asked to run it
  again, rather than removing a different entry.
- **Search** matches the way the popup's search does: case-insensitive, any
  part of the text.
- **It works whether or not the daemon is running.** With the daemon running
  the change goes through it; otherwise the saved history file is edited
  directly. Either way it is written to disk immediately, so a deleted entry
  (a password copied by mistake, say) does not linger in `history.txt`.
- Deleting an entry does not change what is on your clipboard right now, and
  that text is not re-recorded. Copying it again adds it back as normal.
- Exit status is 0 only when something was deleted (or `-C` found the history
  already empty), so scripts can tell.

### Configuring the hotkey

The first time the daemon starts it writes a commented `config.txt` into the
app's data directory (it never overwrites an existing one). Edit the `hotkey`
line:

```
hotkey=ctrl+alt+v
```

Supported modifiers: `cmd`/`command` (Super/Windows key on Windows/Linux),
`ctrl`/`control`, `alt`/`option`, `shift`.

Supported keys: `a`-`z`, `0`-`9`, `f1`-`f12`, `left`/`right`/`up`/`down`,
`space`, `tab`, `return`, `escape`, `backspace`, `delete`, `home`, `end`,
`pageup`, `pagedown`, `insert`. Aliases: `enter`, `esc`, `del`, `pgup`,
`pgdn`, `ins`. Punctuation keys are not supported, since their codes vary by
keyboard layout.

The syntax is identical on all three platforms. At least one modifier is
required.

Changes take effect within about a second — the daemon re-reads the file while
running, so there is no need to restart it. If the new value cannot be used,
the previously working hotkey is kept (or the built-in default is substituted,
matching what `--check-config` reports).

> **Linux note:** avoid `ctrl+alt+f1` … `ctrl+alt+f12`. Those are reserved for
> switching virtual terminals, so the system consumes them before any
> application sees them — the hotkey registers but never fires.
> `--check-config` warns about this. Use another modifier, e.g.
> `ctrl+shift+f9`.

To see which hotkey is actually in effect — and whether your config parsed:

```bash
clipboard-manager --check-config
```

It exits non-zero if the configured hotkey was rejected. The daemon also warns
on the terminal when you start it with `-d`, since once detached it has no way
to tell you anything.

The data directory (also where `history.txt` and the config file live) is:

| Platform | Location |
|----------|----------|
| macOS | `~/Library/Application Support/ClipboardManager/` |
| Windows | `%APPDATA%\ClipboardManager\` |
| Linux | `$XDG_DATA_HOME/clipboard-manager/` (falls back to `~/.local/share/clipboard-manager/`) |

## macOS: Accessibility permission (for auto-paste)

Selecting an entry always copies it to the clipboard. *Auto-typing* it into the
app you were using additionally requires **Accessibility** permission, because
macOS gates synthesising keystrokes that other applications receive. The hotkey
itself needs no permission.

The daemon triggers the one-time system prompt at startup. If you dismiss it,
grant it later under **System Settings → Privacy & Security → Accessibility**,
then restart the daemon.

Without the permission nothing breaks — selecting an entry still puts it on the
clipboard, you just press paste yourself.

Linux and Windows need no equivalent permission.

## macOS: building a distributable app

The default build above produces a plain CLI binary. To build a real,
double-clickable `Clipboard Manager.app` (and a `.dmg` to share it), configure
with `-DBUILD_MACOS_APP_BUNDLE=ON` in a **separate** build directory (this
flag changes the build output, so keep it out of your regular dev `build/`):

```bash
cmake -S . -B build-app -DCMAKE_BUILD_TYPE=Release -DBUILD_MACOS_APP_BUNDLE=ON
cmake --build build-app --config Release

# Produces build-app/Clipboard Manager.app
open "build-app/Clipboard Manager.app"

# Optional: package it into a .dmg with a drag-to-Applications layout
cd build-app && cpack
```

Double-clicking the app (or anything launched with no arguments and no
terminal attached) automatically starts it in daemon mode — no need to know
about `-d`.

### About the security warning on first launch

This project isn't code-signed or notarized by Apple, which requires a paid
[Apple Developer Program](https://developer.apple.com/programs/) membership
($99/year). Without it, macOS's Gatekeeper will block the app the first time
you open it, with a message like *"Clipboard Manager" cannot be opened
because the developer cannot be verified*. This is expected for an unsigned,
freely-distributed app — to run it anyway:

1. **Right-click** (or Control-click) `Clipboard Manager.app` and choose
   **Open**, then confirm in the dialog that appears (this offers an override
   that a plain double-click doesn't) — **or**
2. Go to **System Settings → Privacy & Security**, scroll down, and click
   **Open Anyway** next to the blocked-app notice.

You only need to do this once per download.

## Project Structure

```
clipboard-manager/
├── src/
│   ├── main.cpp                   # Entry point, CLI parsing, daemon/interactive modes
│   ├── ClipboardManager.h/.cpp    # Core history logic (cross-platform)
│   ├── PopupModel.h/.cpp          # Popup pagination/search, shared by all backends
│   ├── ImageData.h/.cpp           # PNG header, base64, labels for image entries
│   ├── ansi.h                     # Terminal colour helpers for the CLI table
│   └── platform/
│       ├── clipboard_{mac,win,linux}.{mm,cpp}  # Reading/writing the OS clipboard
│       ├── hotkey_spec.{h,cpp}                 # Hotkey syntax + key names (shared)
│       ├── hotkey_{mac,win,linux}.{mm,cpp}     # Hotkey registration + event loop
│       ├── window_{mac,linux,win}.{mm,cpp}     # The popup window
│       ├── service_{unix,win}.cpp              # Daemonizing, IPC, single-instance guard
│       └── paths.{h,cpp}                       # Data dir / config file (cross-platform)
├── tests/                         # CTest suites (see "Testing" below)
├── docker/                        # Linux test/dev containers (see below)
├── packaging/macos/Info.plist.in  # macOS .app bundle metadata template
├── docs/ENGINEERING_NOTES.md      # Bugs hit, options rejected, constraints found
├── learning-files/                # Notes written while building the project
├── CMakeLists.txt
└── README.md
```

Source comments describe what the code does today. `docs/ENGINEERING_NOTES.md`
keeps the history — bugs that were fixed, alternatives that were rejected, and
platform constraints discovered along the way — so that context is available
without cluttering the code.

## Testing this project yourself

- `ctest --test-dir build` runs all five suites on every platform:
  `race_regression` (start/stop shutdown race), `paste_entry_by_content`
  (MRU promotion), `popup_model` (pagination and search), `hotkey_spec`
  (hotkey syntax and key names), and `image_entry` (image history, pasting an
  older image, persistence, size limits). None of them touch the real clipboard or
  need a GUI.
- On Linux, `docker/Dockerfile.linux-gui` builds an interactive test desktop
  (Xvfb + a VNC server) so you can actually see and use the popup without a
  real Linux machine — see that file's header comment for usage.
- `docker/Dockerfile.linux-test` is the headless, scripted equivalent used in
  CI-style verification.
- The GUI container's hotkey can be changed without rebuilding:

  ```bash
  docker run --rm -p 6080:6080 -e CBM_HOTKEY=ctrl+alt+f9 \
      --name cbm-gui clipboard-manager-linux-gui
  ```

  Useful for checking whether a specific key reaches the X11 grab when
  pressed for real. Note that synthesised input (xdotool) and a real keypress
  forwarded over VNC do not always behave identically — see
  `docs/ENGINEERING_NOTES.md` on F-keys.

## Contributing

Pull requests are welcome! Please open an issue first to discuss what you'd like to change.

## License

MIT
