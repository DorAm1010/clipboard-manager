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

    struct HotkeySpec
    {
        UINT modifiers = 0;
        UINT vkCode = 0;
    };

    // Converts a single lowercase letter/digit/space to its Win32 virtual-key
    // code. Returns 0 (an invalid/unused vk code for our purposes) for
    // anything outside the supported set.
    UINT virtualKeyCodeForChar(char c)
    {
        if (c >= 'a' && c <= 'z')
        {
            // VK_A..VK_Z are defined to equal 'A'..'Z' (uppercase ASCII).
            return static_cast<UINT>(std::toupper(static_cast<unsigned char>(c)));
        }
        if (c >= '0' && c <= '9')
        {
            // VK_0..VK_9 are defined to equal '0'..'9' (ASCII digits).
            return static_cast<UINT>(c);
        }
        if (c == ' ')
        {
            return VK_SPACE;
        }
        return 0;
    }

    // Parses a spec string like "cmd+shift+v" into a MOD_* modifier mask and
    // a virtual-key code. Case-insensitive; the last recognized
    // single-character token is treated as the key. Returns vkCode == 0 if
    // the spec has no recognizable key, so the caller can detect and fall
    // back to a default.
    HotkeySpec parseHotkeySpec(const std::string &spec)
    {
        HotkeySpec result;

        std::string lower = spec;
        for (char &c : lower)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }

        std::istringstream iss(lower);
        std::vector<std::string> tokens;
        std::string token;
        while (std::getline(iss, token, '+'))
        {
            tokens.push_back(token);
        }

        for (const auto &t : tokens)
        {
            if (t == "cmd" || t == "command" || t == "win" || t == "super" || t == "meta")
                result.modifiers |= MOD_WIN;
            else if (t == "shift")
                result.modifiers |= MOD_SHIFT;
            else if (t == "option" || t == "alt")
                result.modifiers |= MOD_ALT;
            else if (t == "ctrl" || t == "control")
                result.modifiers |= MOD_CONTROL;
            else if (t == "space")
                result.vkCode = VK_SPACE;
            else if (t.size() == 1)
            {
                UINT vk = virtualKeyCodeForChar(t[0]);
                if (vk != 0)
                {
                    result.vkCode = vk;
                }
            }
            // Unrecognized multi-character tokens (typos, unsupported key
            // names) are silently skipped; an invalid overall spec is caught
            // by the caller checking vkCode/modifiers afterward.
        }

        return result;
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

    const HotkeySpec parsed = parseHotkeySpec(status.requestedSpec);
    status.requestedSpecIsValid = !(parsed.vkCode == 0 || parsed.modifiers == 0);
    status.effectiveSpec = status.requestedSpecIsValid ? status.requestedSpec : kDefaultSpec;

    return status;
}

void Hotkey::runEventLoop(ClipboardManager &manager)
{
    g_hotkeyThreadId.store(GetCurrentThreadId());

    std::string spec = getConfiguredHotkeySpec(kDefaultSpec);
    HotkeySpec parsed = parseHotkeySpec(spec);

    if (parsed.vkCode == 0 || parsed.modifiers == 0)
    {
        std::cerr << "[Hotkey] Invalid or unparseable hotkey config \"" << spec
                  << "\" — falling back to the default (" << kDefaultSpec << ").\n";
        spec = kDefaultSpec;
        parsed = parseHotkeySpec(spec);
    }

    // MOD_NOREPEAT (available since Windows 7) suppresses repeated WM_HOTKEY
    // messages while the combination is held down — without it, holding the
    // hotkey would toggle the popup open/closed repeatedly.
    if (!RegisterHotKey(nullptr, kHotkeyId, parsed.modifiers | MOD_NOREPEAT, parsed.vkCode))
    {
        std::cerr << "[Hotkey] Failed to register global hotkey \"" << spec
                  << "\" (error " << GetLastError() << ") — it may already be "
                     "registered by another application. The daemon continues "
                     "running without it.\n";
        return;
    }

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
            std::cout << "[Hotkey] " << spec << " pressed! Toggling popup...\n"
                      << std::flush;
            PopupWindow::toggle(manager);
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
