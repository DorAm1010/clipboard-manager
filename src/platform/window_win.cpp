/**
 * @file window_win.cpp
 * @brief Windows popup window shown/hidden by the global hotkey, built with
 *        native Win32 controls.
 *
 * Compiled only on Windows (added to CORE_SOURCES only under `elseif(WIN32)`
 * in CMakeLists.txt).
 *
 * Why plain Win32 controls (EDIT + LISTBOX + STATIC) and not a toolkit:
 *   Unlike X11 (see window_linux.cpp's header comment for why that port
 *   needed GTK), Win32 already provides real, built-in widgets — a real
 *   list box and a real text-entry control — with no extra dependency, the
 *   same "native per-OS" approach used for macOS's Cocoa controls. No new
 *   library, no new link dependency: everything here lives in user32.dll,
 *   already linked.
 *
 * Feature parity with window_mac.mm / window_linux.cpp:
 *   - A plain LISTBOX control as the list. Its own default keyboard handling
 *     already does Up/Down row navigation with no extra code, exactly like
 *     NSTableView/GtkListBox — only Enter (activate), Escape (dismiss),
 *     Left/Right (change page), and "s" (jump to search) need to be added,
 *     done here by SUBCLASSING the control's window procedure (the classic
 *     SetWindowLongPtr(GWLP_WNDPROC, ...) technique — pure user32, no extra
 *     comctl32 dependency for SetWindowSubclass) and calling the original
 *     procedure for everything else.
 *   - Row activation is content-based (activateRow/pasteEntryByContent), not
 *     index-based, for the same reason as macOS/Linux: search results have
 *     no direct position in the full history. g_rowRawContents is the
 *     parallel array of exact original text, indexed the same as the
 *     visible LISTBOX rows.
 *   - A single mouse click activates a row: intercepted via WM_LBUTTONDOWN
 *     in the subclass — call the original procedure first (so the built-in
 *     click-to-select behavior runs and updates the selection), then read
 *     the now-current selection and activate it. This mirrors the "quick
 *     palette" single-click behavior on macOS/Linux.
 *   - Up/Down/Enter/Escape are also intercepted on the search EDIT control
 *     (same subclassing technique) so they still work identically while
 *     typing a query — moving the LISTBOX's selection directly via
 *     LB_SETCURSEL without moving keyboard focus off the edit control,
 *     mirroring CBMSearchFieldDelegate on macOS / on_search_key_press on
 *     Linux. Every other key falls through to the edit control's normal
 *     text editing via CallWindowProc.
 *   - EM_SETCUEBANNER gives the search box the "click 's' to search for an
 *     entry" hint text — the Win32 equivalent of NSSearchField's
 *     placeholderString / GtkEntry's placeholder-text.
 *   - Selecting a row promotes it to the front of history via
 *     ClipboardManager::pasteEntryByContent(), hides the window, and
 *     synthesizes a Ctrl+V keystroke via SendInput() so it lands in
 *     whatever window was focused before the popup opened — the Win32
 *     analogue of macOS's CGEventPost / Linux's XTestFakeKeyEvent. No
 *     permission gate is needed for this on Windows, unlike macOS's
 *     Accessibility prompt (PopupWindow::ensureAccessibilityPermission() is
 *     accordingly a no-op here, kept only so callers don't need an #ifdef).
 *     A short delay (via SetTimer, the Win32 analogue of dispatch_after/
 *     g_timeout_add) gives the OS a moment to hand focus back to the
 *     previous window before the keystroke is sent.
 *   - Click outside to dismiss: WM_ACTIVATE with wParam == WA_INACTIVE means
 *     a DIFFERENT top-level window just became active — the Win32 analogue
 *     of NSWindowDidResignKeyNotification / GTK's focus-out-event. (A child
 *     control gaining focus within this SAME window does not fire this —
 *     that's WM_SETFOCUS/WM_KILLFOCUS on the child instead, so switching
 *     between the search box and the list does not falsely dismiss it.)
 *   - Both the search query and the current page reset on every fresh open,
 *     and the list (not the search box) is the default focus target.
 *
 * Threading: every function here runs on the same thread as
 * Hotkey::runEventLoop()'s message loop (see hotkey_win.cpp) — there is no
 * cross-thread window access to guard against.
 */

#include "window.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h> // EM_SETCUEBANNER

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    constexpr wchar_t kWindowClassName[] = L"ClipboardManagerPopup";
    constexpr UINT_PTR kPasteTimerId = 1;
    constexpr UINT kPasteDelayMs = 50; // see file header re: focus hand-back timing

    HWND g_hwnd = nullptr;
    HWND g_listBox = nullptr;
    HWND g_searchEdit = nullptr;
    HWND g_statusLabel = nullptr;

    WNDPROC g_originalListBoxProc = nullptr;
    WNDPROC g_originalSearchEditProc = nullptr;

    // The manager the currently-displayed history came from. Set each time
    // PopupWindow::toggle() runs; read later, asynchronously, from window
    // procedure callbacks well after toggle() has returned — the same
    // pattern g_hotkeyManager/g_manager use in the other platforms' files.
    ClipboardManager *g_manager = nullptr;

    // Entries shown per page, and which page (0-based) is currently
    // displayed. Matches the project's agreed pagination spec: 10/page, 5
    // pages, 50 max. Only meaningful when g_searchQuery is empty.
    constexpr size_t kPageSize = 10;
    size_t g_currentPage = 0;

    // Current search box text, kept in sync via EN_CHANGE. Empty means "not
    // searching" — show the paginated full history instead.
    std::string g_searchQuery;

    // Parallel array to the visible LISTBOX rows: g_rowRawContents[i] is the
    // exact original text of the entry shown at row i, used to activate by
    // content rather than position (see file header). A placeholder row
    // ("(clipboard history is empty)" / "(no matches)") has no corresponding
    // entry here, so activateRow() on it is naturally a no-op.
    std::vector<std::string> g_rowRawContents;

    size_t totalPages(size_t totalEntries)
    {
        return std::max<size_t>(1, (totalEntries + kPageSize - 1) / kPageSize);
    }

    // Format one history entry for a list row. Embedded newlines are
    // collapsed to a space so one entry never visually spans multiple rows.
    std::string formatEntry(const ClipboardEntry &entry)
    {
        std::string collapsed;
        collapsed.reserve(entry.content.size());
        for (char c : entry.content)
        {
            collapsed += (c == '\n' || c == '\r') ? ' ' : c;
        }
        return collapsed;
    }

    // UTF-8 -> UTF-16 conversion, needed everywhere Win32's wide ("W") APIs
    // are used, since the rest of this project works in UTF-8 std::string.
    std::wstring toWide(const std::string &s)
    {
        if (s.empty())
        {
            return {};
        }
        int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring result(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), result.data(), len);
        return result;
    }

    std::string toUtf8(const std::wstring &s)
    {
        if (s.empty())
        {
            return {};
        }
        int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
        std::string result(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), result.data(), len, nullptr, nullptr);
        return result;
    }

    // Sends a system-wide Ctrl+V via SendInput, as if the user had physically
    // pressed it.
    void synthesizePasteKeystroke()
    {
        INPUT inputs[4] = {};

        inputs[0].type = INPUT_KEYBOARD;
        inputs[0].ki.wVk = VK_CONTROL;

        inputs[1].type = INPUT_KEYBOARD;
        inputs[1].ki.wVk = 'V';

        inputs[2].type = INPUT_KEYBOARD;
        inputs[2].ki.wVk = 'V';
        inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;

        inputs[3].type = INPUT_KEYBOARD;
        inputs[3].ki.wVk = VK_CONTROL;
        inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;

        SendInput(4, inputs, sizeof(INPUT));
    }

    // Copies the entry shown at row `index` (looked up by its exact text —
    // see the file header for why this is content-based, not index-based) to
    // the system clipboard, hides the popup, and — after a short delay —
    // auto-pastes it into whatever window was focused before the popup
    // opened.
    void activateRow(int index)
    {
        if (index < 0 || g_manager == nullptr ||
            static_cast<size_t>(index) >= g_rowRawContents.size())
        {
            // Includes the "(clipboard history is empty)" / "(no matches)"
            // placeholder row, which has no corresponding rawContents entry.
            return;
        }

        const std::string content = g_rowRawContents[static_cast<size_t>(index)];

        if (g_manager->pasteEntryByContent(content))
        {
            ShowWindow(g_hwnd, SW_HIDE);
            SetTimer(g_hwnd, kPasteTimerId, kPasteDelayMs, nullptr);
        }
        // pasteEntryByContent() returning false means the underlying entry
        // vanished between being shown and being activated (e.g. evicted by
        // the 50-entry cap) — an accepted, rare edge case. Leave the popup open.
    }

    void activateSelectedRow()
    {
        LRESULT sel = SendMessageW(g_listBox, LB_GETCURSEL, 0, 0);
        if (sel != LB_ERR)
        {
            activateRow(static_cast<int>(sel));
        }
    }

    void refreshHistory(ClipboardManager &manager);

    // Switches page by `delta` (+1 = next, -1 = previous), clamped to
    // [0, totalPages-1] — no wraparound. Only ever invoked while the
    // LISTBOX has keyboard focus (see ListBoxSubclassProc).
    void changePage(ClipboardManager &manager, int delta)
    {
        auto entries = manager.history();
        size_t pages = totalPages(entries.size());

        std::ptrdiff_t next = static_cast<std::ptrdiff_t>(g_currentPage) + delta;
        next = std::max<std::ptrdiff_t>(0, std::min(next, static_cast<std::ptrdiff_t>(pages) - 1));

        g_currentPage = static_cast<size_t>(next);
        refreshHistory(manager);
    }

    // Moves the LISTBOX's selection by `delta` without moving keyboard focus
    // off the search box — mirrors the moveSelection() helpers in
    // window_mac.mm/window_linux.cpp. LB_SETCURSEL auto-scrolls the newly
    // selected row into view, so (unlike the GTK port) no manual scroll
    // computation is needed here.
    void moveSelection(int delta)
    {
        LRESULT count = SendMessageW(g_listBox, LB_GETCOUNT, 0, 0);
        if (count == LB_ERR || count == 0)
        {
            return;
        }
        LRESULT current = SendMessageW(g_listBox, LB_GETCURSEL, 0, 0);
        LRESULT next = (current == LB_ERR ? 0 : current) + delta;
        next = std::max<LRESULT>(0, std::min(next, count - 1));
        SendMessageW(g_listBox, LB_SETCURSEL, static_cast<WPARAM>(next), 0);
    }

    // Intercepts Enter/Escape/Left/Right/"s" when the LIST has keyboard
    // focus, and a real mouse click (WM_LBUTTONDOWN) to activate a row.
    // Every other message is passed to the original list box procedure —
    // notably Up/Down, which the control already handles by itself.
    LRESULT CALLBACK ListBoxSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_KEYDOWN)
        {
            switch (wParam)
            {
            case VK_RETURN:
                activateSelectedRow();
                return 0;
            case VK_ESCAPE:
                ShowWindow(g_hwnd, SW_HIDE);
                return 0;
            case VK_LEFT:
                if (g_manager != nullptr)
                {
                    changePage(*g_manager, -1);
                }
                return 0;
            case VK_RIGHT:
                if (g_manager != nullptr)
                {
                    changePage(*g_manager, +1);
                }
                return 0;
            case 'S':
                // Shift is allowed (matches macOS/Linux's modifier policy);
                // Ctrl/Alt are not, so this doesn't steal e.g. Ctrl+S.
                if (!(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000))
                {
                    SetFocus(g_searchEdit);
                    return 0;
                }
                break;
            default:
                break;
            }
        }
        else if (msg == WM_LBUTTONDOWN)
        {
            // Let the default procedure handle the click first (it updates
            // LB_GETCURSEL based on click position), then activate whatever
            // is now selected — the "quick palette" single-click behavior.
            LRESULT result = CallWindowProc(g_originalListBoxProc, hwnd, msg, wParam, lParam);
            activateSelectedRow();
            return result;
        }

        return CallWindowProc(g_originalListBoxProc, hwnd, msg, wParam, lParam);
    }

    // Intercepts Up/Down/Return/Escape while the search box has focus, the
    // same four commands the other platforms' search-field delegates
    // intercept. Every other key (typing, Left/Right/Backspace for cursor
    // movement) falls through to the edit control's normal text editing.
    LRESULT CALLBACK SearchEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_KEYDOWN)
        {
            switch (wParam)
            {
            case VK_RETURN:
                activateSelectedRow();
                return 0;
            case VK_ESCAPE:
                ShowWindow(g_hwnd, SW_HIDE);
                return 0;
            case VK_UP:
                moveSelection(-1);
                return 0;
            case VK_DOWN:
                moveSelection(+1);
                return 0;
            default:
                break;
            }
        }

        return CallWindowProc(g_originalSearchEditProc, hwnd, msg, wParam, lParam);
    }

    // Main window procedure: handles click-outside-dismiss (WM_ACTIVATE),
    // hiding rather than destroying on close, the search box's live-filter
    // notification, and the delayed auto-paste timer.
    LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_ACTIVATE:
            // WA_INACTIVE means a DIFFERENT top-level window just became
            // active — the Win32 analogue of NSWindowDidResignKeyNotification
            // / GTK's focus-out-event (see file header). A child control
            // within this same window gaining focus does not trigger this.
            if (LOWORD(wParam) == WA_INACTIVE)
            {
                ShowWindow(hwnd, SW_HIDE);
            }
            return 0;

        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE && reinterpret_cast<HWND>(lParam) == g_searchEdit)
            {
                wchar_t buffer[1024];
                GetWindowTextW(g_searchEdit, buffer, static_cast<int>(std::size(buffer)));
                g_searchQuery = toUtf8(buffer);
                if (g_manager != nullptr)
                {
                    refreshHistory(*g_manager);
                }
            }
            return 0;

        case WM_TIMER:
            if (wParam == kPasteTimerId)
            {
                KillTimer(hwnd, kPasteTimerId);
                synthesizePasteKeystroke();
            }
            return 0;

        case WM_CLOSE:
            // We reuse this single instance for the life of the daemon (same
            // as the other platforms' panel/window reuse) — hide rather than
            // destroy it if the user somehow triggers a close (e.g. Alt+F4).
            ShowWindow(hwnd, SW_HIDE);
            return 0;

        default:
            break;
        }

        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void registerWindowClassOnce()
    {
        static bool registered = false;
        if (registered)
        {
            return;
        }

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.lpfnWndProc = MainWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kWindowClassName;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassExW(&wc);
        registered = true;
    }

    // Lazily creates the window (search box + list + status label) the
    // first time it's needed.
    void buildWindow()
    {
        registerWindowClassOnce();

        constexpr int kWindowWidth = 420;
        constexpr int kWindowHeight = 360;

        g_hwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_TOPMOST, // no taskbar entry; always on top
            kWindowClassName, L"Clipboard History",
            WS_POPUP | WS_CAPTION | WS_SYSMENU, // fixed size: no WS_THICKFRAME/WS_MAXIMIZEBOX
            CW_USEDEFAULT, CW_USEDEFAULT, kWindowWidth, kWindowHeight,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

        g_searchEdit = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
            8, 8, kWindowWidth - 32, 24,
            g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_searchEdit, EM_SETCUEBANNER, TRUE,
                    reinterpret_cast<LPARAM>(L"click 's' to search for an entry"));
        g_originalSearchEditProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(g_searchEdit, GWLP_WNDPROC,
                              reinterpret_cast<LONG_PTR>(SearchEditSubclassProc)));

        g_listBox = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"LISTBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_HASSTRINGS,
            8, 40, kWindowWidth - 32, kWindowHeight - 100,
            g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        g_originalListBoxProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(g_listBox, GWLP_WNDPROC,
                              reinterpret_cast<LONG_PTR>(ListBoxSubclassProc)));

        g_statusLabel = CreateWindowExW(
            0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_CENTER,
            8, kWindowHeight - 52, kWindowWidth - 32, 20,
            g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    }

    // Adds one row to the LISTBOX, encoded as UTF-16 (Win32's native string
    // format) from the UTF-8 std::string the rest of this project uses.
    void addRow(const std::string &label)
    {
        std::wstring wide = toWide(label);
        SendMessageW(g_listBox, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide.c_str()));
    }

    // Re-reads history/search results from the manager and refreshes the
    // list, updates the status label, and pre-selects the first row so
    // arrow keys/Enter work immediately without requiring an initial click.
    // Called whenever the displayed content should change: a fresh open,
    // after Left/Right switches pages, or after the search query changes.
    void refreshHistory(ClipboardManager &manager)
    {
        SendMessageW(g_listBox, LB_RESETCONTENT, 0, 0);
        g_rowRawContents.clear();

        std::string statusText;

        if (!g_searchQuery.empty())
        {
            auto results = manager.search(g_searchQuery); // unordered by position, no cap

            if (results.empty())
            {
                addRow("(no matches)");
            }
            else
            {
                for (const auto &entry : results)
                {
                    addRow(formatEntry(entry));
                    g_rowRawContents.push_back(entry.content);
                }
            }

            statusText = std::to_string(results.size()) + (results.size() == 1 ? " match" : " matches");
        }
        else
        {
            auto entries = manager.history(); // newest first (MRU)
            size_t pages = totalPages(entries.size());

            if (entries.empty())
            {
                addRow("(clipboard history is empty)");
            }
            else
            {
                size_t offset = g_currentPage * kPageSize;
                size_t end = std::min(offset + kPageSize, entries.size());
                for (size_t i = offset; i < end; ++i)
                {
                    addRow(formatEntry(entries[i]));
                    g_rowRawContents.push_back(entries[i].content);
                }
            }

            statusText = "Page " + std::to_string(g_currentPage + 1) + " of " +
                         std::to_string(pages) + "  (<- / ->)";
        }

        SetWindowTextW(g_statusLabel, toWide(statusText).c_str());
        SendMessageW(g_listBox, LB_SETCURSEL, 0, 0);
    }
}

void PopupWindow::ensureAccessibilityPermission()
{
    // No-op on Windows: SendInput (used for auto-paste, see
    // synthesizePasteKeystroke() above) has no permission-gate counterpart
    // to macOS's Accessibility/TCC system for a normal, non-elevated process
    // synthesizing input for itself/other same-privilege windows. Kept as a
    // real function (not an #ifdef'd-out call at the site) purely so callers
    // can invoke it unconditionally across platforms.
}

void PopupWindow::toggle(ClipboardManager &manager)
{
    g_manager = &manager;

    if (g_hwnd == nullptr)
    {
        buildWindow();
    }

    if (IsWindowVisible(g_hwnd))
    {
        ShowWindow(g_hwnd, SW_HIDE);
    }
    else
    {
        g_currentPage = 0;    // every fresh open starts on page 1
        g_searchQuery.clear(); // ...and with no active search query
        SetWindowTextW(g_searchEdit, L"");

        refreshHistory(manager);

        // Re-center each time it's shown, in case display config changed.
        RECT workArea{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
        RECT wndRect{};
        GetWindowRect(g_hwnd, &wndRect);
        int width = wndRect.right - wndRect.left;
        int height = wndRect.bottom - wndRect.top;
        int x = workArea.left + ((workArea.right - workArea.left) - width) / 2;
        int y = workArea.top + ((workArea.bottom - workArea.top) - height) / 2;
        SetWindowPos(g_hwnd, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE);

        ShowWindow(g_hwnd, SW_SHOW);
        SetForegroundWindow(g_hwnd);
        // The list, not the search box, is the default focus target —
        // arrows/Enter/click work directly on it immediately. Press "s" to
        // switch focus to the search box and start a query (see
        // ListBoxSubclassProc).
        SetFocus(g_listBox);
    }
}
