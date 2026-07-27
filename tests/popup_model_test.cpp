// popup_model_test.cpp
//
// Unit tests for PopupModel, the shared pagination/search logic behind the
// hotkey popup on all three platforms. Because the model touches no UI
// toolkit, this behaviour can be verified without a GUI — previously it was
// reachable only by opening the popup by hand on each OS.
//
// Covers: page slicing and bounds, page clamping without wraparound, the
// search view (unpaginated, singular/plural status), placeholder rows for the
// empty and no-match cases, newline collapsing, and reset() semantics.

#include "PopupModel.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace
{
    int g_failures = 0;

    // Not assert(): Release builds define NDEBUG, which strips assert()
    // entirely, and Release is what CI builds. A plain check always runs.
    void check(bool condition, const std::string &description)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << description << "\n";
            ++g_failures;
        }
    }

    void checkEqual(const std::string &actual, const std::string &expected,
                    const std::string &description)
    {
        if (actual != expected)
        {
            std::cerr << "FAIL: " << description << "\n"
                      << "        expected: [" << expected << "]\n"
                      << "        actual:   [" << actual << "]\n";
            ++g_failures;
        }
    }

    // Seeds a manager via loadHistory(), the only way to populate one without
    // running the background poller. Entries are written newest-first,
    // matching the on-disk format.
    //
    // Takes the manager by reference because ClipboardManager owns a mutex and
    // so is neither copyable nor movable — it cannot be returned by value.
    void seedManager(ClipboardManager &manager, const std::vector<std::string> &newestFirst)
    {
        const std::filesystem::path path =
            std::filesystem::temp_directory_path() / "popup_model_test_history.txt";
        {
            std::ofstream out(path);
            // Timestamps descend so the file reads newest-first; their exact
            // values are irrelevant to PopupModel.
            long long stamp = 1700000000 + static_cast<long long>(newestFirst.size());
            for (const std::string &content : newestFirst)
            {
                out << stamp-- << "|" << content << "\n";
            }
        }

        manager.loadHistory(path.string());
        std::remove(path.string().c_str());
    }

    std::vector<std::string> numberedEntries(size_t count)
    {
        std::vector<std::string> entries;
        entries.reserve(count);
        for (size_t i = 0; i < count; ++i)
        {
            entries.push_back("entry-" + std::to_string(i));
        }
        return entries;
    }

    constexpr const char *kHint = "  (< / >)";
}

int main()
{
    // ── totalPages ───────────────────────────────────────────────────────
    check(PopupModel::totalPages(0) == 1, "0 entries still reports 1 page");
    check(PopupModel::totalPages(1) == 1, "1 entry is 1 page");
    check(PopupModel::totalPages(10) == 1, "exactly one full page is 1 page");
    check(PopupModel::totalPages(11) == 2, "11 entries spill onto a 2nd page");
    check(PopupModel::totalPages(50) == 5, "the 50-entry cap is 5 pages");

    // ── Empty history ────────────────────────────────────────────────────
    {
        ClipboardManager manager(50, 500);
        seedManager(manager, {});
        PopupModel model(kHint);
        const PopupModel::View view = model.build(manager);

        check(view.rows.size() == 1, "empty history renders exactly one row");
        checkEqual(view.rows[0].display, "(clipboard history is empty)",
                   "empty history shows its placeholder");
        check(view.rows[0].content.empty(),
              "placeholder row carries no content, so it cannot be activated");
        checkEqual(view.statusText, "Page 1 of 1  (< / >)",
                   "empty history still reports Page 1 of 1");
    }

    // ── Pagination ───────────────────────────────────────────────────────
    {
        ClipboardManager manager(50, 500);
        seedManager(manager, numberedEntries(25));
        PopupModel model(kHint);

        PopupModel::View view = model.build(manager);
        check(view.rows.size() == PopupModel::kPageSize, "page 1 holds a full page");
        checkEqual(view.rows[0].display, "entry-0", "page 1 starts at the newest entry");
        checkEqual(view.rows[9].display, "entry-9", "page 1 ends at the 10th entry");
        checkEqual(view.statusText, "Page 1 of 3  (< / >)", "25 entries is 3 pages");

        model.changePage(manager, +1);
        view = model.build(manager);
        checkEqual(view.rows[0].display, "entry-10", "page 2 continues where page 1 ended");
        checkEqual(view.statusText, "Page 2 of 3  (< / >)", "status follows the page");

        // Last page is partial: 25 entries leaves 5 on page 3.
        model.changePage(manager, +1);
        view = model.build(manager);
        check(view.rows.size() == 5, "the final page holds only the remainder");
        checkEqual(view.rows[4].display, "entry-24", "the final page ends at the oldest entry");

        // Clamping, not wraparound, at both ends.
        model.changePage(manager, +1);
        check(model.currentPage() == 2, "paging past the last page stays on it");
        model.changePage(manager, -5);
        check(model.currentPage() == 0, "paging back past the first page stays on it");
    }

    // ── Search ───────────────────────────────────────────────────────────
    {
        ClipboardManager manager(50, 500);
        seedManager(manager, {"alpha one", "beta", "alpha two"});
        PopupModel model(kHint);

        model.setQuery("alpha");
        check(model.isSearching(), "a non-empty query means searching");

        PopupModel::View view = model.build(manager);
        check(view.rows.size() == 2, "search lists only matching entries");
        checkEqual(view.statusText, "2 matches", "plural match count");
        check(view.rows[0].content == "alpha one" || view.rows[0].content == "alpha two",
              "search rows carry the matching entry's exact content");

        model.setQuery("beta");
        view = model.build(manager);
        checkEqual(view.statusText, "1 match", "singular match count");

        model.setQuery("nothing-matches-this");
        view = model.build(manager);
        check(view.rows.size() == 1, "a fruitless search renders one placeholder row");
        checkEqual(view.rows[0].display, "(no matches)", "no-match placeholder");
        check(view.rows[0].content.empty(), "no-match placeholder cannot be activated");
        checkEqual(view.statusText, "0 matches", "zero uses the plural form");

        // Search must not be paginated: 25 matches all appear at once.
        ClipboardManager many(50, 500);
        seedManager(many, numberedEntries(25));
        PopupModel manyModel(kHint);
        manyModel.setQuery("entry-");
        check(manyModel.build(many).rows.size() == 25,
              "search is not paginated — every match is listed");
    }

    // ── Newline collapsing ───────────────────────────────────────────────
    {
        // loadHistory() unescapes "\\n" back into a real newline, so this
        // seeds an entry that genuinely spans lines.
        ClipboardManager manager(50, 500);
        seedManager(manager, {"first\\nsecond"});
        PopupModel model(kHint);
        const PopupModel::View view = model.build(manager);

        checkEqual(view.rows[0].display, "first second",
                   "newlines collapse to spaces so a row never spans lines");
        checkEqual(view.rows[0].content, "first\nsecond",
                   "content keeps the original newline for pasting");
    }

    // ── reset() ──────────────────────────────────────────────────────────
    {
        ClipboardManager manager(50, 500);
        seedManager(manager, numberedEntries(25));
        PopupModel model(kHint);

        model.changePage(manager, +2);
        model.setQuery("entry-1");
        check(model.currentPage() == 2 && model.isSearching(), "state was modified");

        model.reset();
        check(model.currentPage() == 0, "reset returns to the first page");
        check(!model.isSearching(), "reset clears the search query");
        checkEqual(model.build(manager).statusText, "Page 1 of 3  (< / >)",
                   "reset restores the paginated view");
    }

    if (g_failures == 0)
    {
        std::cout << "popup_model_test: all checks passed\n";
        return 0;
    }
    std::cerr << "popup_model_test: " << g_failures << " check(s) failed\n";
    return 1;
}
