#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <functional>
#include <chrono>
#include <mutex>
#include <deque>
#include <vector>

// ─── ClipboardEntry ───────────────────────────────────────────────────────────

/// What kind of data a history entry holds.
enum class EntryKind
{
    Text,
    Image,
};

/**
 * @brief A single snapshot of clipboard content captured at a point in time.
 *
 * Every time the clipboard changes to new text or a new image, one
 * ClipboardEntry is created and appended to ClipboardManager's internal
 * history deque.
 *
 * For an image entry, `content` holds a human-readable label such as
 * "[Image 1280x720, 340 KB]" rather than the pixels, so everything that
 * displays or searches entries (popup, CLI table, IPC, search) works on
 * images unchanged. The PNG bytes live in `png`.
 *
 * Design note: this is a plain data struct (no private members, no invariants
 * to protect), so we use `struct` rather than `class` as a signal to readers
 * that it is just a bundle of values.
 */
struct ClipboardEntry
{
    /// Text or image. Defaults to Text so every existing text code path is
    /// unchanged.
    EntryKind kind = EntryKind::Text;

    /// The raw text that was on the clipboard (Text), or the display label
    /// (Image).
    std::string content;

    /// Wall-clock time at which the entry was captured.
    /// Stored as a system_clock time_point so it can be formatted later
    /// without losing precision.
    std::chrono::system_clock::time_point timestamp;

    /// Encoded PNG bytes; null for text entries.
    ///
    /// Shared and immutable because history() returns the whole deque by
    /// value on every popup refresh: a shared_ptr makes that copy a reference
    /// count bump instead of duplicating megabytes of image data.
    std::shared_ptr<const std::string> png;

    /// ImageData::hash64 of `png`; 0 for text entries. Cached so dedup and
    /// key() never rehash.
    uint64_t imageHash = 0;

    /**
     * @brief Construct a text entry, stamping the current time.
     *
     * @param text  The clipboard text. Taken by value so the caller can pass
     *              either an lvalue (copied once) or an rvalue/temporary
     *              (moved at zero cost). We then move it into `content` to
     *              avoid a second copy.
     */
    ClipboardEntry(std::string text)
        : content(std::move(text)), timestamp(std::chrono::system_clock::now())
    {
    }

    /**
     * @brief Build an image entry from PNG bytes, stamping the current time.
     *
     * @return false (leaving @p out untouched) if @p pngBytes is not a PNG
     *         or exceeds ImageData::kMaxImageBytes.
     */
    static bool makeImage(std::string pngBytes, ClipboardEntry &out);

    bool isImage() const { return kind == EntryKind::Image; }

    /**
     * @brief The identity used for dedup and for activating an entry from
     *        the popup.
     *
     * Text and image keys can never be equal, even for hostile clipboard
     * content:
     *   - Image: "\x01image:" plus the hex hash. Two images of the same
     *     size share a label but never a key.
     *   - Text that does not start with the \x01 byte: the text itself —
     *     exactly what the code used before images existed, so normal text
     *     keys are unchanged.
     *   - Text that does start with \x01: "\x01text:" plus the text. This
     *     escape stops copied text such as "\x01image:<hash>" from posing as
     *     an image's key.
     */
    std::string key() const;

    /// key() of a text entry with this content, without building the entry.
    static std::string textKey(const std::string &text);
};

// ─── HistorySnapshot ──────────────────────────────────────────────────────────

/**
 * @brief A copy of the history together with the version it was taken at.
 *
 * The version is what makes acting on a snapshot safe. Positions in the
 * history shift whenever anything changes it (a new copy pushes every entry
 * down by one), so a caller that shows the user "entry 3" and later deletes
 * "entry 3" must be able to tell whether entry 3 is still the same entry.
 * ClipboardManager::removeEntries() refuses when the version has moved on.
 */
struct HistorySnapshot
{
    /// Incremented by every change to the history. Only equality is meaningful.
    std::uint64_t version = 0;

    /// Newest first, the same order as ClipboardManager::history().
    std::deque<ClipboardEntry> entries;
};

/// Outcome of ClipboardManager::removeEntries().
enum class RemoveStatus
{
    Removed,        ///< Every requested entry was deleted.
    HistoryChanged, ///< The history changed since the caller's snapshot; nothing deleted.
    OutOfRange,     ///< An index was past the end of the history; nothing deleted.
};

// ─── ClipboardManager ─────────────────────────────────────────────────────────

/**
 * @brief Polls the system clipboard and maintains a bounded history of entries.
 *
 * The manager runs a tight poll-and-compare loop on a background thread:
 * every `pollIntervalMs` milliseconds it reads the clipboard, compares the
 * result with the last-seen value, and — if the text changed — appends a new
 * ClipboardEntry to the internal history and fires the optional user callback.
 *
 * The history is bounded: once it reaches `maxHistory` entries the oldest
 * entry is discarded before the new one is added (a sliding window).
 *
 * Typical usage (blocking call on a dedicated thread):
 * @code
 *   ClipboardManager mgr(50, 500);          // keep 50 entries, poll every 500 ms
 *   mgr.onNewEntry([](const ClipboardEntry& e) {
 *       std::cout << "new: " << e.content << "\n";
 *   });
 *   std::thread t([&]{ mgr.start(); });     // blocks inside start()
 *   // ... later, from any thread:
 *   mgr.stop();
 *   t.join();
 * @endcode
 */
class ClipboardManager
{
public:
    /**
     * @brief Type alias for the new-entry callback.
     *
     * std::function<> is a type-erased callable container — it can hold a
     * plain function pointer, a lambda, a functor, or a bound member function,
     * as long as the signature matches `void(const ClipboardEntry&)`.
     *
     * This is the Observer pattern: the manager does not know or care what
     * the caller does with a new entry — it just calls whatever was registered.
     */
    using NewEntryCallback = std::function<void(const ClipboardEntry &)>;

    /**
     * @brief Construct the manager with a history limit and poll interval.
     *
     * @param maxHistory      Maximum number of entries to keep. When the limit
     *                        is reached the oldest entry is erased before the
     *                        new one is pushed. Defaults to 100.
     * @param pollIntervalMs  How often (in milliseconds) to read the clipboard
     *                        and check for changes. Lower values feel more
     *                        responsive but consume more CPU. Defaults to 500.
     */
    explicit ClipboardManager(size_t maxHistory = 100,
                              unsigned int pollIntervalMs = 500);

    /**
     * @brief Destructor — ensures the polling loop is stopped before the
     *        object is destroyed.
     *
     * Calls `stop()` so that if the caller forgets, the background thread is
     * at least signalled to exit. The caller is still responsible for joining
     * the thread before the ClipboardManager object goes out of scope.
     */
    virtual ~ClipboardManager();

    /**
     * @brief Register a callback invoked each time a new entry is captured.
     *
     * The callback is called from the polling thread (the same thread that
     * called `start()`), not from the thread that called `onNewEntry()`.
     * Keep the callback short and non-blocking to avoid delaying the poll loop.
     *
     * Passing a new callback replaces any previously registered one.
     * Pass an empty `std::function` (or call `onNewEntry({})`) to clear it.
     *
     * @param cb  A callable matching `void(const ClipboardEntry&)`.
     *            Moved into internal storage for efficiency.
     */
    void onNewEntry(NewEntryCallback cb);

    /**
     * @brief Search for entries containing the specified keyword.
     *
     * @param keyword  The string to search for.
     * @return         A vector of matching ClipboardEntry objects.
     */
    std::vector<ClipboardEntry> search(const std::string &keyword) const;

    /**
     * @brief Save the current history to a file.
     *
     * @param path  The file path where the history should be saved.
     */
    void saveHistory(const std::string &path) const;

    /**
     * @brief Load history entries from a file, replacing the current history.
     *
     * @param path  The file path from which to load the history.
     */
    void loadHistory(const std::string &path);

    /**
     * @brief Start the clipboard polling loop. Blocks until `stop()` is called.
     *
     * This method is designed to run on a dedicated thread. It loops
     * indefinitely, sleeping for `m_pollIntervalMs` milliseconds between
     * each clipboard read, until `m_running` is set to false by `stop()`.
     *
     * Calling `start()` a second time while it is already running is
     * undefined — do not do it.
     */
    void start();

    /**
     * @brief Signal the polling loop to exit on its next iteration.
     *
     * Sets `m_running = false`. The loop will exit after at most one more
     * sleep interval. This method is safe to call from any thread, including
     * a signal handler (though a `std::atomic<bool>` would be more correct —
     * see ROADMAP_AND_TASKS.md Task 1.1).
     */
    void stop();

    /**
     * @brief Return a copy of the current history, newest entry first.
     *
     * The history is stored in most-recently-used (MRU) order: index 0 is the
     * newest entry and the last index is the oldest. (Note: this is the reverse
     * of insertion order — see start()/loadHistory(), which push_front.)
     *
     * Returns by value (a full copy) so the caller can iterate the snapshot
     * without holding any lock, even if the background thread continues to
     * modify `m_history`. This is safe as long as the caller does not outlive
     * the manager.
     *
     * @return A deque of ClipboardEntry objects ordered from newest (front) to
     *         oldest (back).
     */
    std::deque<ClipboardEntry> history() const;

    /**
     * @brief Erase all stored history entries and reset the last-seen value.
     *
     * After this call `history()` returns an empty deque and the manager
     * treats the next clipboard read as a genuinely new entry even if the
     * clipboard content has not changed.
     */
    void clearHistory();

    /**
     * @brief Copy the history entry at @p index back onto the system clipboard
     *        and return its content.
     *
     * Looks up the entry, writes its text to the system clipboard (so it can be
     * pasted into other apps), and hands the same text back via @p outContent so
     * the caller can also display it.
     *
     * @param index       Zero-based index into the history in MRU order, so
     *                    index 0 is the newest entry and larger indices are older.
     * @param outContent  Set to the entry's text on success; untouched on failure.
     * @return            true if @p index was valid, false if out of range.
     */
    bool pasteEntry(size_t index, std::string &outContent);

    /**
     * @brief Copy the history entry with this exact content back onto the
     *        system clipboard, promoting it to the front of history (same
     *        MRU-on-use semantics as pasteEntry()).
     *
     * Unlike pasteEntry(), which takes a POSITION that can go stale if the
     * history changes between when a caller looked at it and when they act on
     * it, this looks the entry up by its actual text — robust to the history
     * being mutated by the background poller in between, at the cost of
     * requiring an exact content match. Content uniqueness is guaranteed by
     * start()'s own dedup logic (a fresh copy of existing content promotes the
     * existing entry rather than inserting a duplicate), so at most one entry
     * can ever match.
     *
     * @param content  The exact text of the entry to paste (as shown to the caller).
     * @return         true if an entry with this content was found and pasted.
     */
    bool pasteEntryByContent(const std::string &content);

    /**
     * @brief Like pasteEntryByContent(), but looks the entry up by its key()
     *        so it works for image entries too.
     *
     * The popup stores each row's key and activates through this. For text
     * entries the key is normally the text itself (see ClipboardEntry::key()
     * for the one escaped case); pasteEntryByContent() applies that mapping.
     *
     * @return true if an entry with this key was found and put on the clipboard.
     */
    bool pasteEntryByKey(const std::string &key);

    /**
     * @brief The history and its current version, taken atomically.
     */
    HistorySnapshot snapshot() const;

    /**
     * @brief Delete the entries at the given positions, all or nothing.
     *
     * @param indices          Zero-based positions in MRU order (0 = newest).
     *                         Order and duplicates do not matter.
     * @param expectedVersion  The version of the snapshot the caller resolved
     *                         @p indices against. If the history has changed
     *                         since, the positions may now name different
     *                         entries, so nothing is deleted.
     * @return                 Removed on success; otherwise nothing was deleted.
     *
     * Deleting the entry that is still on the system clipboard does not cause
     * the poller to re-capture it: the poller compares against the last value
     * it saw, not against the history. Copying it again re-adds it as usual.
     */
    RemoveStatus removeEntries(const std::vector<std::size_t> &indices, std::uint64_t expectedVersion);

    /// The history limit this manager was constructed with.
    std::size_t maxHistory() const { return m_maxHistory; }

    /**
     * @brief Whether @p entry matches a search for @p keyword.
     *
     * The single definition of "matches", shared by search() and by
     * delete-by-search, so both always select the same entries:
     * case-insensitive substring match on the entry's content (an image
     * entry's content is its descriptive label).
     */
    static bool matchesSearch(const ClipboardEntry &entry, const std::string &keyword);

    /**
     * @brief Serialize a snapshot for sending to another process.
     *
     * Format: a first line "V <version>", then one "TIMESTAMP|content" line
     * per entry with newlines escaped, newest first. Image entries carry their
     * label as content, not their pixels — the receiver only displays and
     * selects entries, it never pastes them.
     */
    std::string serializeSnapshot() const;

    /**
     * @brief Parse the output of serializeSnapshot().
     *
     * @return false if @p wire is not a snapshot (missing or malformed
     *         version line). Malformed entry lines are skipped.
     */
    static bool parseSnapshot(const std::string &wire, HistorySnapshot &out);

    /**
     * @brief Serialize the current history into a string.
     *
     * @return A string representation of the history, suitable for saving to a file.
     */
    std::string serializeHistory() const;

    /**
     * @brief Check if the polling loop is currently running.
     *
     * @return true if the loop is running, false otherwise.
     */
    bool isRunning() const { return m_running.load(); }

protected:
    // ─── Clipboard access seam ───────────────────────────────────────────
    //
    // These are the only two functions that touch the real system clipboard.
    // They are virtual so tests can subclass ClipboardManager and substitute
    // an in-memory clipboard: exercising history logic against the live
    // clipboard makes tests destructive (they overwrite whatever the user has
    // copied) and, on Linux, prone to hanging, because writing goes through
    // `xclip`, which forks a process that holds the selection until another
    // application claims it.
    //
    // Not called from the constructor or destructor, so virtual dispatch is
    // always safe here.

    /**
     * @brief Read the current plain-text content of the system clipboard.
     *
     * This is a pure platform-specific function with no shared logic.
     * Three separate implementations are compiled depending on the target OS:
     *   - clipboard_mac.mm   (macOS)  — uses NSPasteboard via Objective-C++
     *   - clipboard_win.cpp  (Windows) — uses Win32 OpenClipboard / CF_UNICODETEXT
     *   - clipboard_linux.cpp (Linux)  — shells out to xclip via popen()
     *
     * @return The clipboard text, or an empty string if the clipboard holds
     *         non-text data, is empty, or cannot be read.
     */
    virtual std::string readClipboard();

    /**
     * @brief Write text to the system clipboard.
     *
     * @param text  The text to write to the clipboard.
     */
    virtual void writeClipboard(const std::string &text);

    /**
     * @brief Read an image from the system clipboard, as PNG bytes.
     *
     * Only consulted when readClipboard() found no text: if the clipboard
     * holds both (e.g. cells copied from a spreadsheet), the text wins, which
     * is what the manager recorded before image support existed.
     *
     * Backends convert their native format to PNG (TIFF on macOS, DIB on
     * Windows) and may return more than ImageData::kMaxImageBytes; the
     * manager rejects oversized images itself.
     *
     * @return PNG bytes, or an empty string if there is no image.
     */
    virtual std::string readClipboardImage();

    /**
     * @brief Put a PNG image on the system clipboard, replacing its content.
     *
     * Backends also offer their platform's native image format alongside
     * PNG where apps expect it (TIFF on macOS, CF_DIB on Windows).
     */
    virtual void writeClipboardImage(const std::string &png);

private:
    /// Read the clipboard as one entry: text if there is any, otherwise an
    /// image. Returns the entry's key(), or "" if the clipboard holds neither.
    /// Sets @p storable to false for content that should be noticed but not
    /// kept (an image over ImageData::kMaxImageBytes, or invalid PNG data).
    std::string readCurrent(ClipboardEntry &out, bool &storable);

    /// Write an entry (text or image) to the system clipboard.
    void writeEntry(const ClipboardEntry &entry);

    /// Shared promote-to-front logic for the paste methods. Caller holds m_mutex.
    void promoteAndWrite(std::deque<ClipboardEntry>::iterator it);

    /// Drop least-recently-used image entries until all images together fit
    /// ImageData::kMaxTotalImageBytes. Never drops the front entry. Caller
    /// holds m_mutex.
    void enforceImageBudget();

    /// Mutex to protect access to the history and last-seen values.
    /// This is needed because `history()` and `clearHistory()` can be called
    /// from any thread, while `start()` modifies these values on the polling thread.
    mutable std::mutex m_mutex;

    /// Maximum number of history entries to keep before evicting the oldest.
    size_t m_maxHistory;

    /// Milliseconds to sleep between successive clipboard reads.
    unsigned int m_pollIntervalMs;

    /// Polling loop control flag. Initialised to true at construction (the
    /// manager is "armed to run") and only ever set to false by stop().
    ///
    /// IMPORTANT: start() must NOT set this to true. Doing so created a race —
    /// if a caller invoked stop() before the freshly-spawned polling thread ran
    /// start()'s store(true), that store would clobber the stop() and the loop
    /// would never exit (a hang). Making stop() the single writer eliminates it.
    /// (Consequence: restart-after-stop is unsupported, which was already the
    /// documented contract.)
    std::atomic<bool> m_running{true};

    /// key() of the last clipboard content we acted on, used to detect changes.
    /// Storing this avoids firing the callback when the clipboard content
    /// is re-read but has not actually changed since the last poll.
    std::string m_lastSeen;

    /// See HistorySnapshot::version. Guarded by m_mutex; incremented by every
    /// change to m_history.
    std::uint64_t m_version = 0;

    /// Bounded history of captured clipboard entries, oldest first.
    std::deque<ClipboardEntry> m_history;

    /// Optional user-registered callback; empty (falsy) if not set.
    NewEntryCallback m_callback;
};
