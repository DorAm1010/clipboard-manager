#pragma once

#include "ClipboardManager.h"

#include <string>
#include <vector>

/**
 * @brief Platform-independent state and content of the hotkey popup.
 *
 * The popup behaves identically on macOS, Linux and Windows: the same
 * pagination, the same live search, the same status line and placeholder
 * text. Only the widgets differ. This class owns all of that shared
 * behaviour so the three window backends contain nothing but widget
 * construction and event plumbing.
 *
 * It holds the view state (current page, current search query) and turns a
 * ClipboardManager's history into a ready-to-render View. It performs no I/O
 * and touches no UI toolkit, which also makes it directly unit-testable —
 * see tests/popup_model_test.cpp.
 *
 * Typical use by a backend:
 *   - PopupModel::reset()      when the popup is opened
 *   - PopupModel::setQuery()   when the search text changes
 *   - PopupModel::changePage() on Left/Right
 *   - PopupModel::build()      to (re)populate the list and status label
 */
class PopupModel
{
public:
    /// One visible list row.
    struct Row
    {
        /// Text to display, with embedded newlines collapsed to spaces.
        std::string display;

        /// The entry's ClipboardEntry::key(), used to activate it by identity
        /// rather than by position (search results have no stable position in
        /// the full history). For a text entry this is its exact original
        /// text; for an image, a hash-based key, so two images with the same
        /// label are still told apart. Pass it to
        /// ClipboardManager::pasteEntryByKey().
        ///
        /// Empty for a placeholder row such as "(no matches)". A real entry
        /// can never have an empty key, because the poll loop never stores
        /// empty clipboard content — so an empty value unambiguously means
        /// "nothing to activate here".
        std::string key;
    };

    /// Everything a backend needs to render one refresh.
    struct View
    {
        std::vector<Row> rows;
        std::string statusText;
    };

    /// Entries shown per page. With ClipboardManager's 50-entry cap this
    /// yields at most 5 pages.
    static constexpr size_t kPageSize = 10;

    /**
     * @param pageNavigationHint  Appended to the paginated status line to
     *                            show which keys change page, e.g.
     *                            "  (← / →)". Passed in because backends that
     *                            cannot rely on the arrow glyphs rendering use
     *                            an ASCII form instead.
     */
    explicit PopupModel(std::string pageNavigationHint);

    /// Return to the state a freshly opened popup should show: first page, no
    /// active search.
    void reset();

    /// Replace the active search query. An empty query means "not searching",
    /// which restores the paginated view of the full history.
    void setQuery(std::string query);

    const std::string &query() const { return m_query; }

    /// True while a search is active, in which case pagination is suspended
    /// and all matches are listed at once.
    bool isSearching() const { return !m_query.empty(); }

    size_t currentPage() const { return m_currentPage; }

    /**
     * @brief Move by @p delta pages, clamped to the valid range.
     *
     * No wraparound: paging past either end stays put. Has no visible effect
     * while a search is active, since that view is not paginated.
     */
    void changePage(const ClipboardManager &manager, int delta);

    /// Build the rows and status line for the current state.
    View build(const ClipboardManager &manager) const;

    /// Number of pages needed for @p entryCount entries, at least 1 so an
    /// empty history still reads "Page 1 of 1".
    static size_t totalPages(size_t entryCount);

private:
    std::string m_pageNavigationHint;
    std::string m_query;
    size_t m_currentPage = 0;
};
