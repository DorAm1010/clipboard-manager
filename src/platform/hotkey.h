#pragma once

#include "ClipboardManager.h"

#include <string>

// Cross-platform declaration for the global-hotkey listener, implemented on
// all three platforms (hotkey_mac.mm, hotkey_linux.cpp, hotkey_win.cpp).
namespace Hotkey
{
    /// What the configured hotkey resolves to, without registering anything.
    struct ConfigStatus
    {
        /// Absolute path of the config file consulted, whether or not it exists.
        std::string configFilePath;

        /// True if that file exists and contains a usable "hotkey" line.
        bool configFileProvidedSpec = false;

        /// The spec that was requested: the file's value if it supplied one,
        /// otherwise the built-in default.
        std::string requestedSpec;

        /// Whether requestedSpec parses into a real modifier+key combination
        /// on THIS platform. The supported key set differs per platform, so
        /// this is deliberately answered by each platform's own parser.
        bool requestedSpecIsValid = false;

        /// The spec that will actually be registered — equal to requestedSpec
        /// when it is valid, otherwise the built-in default.
        std::string effectiveSpec;

        /// Set when the spec parses and registers, yet the platform is known
        /// to intercept it before any application sees it. Empty otherwise.
        /// Such a hotkey would appear to do nothing at all, so it is reported
        /// rather than left to be discovered.
        std::string platformWarning;
    };

    /**
     * @brief Resolve the configured hotkey without registering it.
     *
     * Lets the CLI report configuration problems while still attached to a
     * terminal. Once the daemon has detached, its stdout and stderr go to
     * /dev/null, so a warning printed from the event loop would never be seen.
     */
    ConfigStatus describeConfiguredHotkey();

    /**
     * @brief Register the global hotkey and block, pumping the platform event
     *        loop, until requestStop() is called (from any thread).
     *
     * This MUST run on the same thread that registered the hotkey — on macOS
     * that means the main thread, since Carbon/CoreFoundation event delivery
     * for a process-wide hotkey is tied to that thread's run loop. On Windows,
     * RegisterHotKey associates the hotkey with the calling thread, so the
     * same constraint applies there too.
     *
     * @param manager  The running ClipboardManager. A reference is kept for
     *                 the lifetime of the event loop so the hotkey handler can
     *                 show the popup window with the manager's current history.
     */
    void runEventLoop(ClipboardManager &manager);

    /**
     * @brief Unblock a runEventLoop() call on another thread. Safe to call
     *        from a signal handler or any other thread.
     */
    void requestStop();
}
