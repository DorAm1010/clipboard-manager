#include "PopupModel.h"

#include <algorithm>

namespace
{
    /// Collapse embedded newlines so a multi-line entry occupies exactly one
    /// row. Backends handle over-long single lines themselves (AppKit's
    /// line-break mode, GtkLabel ellipsizing, the list box's own clipping).
    std::string collapseNewlines(const std::string &content)
    {
        std::string collapsed;
        collapsed.reserve(content.size());
        for (char c : content)
        {
            collapsed += (c == '\n' || c == '\r') ? ' ' : c;
        }
        return collapsed;
    }
}

PopupModel::PopupModel(std::string pageNavigationHint)
    : m_pageNavigationHint(std::move(pageNavigationHint))
{
}

void PopupModel::reset()
{
    m_currentPage = 0;
    m_query.clear();
}

void PopupModel::setQuery(std::string query)
{
    m_query = std::move(query);
}

size_t PopupModel::totalPages(size_t entryCount)
{
    return std::max<size_t>(1, (entryCount + kPageSize - 1) / kPageSize);
}

void PopupModel::changePage(const ClipboardManager &manager, int delta)
{
    const size_t pages = totalPages(manager.history().size());

    // Signed arithmetic so stepping back from page 0 does not wrap around
    // through size_t's unsigned range.
    std::ptrdiff_t next = static_cast<std::ptrdiff_t>(m_currentPage) + delta;
    next = std::max<std::ptrdiff_t>(0, std::min(next, static_cast<std::ptrdiff_t>(pages) - 1));
    m_currentPage = static_cast<size_t>(next);
}

PopupModel::View PopupModel::build(const ClipboardManager &manager) const
{
    View view;

    if (isSearching())
    {
        // Searching lists every match at once: narrowing further is a matter
        // of typing more, not paging.
        const std::vector<ClipboardEntry> results = manager.search(m_query);

        if (results.empty())
        {
            view.rows.push_back({"(no matches)", ""});
        }
        else
        {
            view.rows.reserve(results.size());
            for (const ClipboardEntry &entry : results)
            {
                view.rows.push_back({collapseNewlines(entry.content), entry.content});
            }
        }

        view.statusText = std::to_string(results.size()) +
                          (results.size() == 1 ? " match" : " matches");
        return view;
    }

    const std::deque<ClipboardEntry> entries = manager.history(); // newest first
    const size_t pages = totalPages(entries.size());

    if (entries.empty())
    {
        view.rows.push_back({"(clipboard history is empty)", ""});
    }
    else
    {
        const size_t offset = m_currentPage * kPageSize;
        const size_t end = std::min(offset + kPageSize, entries.size());
        view.rows.reserve(end - offset);
        for (size_t i = offset; i < end; ++i)
        {
            view.rows.push_back({collapseNewlines(entries[i].content), entries[i].content});
        }
    }

    view.statusText = "Page " + std::to_string(m_currentPage + 1) + " of " +
                      std::to_string(pages) + m_pageNavigationHint;
    return view;
}
