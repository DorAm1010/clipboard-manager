/**
 * @file hotkey_linux.cpp
 * @brief Linux (X11) global hotkey listener using XGrabKey.
 *
 * Compiled only on Linux (this file is only added to CORE_SOURCES under
 * `elseif(UNIX)` in CMakeLists.txt).
 *
 * Why XGrabKey and not something higher-level:
 *   XGrabKey asks the X server itself to route one specific key+modifier
 *   combination to this client, system-wide, for as long as the grab is held
 *   — the direct X11 analogue of macOS's Carbon RegisterEventHotKey (see
 *   hotkey_mac.mm), and for the same reason: no permission prompt, no
 *   Accessibility-style dialog. X11's security model is far more permissive
 *   than macOS's TCC by default, so this works the moment the process opens a
 *   display connection.
 *
 * The NumLock/CapsLock trap (a well-known X11 gotcha, easy to miss):
 *   XGrabKey matches the modifier state EXACTLY. If we grab only Mod4Mask
 *   (Super), the grab silently never fires while NumLock or CapsLock happens
 *   to be toggled on, because the X server reports those as extra bits in the
 *   event's modifier state. The fix every X11 hotkey utility uses is to grab
 *   the same combination multiple times, once for each combination of the
 *   "ignored" lock modifiers being on or off (see forEachLockVariant below).
 *
 * Wayland caveat:
 *   This only works on X11 (or an XWayland-hosted session where the
 *   compositor still runs an X server for compatibility) — Wayland's security
 *   model deliberately blocks arbitrary clients from grabbing global keys.
 *   XOpenDisplay() failing is the signal we use to detect "no X11 available"
 *   and log a pointer to the Wayland workaround (a compositor-level custom
 *   shortcut invoking this binary) rather than crash.
 *
 * Threading: runEventLoop() blocks the calling thread pumping X11 events
 * until requestStop() (from any other thread) sets the atomic flag it polls.
 * There is no threading requirement tying the grab to a specific thread the
 * way Carbon/CoreFoundation does on macOS — X11 event delivery is tied to the
 * Display connection, not the OS thread — but we still run it on main()'s
 * daemon thread for consistency with the macOS design and to keep this
 * project's threading model uniform across platforms.
 *
 * Configurable hotkey: same spec-string format as macOS ("cmd+shift+v"),
 * read via paths.h's getConfiguredHotkeySpec() so the config FILE format
 * doesn't need to differ per platform — only the parsing of modifier names
 * into platform masks differs. "cmd"/"command" maps to Mod4Mask (the Super /
 * Windows / Meta key), the closest Linux equivalent of a Command key; "super"
 * / "meta" / "win" are also accepted as more natural Linux spellings of the
 * same modifier. Supported keys: a-z, 0-9, and space, via X11's
 * XStringToKeysym() — a general-purpose name-to-keysym lookup, so (unlike
 * Carbon's kVK_* constants) no hand-written per-character table is needed.
 *
 * GTK integration: unlike a typical GTK application, this file does not call
 * gtk_main(). It owns the single event loop for the whole daemon: a select()
 * call that watches BOTH the raw X11 connection used for the hotkey grab
 * above AND GDK's own X11 connection (opened by gtk_init_check() below), so
 * it wakes up promptly for either a hotkey press or a popup-window UI event
 * (click, keystroke), then pumps gtk_main_iteration() to let GTK actually
 * process whatever's pending — see the loop in runEventLoop() below. This
 * avoids pulling in GLib's g_io_add_watch main-loop machinery while still
 * interleaving both event sources correctly on one thread.
 *
 * gtk_init_check() is used rather than gtk_init() because gtk_init() aborts
 * the process when it cannot open a display, which would defeat the graceful
 * degradation described above. If GTK fails to initialise, gtkReady stays
 * false: the hotkey grab and daemon keep working and PopupWindow::toggle() is
 * never called.
 */

#include "hotkey.h"
#include "window.h"
#include "platform/paths.h"
#include "platform/hotkey_spec.h"

#include <X11/Xlib.h>
#include <X11/keysym.h>

#include <gtk/gtk.h>
#include <gdk/gdkx.h>

#include <sys/select.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <algorithm>
#include <cctype>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    // Set by requestStop() (e.g. from the signal handler's thread) and polled
    // by the select()-with-timeout loop in runEventLoop(). Same "atomic flag,
    // polled on a short timer" idiom already used for the IPC accept loop in
    // service_unix.cpp and for hotkey_mac.mm's CFRunLoopTimer.
    std::atomic<bool> g_stopRequested{false};

    // Set by the temporary X error handler installed around the XGrabKey
    // calls, so a failed grab (e.g. another client already owns this exact
    // combination) can be detected and reported instead of the default Xlib
    // error handler tearing down the whole process.
    std::atomic<bool> g_grabError{false};

    int hotkeyErrorHandler(Display *, XErrorEvent *)
    {
        g_grabError.store(true);
        return 0;
    }

    // The combination used when the config file supplies none, or supplies
    // one this platform cannot express.
    const std::string kDefaultSpec = "cmd+shift+v";

    // Translates a platform-neutral key (parsed by HotkeySpec) into an X11
    // KeySym. Letters and digits map to their ASCII-valued keysyms; everything
    // else uses the symbolic XK_* constants.
    KeySym nativeKeySym(HotkeySpec::Key key)
    {
        using K = HotkeySpec::Key;

        const int value = static_cast<int>(key);
        if (value >= static_cast<int>(K::A) && value <= static_cast<int>(K::Z))
        {
            return XK_a + (value - static_cast<int>(K::A));
        }
        if (value >= static_cast<int>(K::Digit0) && value <= static_cast<int>(K::Digit9))
        {
            return XK_0 + (value - static_cast<int>(K::Digit0));
        }

        switch (key)
        {
        case K::F1: return XK_F1;
        case K::F2: return XK_F2;
        case K::F3: return XK_F3;
        case K::F4: return XK_F4;
        case K::F5: return XK_F5;
        case K::F6: return XK_F6;
        case K::F7: return XK_F7;
        case K::F8: return XK_F8;
        case K::F9: return XK_F9;
        case K::F10: return XK_F10;
        case K::F11: return XK_F11;
        case K::F12: return XK_F12;

        case K::Left: return XK_Left;
        case K::Right: return XK_Right;
        case K::Up: return XK_Up;
        case K::Down: return XK_Down;

        case K::Space: return XK_space;
        case K::Tab: return XK_Tab;
        case K::Return: return XK_Return;
        case K::Escape: return XK_Escape;
        case K::Backspace: return XK_BackSpace;
        case K::Delete: return XK_Delete;
        case K::Home: return XK_Home;
        case K::End: return XK_End;
        case K::PageUp: return XK_Page_Up;
        case K::PageDown: return XK_Page_Down;
        case K::Insert: return XK_Insert;

        default: return NoSymbol;
        }
    }

    unsigned int nativeModifiers(unsigned modifiers)
    {
        unsigned int mask = 0;
        // X11 has no Command key; Mod4 is Super/Meta, the closest equivalent.
        if (modifiers & HotkeySpec::ModCmd) mask |= Mod4Mask;
        if (modifiers & HotkeySpec::ModCtrl) mask |= ControlMask;
        if (modifiers & HotkeySpec::ModAlt) mask |= Mod1Mask;
        if (modifiers & HotkeySpec::ModShift) mask |= ShiftMask;
        return mask;
    }

    // True when the spec parses AND names a key this platform can express.
    bool specIsUsable(const HotkeySpec::Parsed &parsed)
    {
        return parsed.isValid() && nativeKeySym(parsed.key) != NoSymbol;
    }

    // How often the config file is re-read while running, so an edited hotkey
    // takes effect without restarting the daemon.
    constexpr double kConfigPollSeconds = 1.0;

    // One registration: the keycode and modifier mask actually grabbed.
    struct ActiveGrab
    {
        KeyCode keycode = 0;
        unsigned int modifiers = 0;
    };

    // The grab is taken once per combination of the ignorable lock modifiers
    // (see numLockMask()) so it still fires regardless of NumLock/CapsLock.
    void forEachLockVariant(unsigned int numLock, const std::function<void(unsigned int)> &fn)
    {
        for (unsigned int ignored : {0u, static_cast<unsigned int>(LockMask), numLock,
                                     numLock | static_cast<unsigned int>(LockMask)})
        {
            fn(ignored);
        }
    }

    void ungrab(Display *display, Window root, unsigned int numLock, const ActiveGrab &grab)
    {
        if (grab.keycode == 0)
        {
            return;
        }
        forEachLockVariant(numLock, [&](unsigned int ignored) {
            XUngrabKey(display, grab.keycode, grab.modifiers | ignored, root);
        });
    }

    // Grabs `spec`, writing the resulting registration to outGrab on success.
    bool grabSpec(Display *display, Window root, unsigned int numLock,
                  const std::string &spec, ActiveGrab &outGrab)
    {
        const HotkeySpec::Parsed parsed = HotkeySpec::parse(spec);
        if (!specIsUsable(parsed))
        {
            return false;
        }

        const KeyCode keycode = XKeysymToKeycode(display, nativeKeySym(parsed.key));
        if (keycode == 0)
        {
            return false;
        }
        const unsigned int mods = nativeModifiers(parsed.modifiers);

        g_grabError.store(false);
        XErrorHandler previousHandler = XSetErrorHandler(hotkeyErrorHandler);
        forEachLockVariant(numLock, [&](unsigned int ignored) {
            XGrabKey(display, keycode, mods | ignored, root, False, GrabModeAsync, GrabModeAsync);
        });
        // XGrabKey is asynchronous — a rejected grab arrives as an X error
        // event, not a return value. XSync flushes any pending errors to the
        // handler before g_grabError is checked.
        XSync(display, False);
        XSetErrorHandler(previousHandler);

        if (g_grabError.load())
        {
            // Undo whichever variants did succeed, so a failed attempt leaves
            // nothing behind.
            forEachLockVariant(numLock, [&](unsigned int ignored) {
                XUngrabKey(display, keycode, mods | ignored, root);
            });
            XSync(display, False);
            return false;
        }

        outGrab = ActiveGrab{keycode, mods};
        return true;
    }

    // Finds which modifier mask bit X11 has assigned to NumLock on this
    // keyboard, so runEventLoop() can grab the hotkey with and without it.
    // Returns 0 (no extra bit to account for) if NumLock isn't mapped to any
    // modifier, which is a valid and harmless outcome.
    unsigned int numLockMask(Display *display)
    {
        unsigned int mask = 0;
        XModifierKeymap *modmap = XGetModifierMapping(display);
        if (!modmap)
        {
            return 0;
        }

        KeyCode numLockCode = XKeysymToKeycode(display, XK_Num_Lock);
        if (numLockCode != 0)
        {
            for (int mod = 0; mod < 8; ++mod)
            {
                for (int k = 0; k < modmap->max_keypermod; ++k)
                {
                    if (modmap->modifiermap[mod * modmap->max_keypermod + k] == numLockCode)
                    {
                        mask = (1u << mod);
                    }
                }
            }
        }

        XFreeModifiermap(modmap);
        return mask;
    }
}

Hotkey::ConfigStatus Hotkey::describeConfiguredHotkey()
{
    ConfigStatus status;
    status.configFilePath = getConfigFilePath();

    // A sentinel distinguishes "the file supplied this" from "the file was
    // absent or had no hotkey line", which getConfiguredHotkeySpec() answers
    // only by handing the default straight back.
    const std::string sentinel = "\x01no-config\x01";
    const std::string fromFile = getConfiguredHotkeySpec(sentinel);

    status.configFileProvidedSpec = (fromFile != sentinel);
    status.requestedSpec = status.configFileProvidedSpec ? fromFile : kDefaultSpec;

    const HotkeySpec::Parsed parsed = HotkeySpec::parse(status.requestedSpec);
    status.requestedSpecIsValid = specIsUsable(parsed);
    status.effectiveSpec = status.requestedSpecIsValid ? status.requestedSpec : kDefaultSpec;

    // Ctrl+Alt+F1..F12 is the long-standing virtual-terminal switch on Linux.
    // The system consumes it before any X client's grab, so registration
    // succeeds and the hotkey then never fires — indistinguishable from a
    // broken app unless it is called out.
    const bool isCtrlAlt =
        (parsed.modifiers & HotkeySpec::ModCtrl) && (parsed.modifiers & HotkeySpec::ModAlt);
    const int keyValue = static_cast<int>(parsed.key);
    const bool isFunctionKey = keyValue >= static_cast<int>(HotkeySpec::Key::F1) &&
                               keyValue <= static_cast<int>(HotkeySpec::Key::F12);
    if (status.requestedSpecIsValid && isCtrlAlt && isFunctionKey)
    {
        status.platformWarning =
            "On Linux, Ctrl+Alt+F1 through Ctrl+Alt+F12 are reserved for switching "
            "virtual terminals.\n"
            "         The system consumes them before any application sees them, so this "
            "hotkey will\n"
            "         register successfully but never fire. Use a different modifier, "
            "e.g. ctrl+shift+" +
            HotkeySpec::keyName(parsed.key) + ".";
    }

    return status;
}

void Hotkey::runEventLoop(ClipboardManager &manager)
{
    Display *display = XOpenDisplay(nullptr);
    if (!display)
    {
        std::cerr << "[Hotkey] Could not open an X11 display — the popup hotkey will "
                     "not work. If you're on a Wayland session without XWayland, "
                     "global hotkeys need a compositor-level custom shortcut instead "
                     "(see the project docs). The daemon continues running without it.\n";
        return;
    }

    // gtk_init_check() opens GDK's own (separate) X11 connection and returns
    // false instead of aborting if it can't — see the file header for why
    // that matters here. A failure only disables the popup window; the raw
    // hotkey grab below is unaffected.
    int gtkArgc = 0;
    bool gtkReady = gtk_init_check(&gtkArgc, nullptr);
    if (!gtkReady)
    {
        std::cerr << "[Hotkey] GTK failed to initialize — the popup window will not be "
                     "shown, but the hotkey will still be registered and logged. The "
                     "daemon continues running.\n";
    }
    else
    {
        PopupWindow::ensureAccessibilityPermission();
    }

    std::string spec = getConfiguredHotkeySpec(kDefaultSpec);
    HotkeySpec::Parsed parsed = HotkeySpec::parse(spec);

    if (!specIsUsable(parsed))
    {
        std::cerr << "[Hotkey] Invalid or unusable hotkey config \"" << spec
                  << "\" — falling back to the default (" << kDefaultSpec << ").\n";
        spec = kDefaultSpec;
        parsed = HotkeySpec::parse(spec);
    }

    Window root = DefaultRootWindow(display);
    const unsigned int numLock = numLockMask(display);

    ActiveGrab activeGrab;
    if (!grabSpec(display, root, numLock, spec, activeGrab))
    {
        std::cerr << "[Hotkey] Failed to register global hotkey \"" << spec
                  << "\" — it may already be grabbed by another application "
                     "(window manager, another instance, etc.), or name a key "
                     "this keyboard layout lacks. The daemon continues running "
                     "without it.\n";
        XCloseDisplay(display);
        return;
    }

    std::string currentSpec = spec;

    std::cout << "[Hotkey] Registered " << spec << ". Listening...\n"
              << std::flush;

    const int xfd = ConnectionNumber(display);
    // GDK's own X11 connection (separate from the raw one above), watched
    // too so popup-window UI events (clicks, keystrokes) get serviced
    // promptly rather than waiting for the periodic timeout below.
    const int gdkFd = gtkReady ? ConnectionNumber(GDK_DISPLAY_XDISPLAY(gdk_display_get_default())) : -1;

    auto lastConfigCheck = std::chrono::steady_clock::now();

    while (!g_stopRequested.load())
    {
        while (XPending(display) > 0)
        {
            XEvent event;
            XNextEvent(display, &event);
            if (event.type == KeyPress)
            {
                // Mask off the lock modifiers we deliberately grabbed on top
                // of, so the comparison below only looks at the modifiers the
                // user actually configured.
                const unsigned int relevantMods = event.xkey.state & ~(LockMask | numLock);
                if (event.xkey.keycode == activeGrab.keycode &&
                    relevantMods == activeGrab.modifiers)
                {
                    std::cout << "[Hotkey] " << currentSpec << " pressed! Toggling popup...\n"
                              << std::flush;
                    if (gtkReady)
                    {
                        PopupWindow::toggle(manager);
                    }
                }
            }
        }

        if (gtkReady)
        {
            while (gtk_events_pending())
            {
                gtk_main_iteration();
            }
        }

        if (g_stopRequested.load())
        {
            break;
        }

        // Re-read the config periodically so an edited hotkey takes effect
        // without restarting the daemon. Comparing the resolved spec rather
        // than the file's timestamp is immune to coarse mtime granularity and
        // to edits that do not change the hotkey.
        {
            const auto nowTime = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(nowTime - lastConfigCheck).count() >= kConfigPollSeconds)
            {
                lastConfigCheck = nowTime;

                const Hotkey::ConfigStatus status = Hotkey::describeConfiguredHotkey();
                const std::string desired = status.effectiveSpec;
                if (desired != currentSpec)
                {
                    ActiveGrab newGrab;
                    if (grabSpec(display, root, numLock, desired, newGrab))
                    {
                        ungrab(display, root, numLock, activeGrab);
                        activeGrab = newGrab;
                        if (!status.requestedSpecIsValid)
                        {
                            std::cerr << "[Hotkey] Config value \"" << status.requestedSpec
                                      << "\" is not usable; falling back to " << desired << ".\n";
                        }
                        else
                        {
                            std::cout << "[Hotkey] Config changed; now listening for "
                                      << desired << ".\n"
                                      << std::flush;
                        }
                        if (!status.platformWarning.empty())
                        {
                            std::cerr << "[Hotkey] " << status.platformWarning << "\n";
                        }
                    }
                    else
                    {
                        // Keep the working grab rather than ending up with
                        // none. currentSpec is still advanced so this is
                        // reported once instead of every second.
                        std::cerr << "[Hotkey] Config changed to \"" << desired
                                  << "\", but it could not be registered; still "
                                     "listening for " << currentSpec << ".\n";
                    }
                    currentSpec = desired;
                }
            }
        }

        // Block on the X11 connection file descriptor(s) with a timeout, so
        // this loop stays idle (no busy-polling) but still wakes up
        // periodically to re-check g_stopRequested even with no events
        // arriving — same "poll a flag on a short timer" idiom used
        // elsewhere in this project (service_unix.cpp's IPC accept loop,
        // hotkey_mac.mm's CFRunLoopTimer).
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(xfd, &fds);
        int maxfd = xfd;
        if (gdkFd >= 0)
        {
            FD_SET(gdkFd, &fds);
            maxfd = std::max(maxfd, gdkFd);
        }
        struct timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200000; // 200ms
        select(maxfd + 1, &fds, nullptr, nullptr, &tv);
    }

    ungrab(display, root, numLock, activeGrab);
    XCloseDisplay(display);
}

void Hotkey::requestStop()
{
    g_stopRequested.store(true);
}
