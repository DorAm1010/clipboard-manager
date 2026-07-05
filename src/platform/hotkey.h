#pragma once

#include "ClipboardManager.h"

// Cross-platform declaration for the global-hotkey listener, implemented on
// all three platforms (hotkey_mac.mm, hotkey_linux.cpp, hotkey_win.cpp).
namespace Hotkey
{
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
