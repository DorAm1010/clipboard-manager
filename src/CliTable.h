#pragma once

#include "ClipboardManager.h"

#include <chrono>
#include <cstddef>
#include <ostream>
#include <string>
#include <vector>

/**
 * @brief Terminal rendering of history entries for the CLI.
 *
 * Used by `--history`, the interactive mode's commands, and the preview shown
 * before a deletion, so every listing the user can act on looks the same and
 * numbers entries the same way.
 */
namespace CliTable
{
    /// Local time as "HH:MM:SS".
    std::string formatTime(const std::chrono::system_clock::time_point &tp);

    /**
     * @brief Collapse a string to one line and shorten it for display.
     *
     * Line breaks become a "⏎" marker, tabs become spaces, and every other
     * control character (C0, DEL, C1) becomes a visible stand-in such as "␛",
     * so untrusted clipboard text can never drive the terminal. The result is
     * cut to at most @p maxLen display columns (UTF-8 aware: a character is
     * never split), with "..." appended when shortened.
     */
    std::string truncate(const std::string &s, std::size_t maxLen = 72);

    /**
     * @brief Print entries as a box-drawn table with #, Time and Content columns.
     *
     * @param numbers  The number to show for each entry, 1-based. These must be
     *                 the entries' positions in the full history whenever the
     *                 list is a subset (search results, a deletion preview):
     *                 the user types these numbers back into `p` and `c`, which
     *                 act on history positions. Empty means 1..N.
     */
    void print(std::ostream &out, const std::string &heading,
               const std::vector<ClipboardEntry> &entries,
               const std::vector<std::size_t> &numbers = {});
}
