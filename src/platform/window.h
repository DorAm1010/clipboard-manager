#pragma once

#include "ClipboardManager.h"

// Cross-platform declaration for the popup window, implemented on all three
// platforms (window_mac.mm, window_linux.cpp, window_win.cpp).
namespace PopupWindow
{
    /**
     * @brief Show the popup window if it is hidden (refreshing its content
     *        from the manager's current history first), hide it if visible.
     *
     * Must be called on the same thread the hotkey run loop lives on (see
     * hotkey_mac.mm / hotkey_linux.cpp / hotkey_win.cpp).
     */
    void toggle(ClipboardManager &manager);

    /**
     * @brief Trigger macOS's one-time Accessibility permission prompt if this
     *        app hasn't been granted it yet. Needed for auto-paste (see
     *        window_mac.mm); harmless to call if permission is already
     *        granted (a no-op check in that case). Call once at daemon
     *        startup, before any hotkey can fire. A genuine no-op on Linux
     *        and Windows, which have no equivalent permission gate — kept
     *        as a real function on every platform so callers don't need an
     *        #ifdef at the call site.
     */
    void ensureAccessibilityPermission();
}
