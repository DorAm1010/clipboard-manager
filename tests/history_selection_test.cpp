// history_selection_test.cpp
//
// Tests for deleting history entries: the selection grammar shared by
// `--clear`, the interactive `c` command and the daemon (HistorySelection),
// and the versioned all-or-nothing removal it feeds
// (ClipboardManager::removeEntries), plus the snapshot wire format the CLI
// uses to talk to the daemon.
//
// Nothing here touches the real clipboard: entries are seeded through
// loadHistory(), and the manager's poller is never started.

#include "HistorySelection.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

namespace
{
    int g_failures = 0;

    // Not assert(): Release defines NDEBUG, which strips it, and Release is
    // what CI builds.
    void check(bool condition, const std::string &description)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << description << "\n";
            ++g_failures;
        }
    }

    using HistorySelection::ParseError;

    void checkParses(const std::string &spec, const std::vector<std::size_t> &expectedOneBased,
                     std::size_t historySize = 50)
    {
        const auto parsed = HistorySelection::parse(spec);
        if (!parsed.ok())
        {
            std::cerr << "FAIL: \"" << spec << "\" should parse\n";
            ++g_failures;
            return;
        }
        const auto resolved = HistorySelection::resolve(parsed.items, historySize);
        std::vector<std::size_t> oneBased;
        for (std::size_t i : resolved.indices)
            oneBased.push_back(i + 1);
        if (!resolved.ok() || oneBased != expectedOneBased)
        {
            std::cerr << "FAIL: \"" << spec << "\" selected [";
            for (std::size_t n : oneBased)
                std::cerr << n << " ";
            std::cerr << "]\n";
            ++g_failures;
        }
    }

    void checkRejected(const std::string &spec, ParseError expected, const std::string &why)
    {
        const auto parsed = HistorySelection::parse(spec);
        if (parsed.error != expected)
        {
            std::cerr << "FAIL: \"" << spec << "\" should be rejected (" << why << ")\n";
            ++g_failures;
        }
        check(parsed.items.empty(), "a rejected selection carries no items: \"" + spec + "\"");
    }

    void checkOutOfRange(const std::string &spec, std::size_t historySize,
                         const std::string &expectedOffenders)
    {
        const auto parsed = HistorySelection::parse(spec);
        if (!parsed.ok())
        {
            std::cerr << "FAIL: \"" << spec << "\" should parse before the range check\n";
            ++g_failures;
            return;
        }
        const auto resolved = HistorySelection::resolve(parsed.items, historySize);
        check(!resolved.ok(), "\"" + spec + "\" is out of range for size " + std::to_string(historySize));
        check(resolved.indices.empty(), "out of range selects nothing (all or nothing): \"" + spec + "\"");
        const std::string described = HistorySelection::describe(resolved.outOfRange);
        if (described != expectedOffenders)
        {
            std::cerr << "FAIL: \"" << spec << "\" reported offenders [" << described
                      << "], expected [" << expectedOffenders << "]\n";
            ++g_failures;
        }
    }

    // ClipboardManager owns a mutex and cannot be copied, so it is seeded in
    // place. Entries are written newest first, as the on-disk format stores them.
    void seed(ClipboardManager &manager, const std::vector<std::string> &newestFirst)
    {
        const auto path = std::filesystem::temp_directory_path() / "history_selection_test.txt";
        {
            std::ofstream out(path);
            long long stamp = 1700000000 + static_cast<long long>(newestFirst.size());
            for (const auto &content : newestFirst)
                out << stamp-- << "|" << content << "\n";
        }
        manager.loadHistory(path.string());
        std::remove(path.string().c_str());
    }

    // A manager whose system clipboard is a string the test controls, so the
    // real poller can run without touching the user's clipboard.
    class FakeClipboardManager : public ClipboardManager
    {
    public:
        using ClipboardManager::ClipboardManager;

        void setClipboard(const std::string &text)
        {
            std::lock_guard<std::mutex> lock(m_clipMutex);
            m_clip = text;
        }

    protected:
        std::string readClipboard() override
        {
            std::lock_guard<std::mutex> lock(m_clipMutex);
            return m_clip;
        }
        void writeClipboard(const std::string &text) override { setClipboard(text); }
        std::string readClipboardImage() override { return {}; }
        void writeClipboardImage(const std::string &) override {}

    private:
        std::mutex m_clipMutex;
        std::string m_clip;
    };

    bool hasEntry(const ClipboardManager &manager, const std::string &content)
    {
        for (const auto &entry : manager.history())
            if (entry.content == content)
                return true;
        return false;
    }

    // Polls until `condition` holds or a generous timeout passes.
    template <typename Condition>
    bool eventually(Condition condition)
    {
        for (int i = 0; i < 200; ++i)
        {
            if (condition())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return condition();
    }

    std::vector<std::string> contents(const ClipboardManager &manager)
    {
        std::vector<std::string> out;
        for (const auto &entry : manager.history())
            out.push_back(entry.content);
        return out;
    }
}

int main()
{
    // ── Grammar: what parses, and what it selects ────────────────────────
    checkParses("1", {1});
    checkParses("5", {5});
    checkParses("2-4", {2, 3, 4});
    checkParses("3-3", {3});
    checkParses("1,3,5", {1, 3, 5});
    checkParses("1,3,5-7", {1, 3, 5, 6, 7});
    checkParses("7,1", {1, 7});                     // order does not matter
    checkParses("1,1-3", {1, 2, 3});                // overlaps merge
    checkParses("2-5,4-6", {2, 3, 4, 5, 6});        // overlapping ranges merge
    checkParses(" 1 , 3 - 5 ", {1, 3, 4, 5});       // spaces around items
    checkParses("10-20", {10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20});
    checkParses("1-50", [] { std::vector<std::size_t> v; for (std::size_t i = 1; i <= 50; ++i) v.push_back(i); return v; }());

    // ── Grammar: what is rejected, and as what ───────────────────────────
    checkRejected("", ParseError::EmptyItem, "empty selection");
    checkRejected("   ", ParseError::EmptyItem, "whitespace only");
    checkRejected("1,,3", ParseError::EmptyItem, "empty item between commas");
    checkRejected("1,", ParseError::EmptyItem, "trailing comma");
    checkRejected("abc", ParseError::NotANumber, "not a number");
    checkRejected("3.5", ParseError::NotANumber, "decimal");
    checkRejected("-5", ParseError::NotANumber, "negative / missing range start");
    checkRejected("5-", ParseError::NotANumber, "missing range end");
    checkRejected("1-2-3", ParseError::NotANumber, "two dashes");
    checkRejected("+3", ParseError::NotANumber, "sign");
    checkRejected("1 2", ParseError::NotANumber, "space inside a number");
    checkRejected("5-3", ParseError::Reversed, "reversed range is not guessed at");
    checkRejected("1,5-3", ParseError::Reversed, "a reversed range inside a list");

    {
        const auto parsed = HistorySelection::parse("1,abc,3");
        check(parsed.offendingItem == "abc", "the failing item is reported as written");
    }

    // ── Bounds: all or nothing ───────────────────────────────────────────
    checkOutOfRange("11", 10, "11");
    checkOutOfRange("0", 10, "0");                  // numbering starts at 1
    checkOutOfRange("8-12", 10, "8-12");            // partly out still refuses
    checkOutOfRange("1,11,3", 10, "11");            // one bad item refuses the list
    checkOutOfRange("11, 14-20", 10, "11, 14-20");  // every offender is named
    checkOutOfRange("1", 0, "1");                   // empty history
    checkOutOfRange("99999999999999999999999", 10, "99999999999999999999999"); // overflow is a number, just too big
    checkParses("10", {10}, 10);                    // the last entry is in range

    // ── format(): compact 1-based form, round-trips through parse() ──────
    check(HistorySelection::format({0, 1, 2, 4}) == "1-3,5", "format compresses runs");
    check(HistorySelection::format({4, 0, 2, 1, 1}) == "1-3,5", "format sorts and dedupes");
    check(HistorySelection::format({7}) == "8", "format of a single position");
    check(HistorySelection::format({}).empty(), "format of nothing is empty");
    {
        const std::vector<std::size_t> original{0, 2, 3, 4, 9, 11, 12};
        const auto reparsed = HistorySelection::resolve(
            HistorySelection::parse(HistorySelection::format(original)).items, 50);
        check(reparsed.indices == original, "format() output parses back to the same positions");
    }

    // ── matching(): the popup's search rule ──────────────────────────────
    {
        ClipboardManager manager(50, 500);
        seed(manager, {"Password: hunter2", "lunch order", "my PASSWORD reset link", "notes"});
        const auto matches = HistorySelection::matching(manager.history(), "password");
        check(matches == std::vector<std::size_t>{0, 2}, "search matching is case-insensitive substring");
        check(HistorySelection::matching(manager.history(), "zzz").empty(), "no match selects nothing");
        check(manager.search("password").size() == matches.size(),
              "delete-by-search selects exactly what the popup's search shows");
    }

    // ── removeEntries(): versioned, all or nothing ───────────────────────
    {
        ClipboardManager manager(50, 500);
        seed(manager, {"a", "b", "c", "d", "e"});
        const HistorySnapshot snap = manager.snapshot();
        check(snap.entries.size() == 5, "snapshot carries every entry");

        check(manager.removeEntries({1, 3}, snap.version) == RemoveStatus::Removed,
              "removing with the current version succeeds");
        check(contents(manager) == std::vector<std::string>{"a", "c", "e"},
              "the selected entries, and only those, are gone");

        check(manager.removeEntries({0}, snap.version) == RemoveStatus::HistoryChanged,
              "a stale version is refused");
        check(contents(manager) == std::vector<std::string>{"a", "c", "e"},
              "a refused removal changes nothing");

        const auto fresh = manager.snapshot();
        check(fresh.version != snap.version, "a removal changes the version");
        check(manager.removeEntries({0, 3}, fresh.version) == RemoveStatus::OutOfRange,
              "an index past the end is refused");
        check(contents(manager).size() == 3, "out of range deletes nothing, not even the valid part");

        check(manager.removeEntries({2, 0, 2}, fresh.version) == RemoveStatus::Removed,
              "unsorted indices with duplicates are accepted");
        check(contents(manager) == std::vector<std::string>{"c"}, "duplicates delete once");
    }

    {
        // Every other kind of history change must also move the version, or
        // a deletion could act on positions that have since shifted.
        ClipboardManager manager(50, 500);
        seed(manager, {"x", "y"});
        auto before = manager.snapshot().version;
        manager.clearHistory();
        check(manager.snapshot().version != before, "clearHistory changes the version");

        seed(manager, {"x", "y"});
        before = manager.snapshot().version;
        seed(manager, {"x", "y"});
        check(manager.snapshot().version != before, "loadHistory changes the version");
    }

    // ── Deleting what is still on the clipboard ──────────────────────────
    {
        // The deleted entry must not be re-captured by the poller just
        // because it is still on the system clipboard; copying it again
        // later must add it back as usual.
        //
        // The secret is captured by the running poller before it is deleted,
        // so the deletion happens in steady state. Deleting straight after
        // start() would race the poller's own startup, which records the
        // current clipboard as already seen and would mask a regression.
        FakeClipboardManager manager(50, 5);
        seed(manager, {"older"});
        manager.setClipboard("older");
        std::thread poller([&manager] { manager.start(); });

        // At startup the poller records whatever is on the clipboard as
        // already seen, so a value set before it has started is never
        // captured. Offering a new value each time until one is captured
        // proves it is polling before the test relies on it.
        int warmups = 0;
        check(eventually([&]
                         {
                             manager.setClipboard("warmup " + std::to_string(++warmups));
                             std::this_thread::sleep_for(std::chrono::milliseconds(15));
                             const auto h = manager.history();
                             return !h.empty() && h.front().content.rfind("warmup", 0) == 0;
                         }),
              "the poller starts");

        manager.setClipboard("secret");
        check(eventually([&] { return hasEntry(manager, "secret"); }), "the poller captures the secret");

        check(manager.removeEntries({0}, manager.snapshot().version) == RemoveStatus::Removed,
              "the entry on the clipboard can be deleted");
        std::this_thread::sleep_for(std::chrono::milliseconds(150)); // ~30 polls
        check(!hasEntry(manager, "secret"), "a deleted entry is not re-captured from the clipboard");

        manager.setClipboard("something else");
        check(eventually([&] { return hasEntry(manager, "something else"); }),
              "the poller is running (so the check above was not vacuous)");

        manager.setClipboard("secret");
        check(eventually([&] { return hasEntry(manager, "secret"); }),
              "copying the deleted text again adds it back");

        manager.stop();
        poller.join();
    }

    // ── Snapshot wire format ─────────────────────────────────────────────
    {
        ClipboardManager manager(50, 500);
        seed(manager, {"line one\\nline two", "has | a pipe", "plain"});
        const HistorySnapshot original = manager.snapshot();

        HistorySnapshot parsed;
        check(ClipboardManager::parseSnapshot(manager.serializeSnapshot(), parsed),
              "a serialized snapshot parses");
        check(parsed.version == original.version, "the version survives the round trip");
        check(parsed.entries.size() == 3, "every entry survives the round trip");
        if (parsed.entries.size() == 3)
        {
            check(parsed.entries[0].content == "line one\nline two", "newlines survive");
            check(parsed.entries[1].content == "has | a pipe", "pipes inside content survive");
        }

        HistorySnapshot untouched;
        untouched.version = 77;
        check(!ClipboardManager::parseSnapshot("1700000000|not a snapshot\n", untouched),
              "data without a version line is rejected");
        check(!ClipboardManager::parseSnapshot("V 12abc\n", untouched), "a malformed version is rejected");
        check(untouched.version == 77, "a rejected parse leaves the output untouched");

        ClipboardManager empty(50, 500);
        HistorySnapshot emptyParsed;
        check(ClipboardManager::parseSnapshot(empty.serializeSnapshot(), emptyParsed) &&
                  emptyParsed.entries.empty(),
              "an empty history round-trips");
    }

    // ── saveHistory(): atomic replace ────────────────────────────────────
    {
        const auto path = (std::filesystem::temp_directory_path() / "history_selection_save.txt").string();
        ClipboardManager manager(50, 500);
        seed(manager, {"keep", "drop"});
        manager.removeEntries({1}, manager.snapshot().version);
        manager.saveHistory(path);

        ClipboardManager reloaded(50, 500);
        reloaded.loadHistory(path);
        check(contents(reloaded) == std::vector<std::string>{"keep"}, "a deletion persists through save and load");
        check(!std::filesystem::exists(path + ".tmp"), "no temporary file is left behind");
        std::remove(path.c_str());
    }

    if (g_failures == 0)
    {
        std::cout << "history_selection_test: all checks passed\n";
        return 0;
    }
    std::cerr << "history_selection_test: " << g_failures << " check(s) failed\n";
    return 1;
}
