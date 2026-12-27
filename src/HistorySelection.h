#pragma once

#include "ClipboardManager.h"

#include <cstddef>
#include <deque>
#include <string>
#include <vector>

/**
 * @brief The grammar for choosing history entries by number.
 *
 * Shared by `--clear`, the interactive `c` command and the daemon's delete
 * request, so all three accept exactly the same input:
 *
 *     3          one entry
 *     2-5        an inclusive range
 *     1,3,5-7    a comma list of numbers and ranges, in any order
 *
 * Numbers are 1-based and count from the newest entry, matching the numbered
 * output of `--history` and the order of the popup. Spaces around items are
 * ignored. Overlapping items are merged.
 *
 * Nothing here touches the history itself: parse() checks syntax only, and
 * resolve() checks bounds against a size the caller supplies. That keeps the
 * whole grammar testable without a clipboard, a daemon or a file.
 */
namespace HistorySelection
{
    /// One item of a selection: a single number (first == last) or a range.
    struct Item
    {
        std::size_t first = 0; ///< 1-based, inclusive. 0 is never valid.
        std::size_t last = 0;  ///< 1-based, inclusive.
        std::string text;      ///< As the user wrote it, trimmed, for messages.
    };

    enum class ParseError
    {
        None,
        EmptyItem,  ///< Nothing between two commas, or an empty selection.
        NotANumber, ///< An item is not a number or a NUMBER-NUMBER range.
        Reversed,   ///< A range whose start is after its end, e.g. 5-3.
    };

    struct ParseResult
    {
        ParseError error = ParseError::None;
        std::string offendingItem; ///< The item that failed, as written.
        std::vector<Item> items;

        bool ok() const { return error == ParseError::None; }
    };

    /**
     * @brief Check the syntax of a selection.
     *
     * A number too large to represent is still a number, so it parses
     * successfully and is reported by resolve() as out of range — the user
     * typed a valid number, just not one that exists.
     */
    ParseResult parse(const std::string &spec);

    struct Resolution
    {
        /// Zero-based positions, sorted ascending, without duplicates.
        std::vector<std::size_t> indices;

        /// Items that reach past either end of the history. When non-empty,
        /// `indices` is empty: a selection is applied all or nothing.
        std::vector<Item> outOfRange;

        bool ok() const { return outOfRange.empty(); }
    };

    /// Check every item against a history of @p historySize entries.
    Resolution resolve(const std::vector<Item> &items, std::size_t historySize);

    /// Zero-based positions of the entries matching a search, ascending.
    /// Uses ClipboardManager::matchesSearch(), the popup's own definition.
    std::vector<std::size_t> matching(const std::deque<ClipboardEntry> &entries,
                                      const std::string &keyword);

    /**
     * @brief The compact 1-based form of a set of zero-based positions.
     *
     * {0,1,2,4} becomes "1-3,5". Used both on the wire to the daemon and in
     * messages, and always parses back to the same set.
     */
    std::string format(const std::vector<std::size_t> &zeroBasedIndices);

    /// Items as the user wrote them, joined for a message: "11, 14-20".
    std::string describe(const std::vector<Item> &items);
}
