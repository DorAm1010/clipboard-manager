# Clipboard Manager

A lightweight, cross-platform clipboard history manager written in C++.
Copy anything — the manager quietly records it — then press a global
hotkey anywhere on your system to search, browse, and paste from your
history.

## Features

- Background daemon that polls the clipboard and keeps up to 50 recent entries
- **Global hotkey popup** (default `Cmd/Ctrl+Shift+V`, configurable) showing your
  history in a small window, paginated 10 entries per page
- **Live search** as you type
- Click or press Enter to paste an entry — it's promoted to the top of your
  history and, on all three platforms, auto-typed into whatever app you were
  using (no manual paste keystroke needed)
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
clipboard-manager -H          # print current history and exit
clipboard-manager --kill      # stop the running daemon
clipboard-manager             # (no daemon running) interactive terminal mode
```

Once the daemon is running, press the hotkey (default **Cmd+Shift+V** on macOS,
**Ctrl+Shift+V** on Windows/Linux — "Cmd" maps to the Super/Windows key on
those platforms) anywhere on your system to open the popup:

- **Arrow keys** move the selection, **Enter** or a click pastes it
- **Left/Right** flip pages
- **"s"** jumps focus to the search box; type to filter live
- **Escape**, or clicking outside the popup, dismisses it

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
│   ├── main.cpp                  # Entry point, CLI parsing, daemon/interactive modes
│   ├── ClipboardManager.h/.cpp    # Core history logic (cross-platform)
│   └── platform/
│       ├── clipboard_{mac,win,linux}.{mm,cpp}  # Reading/writing the OS clipboard
│       ├── hotkey_{mac,win,linux}.{mm,cpp}     # Global hotkey registration + event loop
│       ├── window_{mac,linux,win}.{mm,cpp}     # The popup window
│       ├── service_{unix,win}.cpp              # Daemonizing, IPC, single-instance guard
│       └── paths.{h,cpp}                       # Data dir / config file (cross-platform)
├── packaging/macos/Info.plist.in # macOS .app bundle metadata template
├── tests/                        # CTest unit tests
├── docker/                       # Linux test/dev containers (see below)
├── docs/ENGINEERING_NOTES.md     # Bugs hit, options rejected, constraints found
├── CMakeLists.txt
└── README.md
```

Source comments describe what the code does today. `docs/ENGINEERING_NOTES.md`
keeps the history — bugs that were fixed, alternatives that were rejected, and
platform constraints discovered along the way — so that context is available
without cluttering the code.

## Testing this project yourself

- `ctest --test-dir build` runs the unit test suite (all platforms).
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
