// history_commands_test.cpp
//
// End-to-end tests of the history commands — `--history`, `--clear` and
// `--clear-matching` — and of the daemon's side of the protocol, without a
// socket, a daemon or the real clipboard.
//
// The commands run against a ManagerStore over a manager seeded from a temp
// file, with string streams standing in for the terminal. The daemon's
// request handler (IpcProtocol::handle) is called directly with the same
// request lines the CLI sends.

#include "CliTable.h"
#include "HistoryCommands.h"
#include "IpcProtocol.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    int g_failures = 0;

    // Not assert(): Release defines NDEBUG, which strips it.
    void check(bool condition, const std::string &description)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << description << "\n";
            ++g_failures;
        }
    }

    bool contains(const std::string &haystack, const std::string &needle)
    {
        return haystack.find(needle) != std::string::npos;
    }

    std::string tempPath(const std::string &name)
    {
        return (std::filesystem::temp_directory_path() / name).string();
    }

    void seed(ClipboardManager &manager, const std::vector<std::string> &newestFirst)
    {
        const std::string path = tempPath("history_commands_seed.txt");
        {
            std::ofstream out(path);
            long long stamp = 1700000000 + static_cast<long long>(newestFirst.size());
            for (const auto &content : newestFirst)
                out << stamp-- << "|" << content << "\n";
        }
        manager.loadHistory(path);
        std::remove(path.c_str());
    }

    std::vector<std::string> contents(const ClipboardManager &manager)
    {
        std::vector<std::string> out;
        for (const auto &entry : manager.history())
            out.push_back(entry.content);
        return out;
    }

    std::vector<std::string> fileContents(const std::string &path)
    {
        ClipboardManager reloaded(50, 500);
        reloaded.loadHistory(path);
        return contents(reloaded);
    }

    const std::vector<std::string> kFive{"alpha", "Password: hunter2", "charlie", "my PASSWORD link", "echo"};

    // One command run: a fresh manager seeded with kFive, persisted to its
    // own temp file, with captured output.
    struct Run
    {
        ClipboardManager manager{50, 500};
        std::string path = tempPath("history_commands_run.txt");
        HistoryCommands::ManagerStore store{manager, path};
        std::istringstream in;
        std::ostringstream out;
        std::ostringstream err;
        HistoryCommands::Io io{in, out, err, /*inputIsTerminal=*/true, /*errColor=*/false, /*outColor=*/false};
        int exitCode = -1;

        explicit Run(const std::vector<std::string> &history = kFive, const std::string &input = "")
            : in(input)
        {
            std::remove(path.c_str());
            seed(manager, history);
        }
        ~Run() { std::remove(path.c_str()); }

        Run &clear(HistoryCommands::Target target, const std::string &argument, bool yes = true)
        {
            exitCode = HistoryCommands::clear(store, {target, argument, yes}, io);
            return *this;
        }

        bool fileWritten() const { return std::filesystem::exists(path); }
    };

    using HistoryCommands::Target;

    // A store whose history changes between the snapshot the command previews
    // and the removal it then asks for — as when something is copied while
    // the user is reading the confirmation prompt.
    class RacingStore : public HistoryCommands::ManagerStore
    {
    public:
        RacingStore(ClipboardManager &manager, const std::string &path)
            : ManagerStore(manager, path), m_manager(manager) {}

        HistoryCommands::RemoveOutcome remove(const std::vector<std::size_t> &indices,
                                              std::uint64_t version) override
        {
            seed(m_manager, {"just copied", "alpha", "Password: hunter2", "charlie", "my PASSWORD link", "echo"});
            return ManagerStore::remove(indices, version);
        }

    private:
        ClipboardManager &m_manager;
    };
}

int main()
{
    // ── --clear N ────────────────────────────────────────────────────────
    {
        Run run;
        run.clear(Target::Numbers, "2");
        check(run.exitCode == 0, "deleting one valid entry succeeds");
        check(contents(run.manager) == std::vector<std::string>{"alpha", "charlie", "my PASSWORD link", "echo"},
              "entry 2 (and only entry 2) is gone");
        check(contains(run.out.str(), "Deleted 1 entry."), "success names the count, singular");
        check(fileContents(run.path) == contents(run.manager), "the deletion is saved to disk immediately");
    }
    {
        Run run;
        run.clear(Target::Numbers, "1,3-4");
        check(run.exitCode == 0, "a comma list with a range succeeds");
        check(contents(run.manager) == std::vector<std::string>{"Password: hunter2", "echo"},
              "1, 3 and 4 are gone");
        check(contains(run.out.str(), "Deleted 3 entries."), "success names the count, plural");
    }
    {
        Run run;
        run.clear(Target::Numbers, "5");
        check(run.exitCode == 0 && contents(run.manager).size() == 4, "the last entry is in range");
    }

    // ── Out of range: refuse everything, say why ─────────────────────────
    {
        Run run;
        run.clear(Target::Numbers, "11");
        check(run.exitCode == 1, "out of range exits non-zero");
        check(contents(run.manager).size() == 5, "out of range deletes nothing");
        check(!run.fileWritten(), "out of range does not touch the file");
        check(contains(run.err.str(), "Index out of range: 11"), "names the offending index");
        check(contains(run.err.str(), "History has 5 entries (valid: 1-5). Nothing was deleted."),
              "states the valid range and that nothing happened");
    }
    {
        Run run;
        run.clear(Target::Numbers, "4-6");
        check(run.exitCode == 1 && contents(run.manager).size() == 5,
              "a range partly out of range deletes nothing, not even its valid part");
        check(contains(run.err.str(), "Index out of range: 4-6"), "names the range as typed");
    }
    {
        Run run;
        run.clear(Target::Numbers, "1,0,9-12");
        check(contains(run.err.str(), "Index out of range: 0, 9-12"), "names every offender in a list");
        check(contents(run.manager).size() == 5, "a list with offenders deletes nothing");
    }
    {
        Run run({});
        run.clear(Target::Numbers, "1");
        check(run.exitCode == 1, "any number is out of range on an empty history");
        check(contains(run.err.str(), "The history is empty. Nothing was deleted."), "says the history is empty");
    }
    {
        Run run({"only"});
        run.clear(Target::Numbers, "2");
        check(contains(run.err.str(), "History has 1 entry (valid: 1)."), "singular wording for a one-entry history");
    }

    // ── Malformed input is not "out of range" ────────────────────────────
    {
        Run run;
        run.clear(Target::Numbers, "abc");
        check(run.exitCode == 1 && contents(run.manager).size() == 5, "a non-number deletes nothing");
        check(contains(run.err.str(), "Invalid index: 'abc'"), "a non-number is reported as invalid");
        check(contains(run.err.str(), "Use a number (3), a range (2-5), or a comma list (1,3,5-7)."),
              "the grammar is explained");
    }
    {
        Run run;
        run.clear(Target::Numbers, "5-3");
        check(contains(run.err.str(), "Invalid range: '5-3' starts after it ends."), "a reversed range is explained");
        check(contents(run.manager).size() == 5, "a reversed range is not guessed at");
    }
    {
        Run run;
        run.clear(Target::Numbers, "1,,3");
        check(contains(run.err.str(), "has an empty item"), "an empty list item is explained");
    }

    // ── Preview numbers are history positions ────────────────────────────
    {
        Run run;
        run.clear(Target::Numbers, "4");
        check(contains(run.out.str(), "│ 4 │"), "the preview shows the entry's own number, not 1");
        check(contains(run.out.str(), "my PASSWORD link"), "the preview shows the entry being deleted");
        check(!contains(run.out.str(), "alpha"), "the preview shows nothing that is not being deleted");
    }

    // ── Confirmation ─────────────────────────────────────────────────────
    {
        Run run(kFive, "y\n");
        run.clear(Target::Numbers, "1", /*yes=*/false);
        check(run.exitCode == 0 && contents(run.manager).size() == 4, "'y' confirms");
        check(contains(run.out.str(), "Delete 1 entry? [y/N]"), "the prompt states the count");
    }
    {
        Run run(kFive, "YES\n");
        run.clear(Target::Numbers, "1", false);
        check(run.exitCode == 0, "'YES' confirms, case-insensitively");
    }
    for (const std::string answer : {"n\n", "\n", "maybe\n", ""})
    {
        Run run(kFive, answer);
        run.clear(Target::Numbers, "1", false);
        check(run.exitCode == 1 && contents(run.manager).size() == 5,
              "anything but yes declines (answer: \"" + answer + "\")");
        check(!run.fileWritten(), "a declined deletion does not touch the file");
        check(contains(run.out.str(), "Nothing was deleted."),
              "a declined deletion says so (answer: \"" + answer + "\")");
    }
    {
        Run run;
        run.io.inputIsTerminal = false;
        run.clear(Target::Numbers, "1", false);
        check(run.exitCode == 1 && contents(run.manager).size() == 5,
              "without a terminal, nothing is deleted unless --yes was given");
        check(contains(run.err.str(), "--yes"), "and the message says how to proceed");
    }

    // ── --clear with no number ───────────────────────────────────────────
    {
        Run run(kFive, "y\n");
        run.clear(Target::All, "", false);
        check(run.exitCode == 0 && contents(run.manager).empty(), "clear all empties the history");
        check(contains(run.out.str(), "Delete 5 entries? [y/N]"), "clear all asks first");
        check(fileContents(run.path).empty(), "clear all is saved to disk");
    }
    {
        Run run({});
        run.clear(Target::All, "");
        check(run.exitCode == 0, "clearing an empty history is not an error (safe in scripts)");
        check(contains(run.out.str(), "already empty"), "and says so");
    }

    // ── --clear-matching ─────────────────────────────────────────────────
    {
        Run run;
        run.clear(Target::Matching, "password");
        check(run.exitCode == 0, "delete by search succeeds");
        check(contents(run.manager) == std::vector<std::string>{"alpha", "charlie", "echo"},
              "every case-insensitive match is gone, nothing else");
    }
    {
        Run run;
        run.clear(Target::Matching, "zzz");
        check(run.exitCode == 1 && contents(run.manager).size() == 5, "no match deletes nothing");
        check(contains(run.err.str(), "No entries match \"zzz\"."), "and says so");
    }
    {
        Run run;
        run.clear(Target::Matching, "   ");
        check(run.exitCode == 1 && contents(run.manager).size() == 5,
              "empty search text is refused rather than matching everything");
    }

    // ── The history changes between preview and removal ──────────────────
    {
        ClipboardManager manager(50, 500);
        seed(manager, kFive);
        const std::string path = tempPath("history_commands_race.txt");
        std::remove(path.c_str());
        RacingStore store(manager, path);
        std::istringstream in;
        std::ostringstream out, err;
        HistoryCommands::Io io{in, out, err, true, false, false};

        const int code = HistoryCommands::clear(store, {Target::Numbers, "2", true}, io);
        check(code == 1, "a deletion against a changed history fails");
        check(contents(manager).size() == 6 && contents(manager)[2] == "Password: hunter2",
              "the entry that has since moved to position 2 is NOT deleted in its place");
        check(contains(err.str(), "The history changed before the deletion went through"),
              "the user is told why");
        check(!std::filesystem::exists(path), "nothing is written");
    }

    // ── --history ────────────────────────────────────────────────────────
    {
        Run run;
        check(HistoryCommands::list(run.store, run.io) == 0, "listing succeeds");
        check(contains(run.out.str(), "Clipboard History (5 entries)"), "the listing states its size");
        check(contains(run.out.str(), "│ 5 │") && contains(run.out.str(), "echo"), "entries are numbered");
    }
    {
        Run run({});
        HistoryCommands::list(run.store, run.io);
        check(contains(run.out.str(), "(history is empty)"), "an empty listing says so");
    }

    // ── Untrusted clipboard text cannot drive the terminal ───────────────
    {
        const std::string hostile = "a\x1b[2K\x1b]52;c;ZXZpbA==\x07" "b\x7f\xc2\x9b" "31mc\td";
        // (Split literals: a hex escape is greedy, so "\x07b" would be one byte.)
        const std::string shown = CliTable::truncate(hostile, 200);
        check(shown.find('\x1b') == std::string::npos, "ESC is never printed");
        check(shown.find('\x07') == std::string::npos, "BEL is never printed");
        check(shown.find('\x7f') == std::string::npos, "DEL is never printed");
        check(shown.find("\xc2\x9b") == std::string::npos, "a C1 control (single-byte CSI) is never printed");
        check(contains(shown, "␛") && contains(shown, "␇") && contains(shown, "␡"),
              "control characters stay visible as stand-ins");
        check(contains(shown, "c d"), "a tab becomes a space");
        check(CliTable::truncate("café ⏎ naïve", 200) == "café ⏎ naïve", "ordinary UTF-8 is untouched");
        check(CliTable::truncate("line1\nline2", 200) == "line1⏎line2", "line breaks still become ⏎");

        // Judged per code point under strict UTF-8, never per byte.
        auto clean = [](const std::string &in)
        {
            const std::string out = CliTable::truncate(in, 500);
            for (unsigned char c : out)
                if (c < 0x20 || c == 0x7F)
                    return false;
            return out.find("\xc2\x80") == std::string::npos && out.find('\x9b') == std::string::npos;
        };
        check(clean("a\x9b" "31mb"), "a lone 0x9B (invalid UTF-8, an 8-bit CSI) is not passed through");
        check(CliTable::truncate("a\x9b" "31mb", 50) == "a\xEF\xBF\xBD" "31mb", "and becomes U+FFFD");
        check(clean(std::string(40, '\x80')), "a run of stray continuation bytes is replaced");
        check(CliTable::truncate(std::string(3, '\x80'), 50) == "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD",
              "each stray byte becomes one visible U+FFFD (so it also takes up a column)");
        check(CliTable::truncate("x\xe2\x82", 50) == "x\xEF\xBF\xBD\xEF\xBF\xBD", "a sequence cut off at the end is replaced");
        check(CliTable::truncate("\xc0\xaf", 50) == "\xEF\xBF\xBD\xEF\xBF\xBD", "an overlong encoding is replaced");
        check(CliTable::truncate("\xed\xa0\x80", 50).find("\xed\xa0") == std::string::npos, "a UTF-16 surrogate is replaced");
        check(CliTable::truncate("\xe2\x80\xae" "evil", 50) == "\xEF\xBF\xBD" "evil", "a bidi override (U+202E) is replaced");
        check(CliTable::truncate("\xf0\x9f\x98\x80 ok", 50) == "\xf0\x9f\x98\x80 ok", "a valid 4-byte character is kept");
        check(CliTable::truncate("\xe2\x82\xac" "10", 50) == "\xe2\x82\xac" "10", "a valid 3-byte character is kept");

        // The deletion preview is where this matters most: an entry must not
        // be able to redraw the preview the user is confirming.
        Run run({"\x1b[1A\x1b[2Kinnocent", "other"});
        run.clear(Target::Numbers, "1");
        check(run.out.str().find('\x1b') == std::string::npos,
              "the deletion preview contains no escape sequences from entry text");
    }

    // ── Interactive mode's c / cm ────────────────────────────────────────
    {
        using P = HistoryCommands::InteractiveParse;
        HistoryCommands::ClearRequest r;
        std::string error;
        auto parse = [&](const std::string &line)
        {
            error.clear();
            return HistoryCommands::parseInteractiveClear(line, r, error);
        };

        check(parse("c") == P::Ok && r.target == Target::All, "c alone clears everything");
        check(parse("clear") == P::Ok && r.target == Target::All, "clear alone clears everything");
        check(parse("  c  ") == P::Ok && r.target == Target::All, "surrounding spaces are ignored");
        check(parse("c 3") == P::Ok && r.target == Target::Numbers && r.argument == "3", "c N");
        check(parse("c 1,3,5-7") == P::Ok && r.argument == "1,3,5-7", "c with a list");
        check(parse("clear 2-4") == P::Ok && r.argument == "2-4", "clear with a range");
        check(parse("c abc") == P::Ok && r.target == Target::Numbers,
              "a bad selection is passed on, to be reported by clear()");
        check(parse("cm hunter") == P::Ok && r.target == Target::Matching && r.argument == "hunter", "cm TEXT");
        check(parse("cm two words") == P::Ok && r.argument == "two words", "cm keeps spaces inside the text");
        check(parse("clear-matching x") == P::Ok && r.target == Target::Matching, "clear-matching TEXT");
        check(parse("cm") == P::Error && !error.empty(), "cm without text explains itself");
        check(!r.assumeYes, "interactive deletions always ask");
        for (const std::string other : {"h", "s", "p 3", "q", "c1", "cmx", "", "history"})
        {
            check(parse(other) == P::NotAClearCommand, "\"" + other + "\" is not a clear command");
        }
    }
    {
        // Interactive mode has no --yes, so its hint must not suggest one.
        Run run;
        run.io.inputIsTerminal = false;
        run.io.noTerminalHint = "Interactive deletions always ask.";
        run.clear(Target::All, "", false);
        check(contains(run.err.str(), "Interactive deletions always ask.") && !contains(run.err.str(), "--yes"),
              "the no-terminal hint is the caller's");
    }

    // ── The daemon's side of the protocol ────────────────────────────────
    {
        ClipboardManager manager(50, 500);
        seed(manager, kFive);
        const std::string path = tempPath("history_commands_ipc.txt");
        std::remove(path.c_str());

        HistorySnapshot snap;
        check(ClipboardManager::parseSnapshot(IpcProtocol::handle(manager, "snapshot\r\n", path), snap),
              "snapshot answers with a parseable snapshot (trailing CRLF tolerated)");
        check(snap.entries.size() == 5, "the snapshot carries the history");

        check(IpcProtocol::handle(manager, IpcProtocol::deleteRequest(snap.version, {1}), path) == "OK 1\n",
              "a delete with the current version is applied");
        check(fileContents(path).size() == 4, "the daemon saves straight after deleting");

        check(IpcProtocol::handle(manager, IpcProtocol::deleteRequest(snap.version, {0}), path) == "CHANGED\n",
              "a delete with a stale version is refused");
        check(contents(manager).size() == 4, "and changes nothing");

        const auto current = manager.snapshot().version;
        check(IpcProtocol::handle(manager, "delete " + std::to_string(current) + " 9", path) == "RANGE\n",
              "an index past the end is refused");
        check(IpcProtocol::handle(manager, "delete " + std::to_string(current) + " 1-99999999999999", path) == "RANGE\n",
              "an absurd range is refused without being expanded");

        for (const std::string bad : {"delete", "delete abc 1", "delete 1x 1", "delete 1 x",
                                      "delete 1", "bogus", ""})
        {
            check(IpcProtocol::handle(manager, bad, path).compare(0, 4, "ERR ") == 0,
                  "malformed request is an error: \"" + bad + "\"");
        }
        check(contents(manager).size() == 4, "malformed requests change nothing");
        std::remove(path.c_str());
    }
    {
        using Kind = IpcProtocol::DeleteReply::Kind;
        check(IpcProtocol::parseDeleteReply("OK 3\n").kind == Kind::Removed &&
                  IpcProtocol::parseDeleteReply("OK 3\n").removed == 3,
              "OK carries the count");
        check(IpcProtocol::parseDeleteReply("CHANGED\n").kind == Kind::HistoryChanged, "CHANGED");
        check(IpcProtocol::parseDeleteReply("RANGE\n").kind == Kind::OutOfRange, "RANGE");
        for (const std::string bad : {"", "OK", "OK x", "OK 3 extra", "ERR bad selection\n", "ok 1"})
        {
            check(IpcProtocol::parseDeleteReply(bad).kind == Kind::Invalid,
                  "an unrecognised reply is not taken as success: \"" + bad + "\"");
        }
    }

    if (g_failures == 0)
    {
        std::cout << "history_commands_test: all checks passed\n";
        return 0;
    }
    std::cerr << "history_commands_test: " << g_failures << " check(s) failed\n";
    return 1;
}
