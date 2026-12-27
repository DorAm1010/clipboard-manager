#include "ClipboardManager.h"
#include "ImageData.h"

#include <thread>
#include <chrono>
#include <iostream>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <system_error>
#include <cstdio>

// ─── File-format helpers ──────────────────────────────────────────────────────
//
// The on-disk / on-wire format is one entry per line: TIMESTAMP|content.
//
// Image entries are saved to disk as "I|TIMESTAMP|<base64 PNG>". Text lines
// always start with a digit, so the "I|" prefix is unambiguous, and an older
// build that predates images skips these lines (its timestamp parse fails)
// instead of misreading them. The IPC form (serializeHistory) never carries
// image bytes: images go over the wire as an ordinary text line holding their
// label.
// Because the line is split on '\n', any newline inside the copied text would
// corrupt the format (one entry would span several lines). To avoid that we
// escape newlines to the two-character sequence "\n" on the way out, and undo
// it on the way back in. A literal backslash is escaped first so the mapping
// is reversible.

namespace
{
    // ASCII-lowercase a copy of the string. Used to make search case-insensitive.
    // (This folds A-Z only; full Unicode case folding is out of scope here.)
    std::string toLower(const std::string &s)
    {
        std::string out;
        out.reserve(s.size());
        for (unsigned char c : s) // unsigned char: std::tolower is UB on negative values
            out += static_cast<char>(std::tolower(c));
        return out;
    }

    // Replace each '\\' with "\\\\" and each '\n' with "\\n".
    std::string escapeNewlines(const std::string &s)
    {
        std::string out;
        out.reserve(s.size());
        for (char c : s)
        {
            if (c == '\\')
                out += "\\\\";
            else if (c == '\n')
                out += "\\n";
            else
                out += c;
        }
        return out;
    }

    // Reverse escapeNewlines(): turn "\\n" back into '\n' and "\\\\" into '\\'.
    std::string unescapeNewlines(const std::string &s)
    {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i)
        {
            if (s[i] == '\\' && i + 1 < s.size())
            {
                char next = s[i + 1];
                if (next == 'n')
                {
                    out += '\n';
                    ++i;
                    continue;
                }
                if (next == '\\')
                {
                    out += '\\';
                    ++i;
                    continue;
                }
            }
            out += s[i];
        }
        return out;
    }
}

// ─── ClipboardEntry ───────────────────────────────────────────────────────────

bool ClipboardEntry::makeImage(std::string pngBytes, ClipboardEntry &out)
{
    uint32_t width = 0, height = 0;
    if (pngBytes.size() > ImageData::kMaxImageBytes ||
        !ImageData::pngDimensions(pngBytes, width, height) ||
        static_cast<uint64_t>(width) * height > ImageData::kMaxImagePixels)
    {
        return false;
    }

    ClipboardEntry entry(ImageData::label(width, height, pngBytes.size()));
    entry.kind = EntryKind::Image;
    entry.imageHash = ImageData::hash64(pngBytes);
    entry.png = std::make_shared<const std::string>(std::move(pngBytes));
    out = std::move(entry);
    return true;
}

std::string ClipboardEntry::textKey(const std::string &text)
{
    // See key() in the header: escaping text that starts with \x01 keeps the
    // text and image key spaces disjoint.
    if (!text.empty() && text[0] == '\x01')
        return "\x01text:" + text;
    return text;
}

std::string ClipboardEntry::key() const
{
    if (!isImage())
        return textKey(content);

    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(imageHash));
    return std::string("\x01image:") + hex;
}

// ─── Constructor / Destructor ─────────────────────────────────────────────────

ClipboardManager::ClipboardManager(size_t maxHistory, unsigned int pollIntervalMs)
    : m_maxHistory(maxHistory), m_pollIntervalMs(pollIntervalMs) {}

ClipboardManager::~ClipboardManager()
{
    // Defensively stop the loop in case the caller forgot to call stop()
    // before destroying the object. The caller is still responsible for
    // joining any thread that is running start().
    stop();
}

// ─── Public API ───────────────────────────────────────────────────────────────

void ClipboardManager::saveHistory(const std::string &path) const
{
    std::lock_guard<std::mutex> lock(m_mutex);

    // Written to a temporary file and renamed over the real one, so a crash
    // or full disk mid-write leaves the previous history intact rather than a
    // truncated file. This matters because the history is saved after every
    // deletion, not only at shutdown.
    const std::string tempPath = path + ".tmp";
    {
        std::ofstream outFile(tempPath, std::ios::trunc);
        if (!outFile)
        {
            return;
        }

        // Clipboard history routinely contains secrets (passwords, tokens),
        // so the file must be readable only by its owner (POSIX 0600). Set
        // before any content is written. On Windows owner-only ACLs are
        // managed differently and this is a best-effort no-op.
        std::error_code ec;
        std::filesystem::permissions(
            tempPath,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
            std::filesystem::perm_options::replace,
            ec);

        for (const auto &entry : m_history)
        {
            if (entry.isImage())
            {
                outFile << "I|" << std::chrono::system_clock::to_time_t(entry.timestamp)
                        << "|" << ImageData::base64Encode(*entry.png) << "\n";
                continue;
            }
            outFile << std::chrono::system_clock::to_time_t(entry.timestamp)
                    << "|" << escapeNewlines(entry.content)
                    << "\n";
        }

        outFile.flush();
        if (!outFile)
        {
            outFile.close();
            std::filesystem::remove(tempPath, ec);
            return;
        }
    }

    std::error_code renameError;
    std::filesystem::rename(tempPath, path, renameError);
    if (renameError)
    {
        std::error_code ignored;
        std::filesystem::remove(tempPath, ignored);
    }
}

std::string ClipboardManager::serializeHistory() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::ostringstream oss;
    for (const auto &entry : m_history)
    {
        oss << std::chrono::system_clock::to_time_t(entry.timestamp)
            << "|" << escapeNewlines(entry.content) << "\n";
    }
    return oss.str();
}

bool ClipboardManager::matchesSearch(const ClipboardEntry &entry, const std::string &keyword)
{
    return toLower(entry.content).find(toLower(keyword)) != std::string::npos;
}

HistorySnapshot ClipboardManager::snapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return HistorySnapshot{m_version, m_history};
}

RemoveStatus ClipboardManager::removeEntries(const std::vector<std::size_t> &indices,
                                             std::uint64_t expectedVersion)
{
    std::vector<std::size_t> sorted(indices);
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_version != expectedVersion)
    {
        return RemoveStatus::HistoryChanged;
    }
    if (!sorted.empty() && sorted.back() >= m_history.size())
    {
        return RemoveStatus::OutOfRange;
    }

    // Highest position first, so each erase leaves the positions still to be
    // erased unchanged.
    for (auto it = sorted.rbegin(); it != sorted.rend(); ++it)
    {
        m_history.erase(m_history.begin() + static_cast<std::ptrdiff_t>(*it));
    }

    // m_lastSeen is deliberately left alone: if the deleted entry is still on
    // the system clipboard, the poller must not treat it as a fresh copy.
    ++m_version;
    return RemoveStatus::Removed;
}

std::string ClipboardManager::serializeSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::ostringstream oss;
    oss << "V " << m_version << "\n";
    for (const auto &entry : m_history)
    {
        oss << std::chrono::system_clock::to_time_t(entry.timestamp)
            << "|" << escapeNewlines(entry.content) << "\n";
    }
    return oss.str();
}

bool ClipboardManager::parseSnapshot(const std::string &wire, HistorySnapshot &out)
{
    std::istringstream in(wire);
    std::string line;
    if (!std::getline(in, line) || line.compare(0, 2, "V ") != 0)
    {
        return false;
    }

    HistorySnapshot parsed;
    try
    {
        std::size_t consumed = 0;
        parsed.version = std::stoull(line.substr(2), &consumed);
        if (consumed != line.size() - 2)
        {
            return false;
        }
    }
    catch (const std::exception &)
    {
        return false;
    }

    while (std::getline(in, line))
    {
        const std::size_t pipe = line.find('|');
        if (pipe == std::string::npos)
        {
            continue;
        }
        try
        {
            const std::time_t timestamp = std::stoll(line.substr(0, pipe));
            parsed.entries.emplace_back(unescapeNewlines(line.substr(pipe + 1)));
            parsed.entries.back().timestamp = std::chrono::system_clock::from_time_t(timestamp);
        }
        catch (const std::exception &)
        {
            continue;
        }
    }

    out = std::move(parsed);
    return true;
}

void ClipboardManager::loadHistory(const std::string &path)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    std::ifstream inFile(path);
    if (!inFile)
        return;

    std::deque<ClipboardEntry> newHistory;
    std::string line;
    while (std::getline(inFile, line))
    {
        // Image line: I|TIMESTAMP|<base64 PNG>. Anything wrong with it (bad
        // timestamp, bad base64, not a PNG, over the size cap) skips just
        // this entry, like a malformed text line.
        if (line.compare(0, 2, "I|") == 0)
        {
            const size_t sep = line.find('|', 2);
            if (sep == std::string::npos)
                continue;
            try
            {
                const std::time_t timestamp = std::stoll(line.substr(2, sep - 2));
                std::string png;
                ClipboardEntry entry{std::string{}};
                if (!ImageData::base64Decode(line.substr(sep + 1), png) ||
                    !ClipboardEntry::makeImage(std::move(png), entry))
                {
                    continue;
                }
                entry.timestamp = std::chrono::system_clock::from_time_t(timestamp);
                newHistory.push_back(std::move(entry));
            }
            catch (const std::exception &)
            {
                continue;
            }
            continue;
        }

        // Format: TIMESTAMP|content. The content may itself contain '|'
        // characters, so we split only on the FIRST '|': timestamp is
        // everything before it (always a plain integer, so it never contains
        // a '|' itself, making this delimiter unambiguous), and content is
        // everything after, however many further '|' characters it contains.
        size_t firstPipe = line.find('|');
        if (firstPipe == std::string::npos)
            continue;

        std::string timestampStr = line.substr(0, firstPipe);
        std::string content = line.substr(firstPipe + 1);

        // A corrupt or partially-written line should be skipped, not crash the
        // whole program — std::stoll throws on non-numeric input.
        try
        {
            std::time_t timestamp = std::stoll(timestampStr);
            newHistory.emplace_back(unescapeNewlines(content));
            newHistory.back().timestamp = std::chrono::system_clock::from_time_t(timestamp);
        }
        catch (const std::exception &)
        {
            continue; // skip malformed line
        }
    }
    m_history = std::move(newHistory);
    ++m_version;
    if (!m_history.empty())
    {
        // history[0] is the most-recently-used entry under MRU ordering.
        m_lastSeen = m_history.front().key();
    }
}

void ClipboardManager::onNewEntry(NewEntryCallback cb)
{
    // Move the callable into m_callback rather than copying it. For a lambda
    // that captures variables by value, this transfers ownership of those
    // captures without duplicating them.
    m_callback = std::move(cb);
}

std::vector<ClipboardEntry> ClipboardManager::search(const std::string &keyword) const
{
    std::vector<ClipboardEntry> results;

    std::lock_guard<std::mutex> lock(m_mutex);

    for (const auto &entry : m_history)
    {
        if (matchesSearch(entry, keyword))
        {
            results.push_back(entry);
        }
    }

    return results;
}

void ClipboardManager::start()
{
    // m_running is deliberately NOT set here. It is initialised true at
    // construction and only stop() ever writes it; see its declaration in the
    // header. Writing it here races with a fast stop() and can hang the loop.

    // Seed m_lastSeen with whatever is already on the clipboard so
    // pre-existing content counts as "already seen" and is not captured as a
    // new entry. Only copies made after the manager starts are recorded.
    //
    // Nothing can realistically race this line (the GUI/paste path is not
    // reachable until the daemon is fully started), but m_lastSeen is guarded
    // everywhere else and is guarded here too rather than leaving one
    // asymmetric unlocked access.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ClipboardEntry ignored{std::string{}};
        bool storable = false;
        m_lastSeen = readCurrent(ignored, storable);
    }

    std::cout << "[ClipboardManager] Started. Polling every "
              << m_pollIntervalMs << "ms.\n";

    while (m_running.load())
    {
        // If we capture a genuinely new entry, we deliver it to the callback
        // AFTER releasing the lock. Firing the callback while holding m_mutex
        // would deadlock if the callback ever called back into the manager
        // (history(), search(), pasteEntry(), …) since m_mutex is not recursive.
        bool haveNewEntry = false;
        ClipboardEntry newEntry{std::string{}};

        {
            std::lock_guard<std::mutex> lock(m_mutex);

            // The read MUST stay inside the same critical section as the
            // compare-and-update below, so that read + compare + update is
            // atomic with respect to pasteEntry(), which writes the clipboard
            // and updates m_lastSeen under this same lock. Reading outside the
            // lock lets a stale pre-paste value overwrite a fresh m_lastSeen
            // and corrupts MRU order.
            //
            // The cost is that a slow platform read can briefly delay other
            // manager calls — a concern only on the Linux xclip subprocess
            // path, which is bounded by its own ~2s timeout.
            ClipboardEntry current{std::string{}};
            bool storable = false;
            const std::string currentKey = readCurrent(current, storable);

            // No change since last poll → nothing to do this round.
            // Empty reads (file/empty clipboard) and rejected images (too
            // large, not decodable) are recorded as "seen" so we don't keep
            // re-evaluating them, but never stored as entries.
            if (currentKey != m_lastSeen)
            {
                m_lastSeen = currentKey; // Remember what we acted on.

                if (!currentKey.empty() && !storable)
                {
                    std::cout << "[ClipboardManager] Skipped an image: over "
                              << ImageData::kMaxImageBytes / (1024 * 1024)
                              << " MB, too many pixels, or not readable.\n";
                }
                else if (!currentKey.empty())
                {
                    // History is kept in most-recently-used order: index 0 is newest.
                    // Is this exact content already somewhere in the history?
                    // Images compare by key (hash) and then bytes, so a hash
                    // collision can never merge two different images. The
                    // kind check is belt and braces on top of key() keeping
                    // text and image keys disjoint: a text entry must never
                    // reach the byte comparison, where its png is null.
                    auto it = std::find_if(m_history.begin(), m_history.end(),
                                           [&](const ClipboardEntry &e)
                                           {
                                               if (e.kind != current.kind || e.key() != currentKey)
                                                   return false;
                                               if (!e.isImage())
                                                   return true;
                                               return e.png && current.png && *e.png == *current.png;
                                           });

                    if (it != m_history.end())
                    {
                        // Already present: promote it to the front (most
                        // recent) and refresh its timestamp.
                        ClipboardEntry promoted = std::move(*it);
                        promoted.timestamp = std::chrono::system_clock::now();
                        m_history.erase(it);
                        m_history.push_front(std::move(promoted));
                        ++m_version;
                    }
                    else
                    {
                        // Genuinely new content. Enforce the size limit by evicting
                        // the least-recently-used entry (the back), then insert at
                        // the front so the newest entry is always m_history[0].
                        if (m_history.size() >= m_maxHistory)
                        {
                            m_history.pop_back();
                        }
                        m_history.push_front(std::move(current));
                        ++m_version;
                        if (m_history.front().isImage())
                        {
                            enforceImageBudget();
                        }

                        // Stage the new entry for the callback (fired below, after
                        // the lock is released). std::function is truthy when set.
                        if (m_callback)
                        {
                            haveNewEntry = true;
                            newEntry = m_history.front();
                        }
                    }
                }
            }
        } // m_mutex released here

        // Fire the callback outside the lock — see haveNewEntry comment above.
        if (haveNewEntry && m_callback)
        {
            m_callback(newEntry);
        }

        // Sleep before the next poll. sleep_for() suspends only this thread,
        // leaving other threads (e.g., the main/command thread) free to run.
        std::this_thread::sleep_for(
            std::chrono::milliseconds(m_pollIntervalMs));
    }

    std::cout << "[ClipboardManager] Stopped.\n";
}

bool ClipboardManager::pasteEntry(size_t index, std::string &outContent)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (index >= m_history.size())
        return false;

    // Pasting/selecting an entry counts as "using" it, so promote it to the
    // front (MRU position) — same as when a fresh duplicate copy is detected
    // in start(). The timestamp is refreshed, consistent with how a
    // duplicate fresh copy also refreshes it.
    // std::deque's iterators are random-access, so begin()+index is valid.
    ClipboardEntry entry = std::move(m_history[index]);
    entry.timestamp = std::chrono::system_clock::now();
    m_history.erase(m_history.begin() + static_cast<std::ptrdiff_t>(index));
    m_history.push_front(std::move(entry));
    ++m_version;

    outContent = m_history.front().content;
    writeEntry(m_history.front());

    // Mark what we just put on the clipboard as already-seen so the polling
    // loop does NOT re-capture it as a duplicate "new" entry on top of the
    // promotion above.
    m_lastSeen = m_history.front().key();
    return true;
}

bool ClipboardManager::pasteEntryByContent(const std::string &content)
{
    return pasteEntryByKey(ClipboardEntry::textKey(content));
}

bool ClipboardManager::pasteEntryByKey(const std::string &key)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    auto it = std::find_if(m_history.begin(), m_history.end(),
                           [&key](const ClipboardEntry &e)
                           { return e.key() == key; });
    if (it == m_history.end())
        return false;

    promoteAndWrite(it);
    return true;
}

void ClipboardManager::promoteAndWrite(std::deque<ClipboardEntry>::iterator it)
{
    // Same promote-to-front logic as pasteEntry(), just found by key instead
    // of position — see pasteEntryByContent()'s header comment for why.
    ClipboardEntry entry = std::move(*it);
    entry.timestamp = std::chrono::system_clock::now();
    m_history.erase(it);
    m_history.push_front(std::move(entry));
    ++m_version;

    writeEntry(m_history.front());
    m_lastSeen = m_history.front().key();
}

void ClipboardManager::stop()
{
    // Setting m_running to false causes the while-loop in start() to exit
    // after its current sleep completes (at most one more pollIntervalMs delay).
    m_running.store(false);
}

std::deque<ClipboardEntry> ClipboardManager::history() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_history;
}

void ClipboardManager::clearHistory()
{
    // Read the current clipboard BEFORE locking so we don't hold the mutex
    // during the (potentially slow) platform clipboard call.
    ClipboardEntry ignored{std::string{}};
    bool storable = false;
    const std::string current = readCurrent(ignored, storable);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_history.clear();
    ++m_version;

    // Mark the text currently on the clipboard as already-seen so that
    // 'clear' stays cleared: the content still physically on the clipboard
    // is NOT immediately re-captured on the next poll. Only a genuinely new
    // copy after this point will be recorded.
    m_lastSeen = current;
}

// ─── Private helpers ──────────────────────────────────────────────────────────

std::string ClipboardManager::readCurrent(ClipboardEntry &out, bool &storable)
{
    storable = false;

    std::string text = readClipboard();
    if (!text.empty())
    {
        out = ClipboardEntry(std::move(text));
        storable = true;
        return out.key();
    }

    std::string png = readClipboardImage();
    if (png.empty())
        return {};

    uint32_t width = 0, height = 0;
    if (png.size() <= ImageData::kMaxImageBytes && ImageData::pngDimensions(png, width, height) &&
        static_cast<uint64_t>(width) * height <= ImageData::kMaxImagePixels &&
        ClipboardEntry::makeImage(std::move(png), out))
    {
        storable = true;
        return out.key();
    }

    // Not storable, but still give it a stable key so the poller notices it
    // once (and logs once) rather than treating it as an empty clipboard.
    ClipboardEntry rejected{std::string{}};
    rejected.kind = EntryKind::Image;
    rejected.imageHash = ImageData::hash64(png);
    return rejected.key();
}

void ClipboardManager::writeEntry(const ClipboardEntry &entry)
{
    if (entry.isImage())
        writeClipboardImage(*entry.png);
    else
        writeClipboard(entry.content);
}

void ClipboardManager::enforceImageBudget()
{
    size_t total = 0;
    for (const ClipboardEntry &e : m_history)
    {
        if (e.isImage())
            total += e.png->size();
    }

    // Walk from the back (least recently used) towards the front, dropping
    // images until the total fits. Index 0 is never dropped: it is what the
    // user just copied.
    for (size_t i = m_history.size(); i-- > 1 && total > ImageData::kMaxTotalImageBytes;)
    {
        if (m_history[i].isImage())
        {
            total -= m_history[i].png->size();
            m_history.erase(m_history.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
}
