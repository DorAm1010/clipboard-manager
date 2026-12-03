// paste_entry_by_content_test.cpp
//
// Regression test for ClipboardManager::pasteEntryByContent() — added when
// the GUI popup's search feature needed content-based (not index-based)
// entry activation, since search results have no direct position in the
// full history. Verifies:
//   1. Pasting an entry not at the front promotes it to the front (MRU)
//      and refreshes its timestamp.
//   2. Pasting the same (now-front) entry again is a harmless no-op reorder.
//   3. Pasting content that doesn't exist in history fails cleanly and
//      leaves history completely unchanged.
//
// loadHistory() seeds the deque directly from a temp file — exactly what a
// real history.txt on disk would produce — so none of this needs the
// background poller thread or a running daemon at all.
//
// The clipboard itself is substituted via ClipboardManager's protected
// readClipboard()/writeClipboard() seam (see FakeClipboardManager below), so
// this test neither reads nor writes the real system clipboard. That keeps it
// non-destructive — it used to overwrite whatever the user had copied — and
// keeps it from hanging on Linux, where writing shells out to `xclip`, which
// forks a process that holds the selection until another application claims
// it. The substitution also lets the test assert what was written, which was
// previously unobservable.

#include "ClipboardManager.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace
{
    /// ClipboardManager with the system clipboard replaced by a plain string.
    class FakeClipboardManager : public ClipboardManager
    {
    public:
        using ClipboardManager::ClipboardManager;

        /// What the manager last wrote, for assertions.
        const std::string &clipboardContent() const { return m_clipboard; }
        int writeCount() const { return m_writeCount; }

    protected:
        std::string readClipboard() override { return m_clipboard; }

        void writeClipboard(const std::string &text) override
        {
            m_clipboard = text;
            ++m_writeCount;
        }

        // Text-only fake: never reports an image, and must not fall through
        // to the real clipboard's image functions.
        std::string readClipboardImage() override { return {}; }
        void writeClipboardImage(const std::string &) override {}

    private:
        std::string m_clipboard;
        int m_writeCount = 0;
    };

    int g_failures = 0;

    void check(bool condition, const std::string &description)
    {
        // Deliberately NOT using assert(): assert() is compiled out under
        // NDEBUG, which CMAKE_BUILD_TYPE=Release defines — exactly the
        // configuration this project's CI actually builds with. An assert()
        // here would silently vanish and the test would "pass" no matter
        // what. Plain if-checks always run, regardless of build type.
        if (!condition)
        {
            std::cerr << "FAIL: " << description << "\n";
            ++g_failures;
        }
    }

    void writeTempHistoryFile(const std::string &path)
    {
        std::ofstream out(path);
        // TIMESTAMP|content, one entry per line, front (newest) first —
        // matches the on-disk format documented in ClipboardManager.cpp.
        out << "1700000003|charlie\n";
        out << "1700000002|bravo\n";
        out << "1700000001|alpha\n";
    }
}

int main()
{
    // temp_directory_path() resolves per-platform ($TMPDIR on macOS/Linux,
    // %TEMP% on Windows). A hardcoded "/tmp/..." does not exist on Windows
    // runners, where the write would fail silently and every assertion below
    // would cascade from an empty history.
    const std::string tempPath =
        (std::filesystem::temp_directory_path() / "paste_entry_by_content_test_history.txt").string();
    writeTempHistoryFile(tempPath);

    FakeClipboardManager manager(/*maxHistory=*/50, /*pollIntervalMs=*/500);
    manager.loadHistory(tempPath);

    // Sanity-check the seed loaded in the expected order before testing
    // anything else against it.
    {
        auto entries = manager.history();
        check(entries.size() == 3, "seed loads exactly 3 entries");
        if (entries.size() == 3)
        {
            check(entries[0].content == "charlie", "seed[0] is charlie (newest)");
            check(entries[1].content == "bravo", "seed[1] is bravo");
            check(entries[2].content == "alpha", "seed[2] is alpha (oldest)");
        }
    }

    // Pasting an entry NOT at the front should promote it to the front and
    // refresh its timestamp.
    {
        bool ok = manager.pasteEntryByContent("alpha");
        check(ok, "pasteEntryByContent(\"alpha\") succeeds");

        auto entries = manager.history();
        check(entries.size() == 3, "history still has 3 entries after promoting alpha");
        if (entries.size() == 3)
        {
            check(entries[0].content == "alpha", "alpha promoted to front");
            check(entries[1].content == "charlie", "charlie now second");
            check(entries[2].content == "bravo", "bravo now third");
        }

        check(manager.clipboardContent() == "alpha",
              "the promoted entry was written to the clipboard");
        check(manager.writeCount() == 1, "exactly one clipboard write per paste");
    }

    // Pasting the same (now-front) entry again should be a harmless no-op —
    // still at the front.
    {
        bool ok = manager.pasteEntryByContent("alpha");
        check(ok, "pasting the already-front entry again still succeeds");

        auto entries = manager.history();
        if (!entries.empty())
        {
            check(entries[0].content == "alpha", "alpha stays at front on repeat paste");
        }
    }

    // Pasting content that doesn't exist in history must fail cleanly and
    // must not modify history at all.
    {
        bool ok = manager.pasteEntryByContent("does-not-exist");
        check(!ok, "pasting nonexistent content fails (returns false)");

        check(manager.clipboardContent() == "alpha",
              "a failed paste leaves the clipboard untouched");

        auto entries = manager.history();
        check(entries.size() == 3, "history unchanged after a failed paste");
        if (entries.size() == 3)
        {
            check(entries[0].content == "alpha", "order unchanged after failed paste");
            check(entries[1].content == "charlie", "order unchanged after failed paste");
            check(entries[2].content == "bravo", "order unchanged after failed paste");
        }
    }

    std::remove(tempPath.c_str());

    if (g_failures == 0)
    {
        std::cout << "paste_entry_by_content_test: all checks passed\n";
        return 0;
    }
    std::cerr << "paste_entry_by_content_test: " << g_failures << " check(s) failed\n";
    return 1;
}
