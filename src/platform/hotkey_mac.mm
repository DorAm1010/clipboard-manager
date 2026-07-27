/**
 * @file hotkey_mac.mm
 * @brief macOS global hotkey listener using the Carbon Event Manager.
 *
 * Compiled only on macOS (this file is only added to CORE_SOURCES under
 * `if(APPLE)` in CMakeLists.txt).
 *
 * Carbon's RegisterEventHotKey is used rather than the NSEvent global monitor
 * because it requires no permission: it works the moment the process starts,
 * whereas addGlobalMonitorForEventsMatchingMask requires Accessibility. This
 * call has no modern replacement and remains the standard mechanism for
 * global hotkeys on macOS.
 *
 * An NSApplication with NSApplicationActivationPolicyAccessory is created
 * before registering. System-wide key routing goes through the WindowServer,
 * which only talks to processes holding a real GUI connection; a bare
 * command-line binary has none, and the hotkey would never fire without this.
 * Accessory policy gives that connection with no Dock icon and no menu bar.
 *
 * The handler calls PopupWindow::toggle() to show/hide the popup and render
 * its current history — see window_mac.mm.
 *
 * Threading: runEventLoop() must be called on the thread that owns the
 * NSApplication and hotkey event delivery — on macOS, the main thread.
 * requestStop() may be called from any other thread (e.g. the SIGTERM signal
 * handler) to unblock it.
 *
 * Configurable hotkey: the combination is read from the user config file (see
 * paths.h's getConfiguredHotkeySpec()) and parsed by the shared HotkeySpec
 * parser, so every platform accepts exactly the same syntax and key names.
 * This file only maps the resulting platform-neutral key to a Carbon virtual
 * key code. An unparseable spec, or one naming a key macOS cannot express,
 * falls back to the default with a logged warning.
 *
 * See docs/ENGINEERING_NOTES.md for the reasoning behind these choices.
 */

#include "hotkey.h"
#include "window.h"
#include "platform/paths.h"
#include "platform/hotkey_spec.h"

#import <Cocoa/Cocoa.h>
#include <Carbon/Carbon.h>
#include <atomic>
#include <cctype>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    // Set by requestStop() (e.g. from the signal handler's thread) and polled
    // by a CFRunLoopTimer on the main thread (see runEventLoop()).
    //
    // requestStop() performs ONLY this atomic write; it never calls into
    // AppKit. Signals can interrupt malloc or the Objective-C runtime at an
    // arbitrary point, so AppKit calls are unsafe from a signal handler's
    // context. The CFRunLoopTimer performs the actual AppKit work later,
    // during normal execution on the main run loop.
    std::atomic<bool> g_stopRequested{false};

    // The Carbon hotkey callback below is a plain (capture-less) C function
    // so it can convert to the EventHandlerProcPtr the API requires — it
    // cannot capture anything. This file-scope pointer is how it reaches the
    // manager, the same pattern main.cpp already uses for its signal handler.
    ClipboardManager *g_hotkeyManager = nullptr;

    // A human-readable version of the currently-registered hotkey, purely for
    // the startup log line — set once when the hotkey is registered.
    std::string g_hotkeyDisplayName;

    // The combination used when the config file supplies none, or supplies
    // one this platform cannot express.
    const std::string kDefaultSpec = "cmd+shift+v";

    // Translates a platform-neutral key (parsed by HotkeySpec) into Carbon's
    // virtual key code, using the symbolic kVK_* constants rather than
    // hand-transcribed numbers. Carbon's codes are not contiguous — kVK_ANSI_A
    // is 0 while kVK_ANSI_B is 11 — so this has to be an explicit mapping.
    // Returns -1 for a key this platform cannot express.
    int nativeKeyCode(HotkeySpec::Key key)
    {
        using K = HotkeySpec::Key;
        switch (key)
        {
        case K::A: return kVK_ANSI_A;
        case K::B: return kVK_ANSI_B;
        case K::C: return kVK_ANSI_C;
        case K::D: return kVK_ANSI_D;
        case K::E: return kVK_ANSI_E;
        case K::F: return kVK_ANSI_F;
        case K::G: return kVK_ANSI_G;
        case K::H: return kVK_ANSI_H;
        case K::I: return kVK_ANSI_I;
        case K::J: return kVK_ANSI_J;
        case K::K: return kVK_ANSI_K;
        case K::L: return kVK_ANSI_L;
        case K::M: return kVK_ANSI_M;
        case K::N: return kVK_ANSI_N;
        case K::O: return kVK_ANSI_O;
        case K::P: return kVK_ANSI_P;
        case K::Q: return kVK_ANSI_Q;
        case K::R: return kVK_ANSI_R;
        case K::S: return kVK_ANSI_S;
        case K::T: return kVK_ANSI_T;
        case K::U: return kVK_ANSI_U;
        case K::V: return kVK_ANSI_V;
        case K::W: return kVK_ANSI_W;
        case K::X: return kVK_ANSI_X;
        case K::Y: return kVK_ANSI_Y;
        case K::Z: return kVK_ANSI_Z;

        case K::Digit0: return kVK_ANSI_0;
        case K::Digit1: return kVK_ANSI_1;
        case K::Digit2: return kVK_ANSI_2;
        case K::Digit3: return kVK_ANSI_3;
        case K::Digit4: return kVK_ANSI_4;
        case K::Digit5: return kVK_ANSI_5;
        case K::Digit6: return kVK_ANSI_6;
        case K::Digit7: return kVK_ANSI_7;
        case K::Digit8: return kVK_ANSI_8;
        case K::Digit9: return kVK_ANSI_9;

        case K::F1: return kVK_F1;
        case K::F2: return kVK_F2;
        case K::F3: return kVK_F3;
        case K::F4: return kVK_F4;
        case K::F5: return kVK_F5;
        case K::F6: return kVK_F6;
        case K::F7: return kVK_F7;
        case K::F8: return kVK_F8;
        case K::F9: return kVK_F9;
        case K::F10: return kVK_F10;
        case K::F11: return kVK_F11;
        case K::F12: return kVK_F12;

        case K::Left: return kVK_LeftArrow;
        case K::Right: return kVK_RightArrow;
        case K::Up: return kVK_UpArrow;
        case K::Down: return kVK_DownArrow;

        case K::Space: return kVK_Space;
        case K::Tab: return kVK_Tab;
        case K::Return: return kVK_Return;
        case K::Escape: return kVK_Escape;

        // On Apple keyboards the key labelled "delete" backspaces, and
        // forward-delete is a separate code.
        case K::Backspace: return kVK_Delete;
        case K::Delete: return kVK_ForwardDelete;

        case K::Home: return kVK_Home;
        case K::End: return kVK_End;
        case K::PageUp: return kVK_PageUp;
        case K::PageDown: return kVK_PageDown;

        // Apple keyboards have no Insert; Help sits in that position on
        // full-size layouts and carries the code PC keyboards send for Insert.
        case K::Insert: return kVK_Help;

        case K::None: return -1;
        }
        return -1;
    }

    UInt32 nativeModifiers(unsigned modifiers)
    {
        UInt32 mask = 0;
        if (modifiers & HotkeySpec::ModCmd) mask |= cmdKey;
        if (modifiers & HotkeySpec::ModCtrl) mask |= controlKey;
        if (modifiers & HotkeySpec::ModAlt) mask |= optionKey;
        if (modifiers & HotkeySpec::ModShift) mask |= shiftKey;
        return mask;
    }

    // True when the spec parses AND names a key this platform can express.
    bool specIsUsable(const HotkeySpec::Parsed &parsed)
    {
        return parsed.isValid() && nativeKeyCode(parsed.key) >= 0;
    }

    // How often the config file is re-read while running, so an edited hotkey
    // takes effect without restarting the daemon.
    constexpr CFAbsoluteTime kConfigPollSeconds = 1.0;

    EventHotKeyID makeHotkeyId()
    {
        EventHotKeyID id{};
        id.signature = 'CBMH'; // arbitrary 4-char tag, unique to this app
        id.id = 1;
        return id;
    }

    // Registers `spec`, writing the new reference to outRef on success.
    bool registerSpec(const std::string &spec, EventHotKeyRef &outRef)
    {
        const HotkeySpec::Parsed parsed = HotkeySpec::parse(spec);
        if (!specIsUsable(parsed))
        {
            return false;
        }

        EventHotKeyID hotKeyID = makeHotkeyId();
        EventHotKeyRef ref{};
        const OSStatus status = RegisterEventHotKey(
            static_cast<UInt32>(nativeKeyCode(parsed.key)), nativeModifiers(parsed.modifiers),
            hotKeyID, GetApplicationEventTarget(), 0, &ref);

        if (status != noErr)
        {
            return false;
        }

        outRef = ref;
        return true;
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
    g_hotkeyManager = &manager;

    // Creates the NSApplication singleton and establishes the WindowServer
    // connection that global hotkey delivery depends on (see file header).
    [NSApplication sharedApplication];

    // Accessory: no Dock icon, no app menu bar. Right fit for a background
    // daemon that only ever shows a small popup on demand.
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

    // Trigger the one-time Accessibility permission prompt now (if not
    // already granted) so the user sees it right when the daemon starts,
    // rather than being surprised the first time they select a history
    // entry. See window_mac.mm for what this permission is used for.
    PopupWindow::ensureAccessibilityPermission();

    __block EventHotKeyRef hotKeyRef{};

    // Read the user's configured hotkey (see paths.h), falling back to the
    // hardcoded default if unconfigured, unparseable, or invalid.
    std::string spec = getConfiguredHotkeySpec(kDefaultSpec);
    HotkeySpec::Parsed parsed = HotkeySpec::parse(spec);

    if (!specIsUsable(parsed))
    {
        std::cerr << "[Hotkey] Invalid or unusable hotkey config \"" << spec
                  << "\" — falling back to the default (" << kDefaultSpec << ").\n";
        spec = kDefaultSpec;
        parsed = HotkeySpec::parse(spec);
    }
    g_hotkeyDisplayName = spec;

    if (!registerSpec(spec, hotKeyRef))
    {
        std::cerr << "[Hotkey] Failed to register global hotkey \"" << spec
                  << "\". It may already be taken by another application; the "
                     "daemon continues running without it.\n";
        return;
    }

    // Tracks what is currently registered, so the reload check below can tell
    // whether an edited config actually changed anything.
    __block std::string currentSpec = spec;

    EventTypeSpec eventType{};
    eventType.eventClass = kEventClassKeyboard;
    eventType.eventKind = kEventHotKeyPressed;
    InstallApplicationEventHandler(
        [](EventHandlerCallRef, EventRef theEvent, void *) -> OSStatus
        {
            EventHotKeyID hkID{};
            GetEventParameter(theEvent, kEventParamDirectObject, typeEventHotKeyID,
                               nullptr, sizeof(hkID), nullptr, &hkID);
            if (hkID.id == 1 && g_hotkeyManager != nullptr)
            {
                std::cout << "[Hotkey] " << g_hotkeyDisplayName << " pressed! Toggling popup...\n"
                          << std::flush;
                PopupWindow::toggle(*g_hotkeyManager);
            }
            return noErr;
        },
        1, &eventType, nullptr, nullptr);

    std::cout << "[Hotkey] Registered " << spec << ". Listening...\n"
              << std::flush;

    // If a stop was already requested before we got here, skip straight to
    // cleanup rather than entering [NSApp run] at all.
    if (g_stopRequested.load())
    {
        UnregisterEventHotKey(hotKeyRef);
        return;
    }

    __block CFAbsoluteTime lastConfigCheck = CFAbsoluteTimeGetCurrent();

    // This timer serves two purposes on the main run loop: noticing a stop
    // request, and re-reading the config so an edited hotkey takes effect
    // without restarting the daemon.
    //
    // On stop it asks NSApplication to stop and then posts a no-op event to
    // actually wake [NSApp run] — NSApp stop: only takes effect after the run
    // loop processes one more event.
    CFRunLoopTimerRef timer = CFRunLoopTimerCreateWithHandler(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.2, 0.2, 0, 0,
        ^(CFRunLoopTimerRef timerRef)
        {
            if (!g_stopRequested.load())
            {
                const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
                if (now - lastConfigCheck >= kConfigPollSeconds)
                {
                    lastConfigCheck = now;

                    // Compare against the resolved spec rather than the file's
                    // timestamp: it is immune to coarse mtime granularity and
                    // to edits that do not actually change the hotkey.
                    const Hotkey::ConfigStatus status = Hotkey::describeConfiguredHotkey();
                    const std::string desired = status.effectiveSpec;
                    if (desired != currentSpec)
                    {
                        EventHotKeyRef newRef{};
                        if (registerSpec(desired, newRef))
                        {
                            UnregisterEventHotKey(hotKeyRef);
                            hotKeyRef = newRef;
                            currentSpec = desired;
                            g_hotkeyDisplayName = desired;
                            if (!status.requestedSpecIsValid)
                            {
                                std::cerr << "[Hotkey] Config value \"" << status.requestedSpec
                                          << "\" is not usable; falling back to " << desired
                                          << ".\n";
                            }
                            else
                            {
                                std::cout << "[Hotkey] Config changed; now listening for "
                                          << desired << ".\n"
                                          << std::flush;
                            }
                        }
                        else
                        {
                            // Keep the working hotkey rather than ending up with
                            // none. Reported once, because currentSpec is left
                            // unchanged and this would otherwise repeat every second.
                            std::cerr << "[Hotkey] Config changed to \"" << desired
                                      << "\", but it could not be registered; still "
                                         "listening for " << currentSpec << ".\n";
                            currentSpec = desired;
                        }
                    }
                }
            }

            if (g_stopRequested.load())
            {
                [NSApp stop:nil];
                NSEvent *wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                                    location:NSZeroPoint
                                               modifierFlags:0
                                                   timestamp:0
                                                windowNumber:0
                                                     context:nil
                                                     subtype:0
                                                       data1:0
                                                       data2:0];
                [NSApp postEvent:wake atStart:YES];
                CFRunLoopTimerInvalidate(timerRef);
            }
        });
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);

    [NSApp run]; // blocks until requestStop() flips the flag the timer polls

    CFRelease(timer);
    UnregisterEventHotKey(hotKeyRef);
}

void Hotkey::requestStop()
{
    g_stopRequested.store(true);
}
