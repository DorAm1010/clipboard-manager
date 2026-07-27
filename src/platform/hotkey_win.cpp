/**
 * @file hotkey_win.cpp
 * @brief Windows global hotkey listener using RegisterHotKey.
 *
 * Compiled only on Windows (this file is only added to CORE_SOURCES under
 * `elseif(WIN32)` in CMakeLists.txt).
 *
 * Why RegisterHotKey and not a low-level keyboard hook:
 *   RegisterHotKey asks the OS itself to route one specific key+modifier
 *   combination to this thread, system-wide, for as long as the registration
 *   is held — no permission prompt, no elevated privileges, the direct
 *   Windows analogue of macOS's Carbon RegisterEventHotKey (see
 *   hotkey_mac.mm) and Linux's XGrabKey (see hotkey_linux.cpp). A low-level
 *   keyboard hook (SetWindowsHookEx(WH_KEYBOARD_LL, ...)) can do the same
 *   thing but sees every keystroke system-wide, not just the one combination
 *   we care about — needlessly broad for this feature.
 *
 * Threading: passing NULL as the HWND to RegisterHotKey associates the
 * hotkey with the calling THREAD instead of a specific window — WM_HOTKEY
 * is then posted to that thread's message queue, retrieved by an ordinary
 * GetMessage/DispatchMessage loop. This is also why runEventLoop() must run
 * on the same thread that will own the popup window (created lazily by
 * window_win.cpp's PopupWindow::toggle()): window procedures are dispatched
 * through whichever thread's message loop is pumping messages for that
 * window, so both the hotkey and the popup need to share one loop, the same
 * "one thread owns the hotkey and the window" design used on macOS/Linux.
 *
 * Shutdown: requestStop() may be called from any other thread (e.g. the
 * signal handler's thread for Ctrl+C). PostThreadMessage(threadId, WM_QUIT,
 * ...) is the standard, thread-safe way to unblock another thread's
 * GetMessage loop — no polling needed here, unlike the CFRunLoopTimer /
 * select()-timeout idioms macOS and Linux use, since Win32's message queue
 * natively supports being woken from another thread. g_hotkeyThreadId is
 * recorded at the top of runEventLoop() so requestStop() knows where to
 * post; g_stopRequested is also set so a requestStop() that arrives before
 * runEventLoop() starts (or before the thread ID is recorded) still causes
 * an immediate exit rather than being silently dropped.
 *
 * Configurable hotkey: same spec-string format as macOS/Linux
 * ("cmd+shift+v"), read via paths.h's getConfiguredHotkeySpec(). "cmd"/
 * "command" maps to MOD_WIN (the Windows key), the closest equivalent of a
 * Command key. Supported single-character keys: a-z, 0-9, and space. Unlike
 * Carbon's kVK_* constants or X11's XStringToKeysym(), no lookup table is
 * needed at all here — Win32 virtual-key codes for 'A'-'Z' and '0'-'9' are
 * defined to equal their ASCII values, so the uppercased character IS the
 * virtual-key code.
 */

#include "hotkey.h"
#include "window.h"
#include "platform/paths.h"
#include "platform/hotkey_spec.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cctype>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    constexpr int kHotkeyId = 1; // arbitrary, unique within this process

    // Set by requestStop() and checked both before entering the message loop
    // (in case a stop was requested before we got here) and as a fallback if
    // g_hotkeyThreadId hasn't been recorded yet.
    std::atomic<bool> g_stopRequested{false};

    // Recorded at the top of runEventLoop() so requestStop() (called from
    // another thread) knows which thread's message queue to post WM_QUIT to.
    std::atomic<DWORD> g_hotkeyThreadId{0};

    // The combination used when the config file supplies none, or
    // supplies one this platform cannot parse.
    const std::string kDefaultSpec = "cmd+shift+v";

    // Translates a platform-neutral key (parsed by HotkeySpec) into a Win32
    // virtual-key code. VK_A..VK_Z and VK_0..VK_9 are defined to equal their
    // uppercase ASCII values, so letters and digits need no table.
    // Returns 0 for a key this platform cannot express.
    UINT nativeKeyCode(HotkeySpec::Key key)
    {
        using K = HotkeySpec::Key;

        const int value = static_cast<int>(key);
        if (value >= static_cast<int>(K::A) && value <= static_cast<int>(K::Z))
        {
            return static_cast<UINT>('A' + (value - static_cast<int>(K::A)));
        }
        if (value >= static_cast<int>(K::Digit0) && value <= static_cast<int>(K::Digit9))
        {
            return static_cast<UINT>('0' + (value - static_cast<int>(K::Digit0)));
        }

        switch (key)
        {
        case K::F1: return VK_F1;
        case K::F2: return VK_F2;
        case K::F3: return VK_F3;
        case K::F4: return VK_F4;
        case K::F5: return VK_F5;
        case K::F6: return VK_F6;
        case K::F7: return VK_F7;
        case K::F8: return VK_F8;
        case K::F9: return VK_F9;
        case K::F10: return VK_F10;
        case K::F11: return VK_F11;
        case K::F12: return VK_F12;

        case K::Left: return VK_LEFT;
        case K::Right: return VK_RIGHT;
        case K::Up: return VK_UP;
        case K::Down: return VK_DOWN;

        case K::Space: return VK_SPACE;
        case K::Tab: return VK_TAB;
        case K::Return: return VK_RETURN;
        case K::Escape: return VK_ESCAPE;
        case K::Backspace: return VK_BACK;
        case K::Delete: return VK_DELETE;
        case K::Home: return VK_HOME;
        case K::End: return VK_END;
        case K::PageUp: return VK_PRIOR;
        case K::PageDown: return VK_NEXT;
        case K::Insert: return VK_INSERT;

        default: return 0;
        }
    }

    UINT nativeModifiers(unsigned modifiers)
    {
        UINT mask = 0;
        // Windows has no Command key; MOD_WIN is the closest equivalent.
        if (modifiers & HotkeySpec::ModCmd) mask |= MOD_WIN;
        if (modifiers & HotkeySpec::ModCtrl) mask |= MOD_CONTROL;
        if (modifiers & HotkeySpec::ModAlt) mask |= MOD_ALT;
        if (modifiers & HotkeySpec::ModShift) mask |= MOD_SHIFT;
        return mask;
    }

    // True when the spec parses AND names a key this platform can express.
    bool specIsUsable(const HotkeySpec::Parsed &parsed)
    {
        return parsed.isValid() && nativeKeyCode(parsed.key) != 0;
    }

    // How often the config file is re-read while running, so an edited hotkey
    // takes effect without restarting the daemon.
    constexpr UINT kConfigPollMs = 1000;

    // Registers `spec` under kHotkeyId. Any previous registration of that id
    // must already have been released, since the id can only be held once.
    //
    // MOD_NOREPEAT (Windows 7+) suppresses repeated WM_HOTKEY messages while
    // the combination is held down; without it, holding the hotkey would
    // toggle the popup open and closed repeatedly.
    bool registerSpec(const std::string &spec)
    {
        const HotkeySpec::Parsed parsed = HotkeySpec::parse(spec);
        if (!specIsUsable(parsed))
        {
            return false;
        }
        return RegisterHotKey(nullptr, kHotkeyId,
                              nativeModifiers(parsed.modifiers) | MOD_NOREPEAT,
                              nativeKeyCode(parsed.key)) != 0;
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

    status.requestedSpecIsValid = specIsUsable(HotkeySpec::parse(status.requestedSpec));
    status.effectiveSpec = status.requestedSpecIsValid ? status.requestedSpec : kDefaultSpec;

    return status;
}

void Hotkey::runEventLoop(ClipboardManager &manager)
{
    g_hotkeyThreadId.store(GetCurrentThreadId());

    std::string spec = getConfiguredHotkeySpec(kDefaultSpec);
    HotkeySpec::Parsed parsed = HotkeySpec::parse(spec);

    if (!specIsUsable(parsed))
    {
        std::cerr << "[Hotkey] Invalid or unusable hotkey config \"" << spec
                  << "\" — falling back to the default (" << kDefaultSpec << ").\n";
        spec = kDefaultSpec;
        parsed = HotkeySpec::parse(spec);
    }

    if (!registerSpec(spec))
    {
        std::cerr << "[Hotkey] Failed to register global hotkey \"" << spec
                  << "\" (error " << GetLastError() << ") — it may already be "
                     "registered by another application. The daemon continues "
                     "running without it.\n";
        return;
    }

    // Tracks what is currently registered, so the reload check can tell
    // whether an edited config actually changed anything.
    std::string currentSpec = spec;

    PopupWindow::ensureAccessibilityPermission();

    std::cout << "[Hotkey] Registered " << spec << ". Listening...\n"
              << std::flush;

    // If a stop was already requested before we got here, skip straight to
    // cleanup rather than entering the message loop at all.
    if (g_stopRequested.load())
    {
        UnregisterHotKey(nullptr, kHotkeyId);
        return;
    }

    // GetMessage blocks indefinitely, so a timer is needed to wake the loop
    // for the periodic config check. A NULL-window timer posts WM_TIMER
    // straight to this thread's queue.
    const UINT_PTR configTimer = SetTimer(nullptr, 0, kConfigPollMs, nullptr);

    MSG msg;
    BOOL result;
    while ((result = GetMessage(&msg, nullptr, 0, 0)) != 0)
    {
        if (result == -1)
        {
            break; // GetMessage error
        }
        if (msg.message == WM_HOTKEY && msg.wParam == kHotkeyId)
        {
            std::cout << "[Hotkey] " << currentSpec << " pressed! Toggling popup...\n"
                      << std::flush;
            PopupWindow::toggle(manager);
        }
        else if (msg.message == WM_TIMER && msg.wParam == configTimer)
        {
            // Compare the resolved spec rather than the file's timestamp: it
            // is immune to coarse mtime granularity and to edits that do not
            // actually change the hotkey.
            const Hotkey::ConfigStatus status = Hotkey::describeConfiguredHotkey();
            const std::string desired = status.effectiveSpec;
            if (desired != currentSpec)
            {
                // The id can only be held once, so the old registration has to
                // go before the new one is attempted.
                UnregisterHotKey(nullptr, kHotkeyId);

                if (registerSpec(desired))
                {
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
                }
                else if (registerSpec(currentSpec))
                {
                    // Put the working hotkey back rather than ending up with
                    // none. Reported once, since currentSpec advances below.
                    std::cerr << "[Hotkey] Config changed to \"" << desired
                              << "\", but it could not be registered; still "
                                 "listening for " << currentSpec << ".\n";
                }
                else
                {
                    std::cerr << "[Hotkey] Config changed to \"" << desired
                              << "\", which could not be registered, and the "
                                 "previous hotkey could not be restored. The "
                                 "popup hotkey is now inactive.\n";
                }
                currentSpec = desired;
            }
        }
        else
        {
            // Dispatches messages for the popup window and its child
            // controls (search box, list) once PopupWindow::toggle() has
            // created them — they live on this same thread.
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }

    if (configTimer != 0)
    {
        KillTimer(nullptr, configTimer);
    }
    UnregisterHotKey(nullptr, kHotkeyId);
}

void Hotkey::requestStop()
{
    g_stopRequested.store(true);

    DWORD threadId = g_hotkeyThreadId.load();
    if (threadId != 0)
    {
        PostThreadMessage(threadId, WM_QUIT, 0, 0);
    }
}
