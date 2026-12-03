// image_entry_test.cpp
//
// Tests for image clipboard entries, against an in-memory fake clipboard
// (the protected readClipboard*/writeClipboard* seam), so nothing here reads
// or overwrites the real system clipboard. Covers:
//   - ImageData helpers: PNG header parsing, base64, labels.
//   - The poller recording an image once, deduplicating a re-copy, and
//     preferring text when the clipboard holds both.
//   - Pasting an image that is NOT the newest entry: the right bytes reach
//     the clipboard, it moves to the front, and the poller doesn't re-record
//     it. Also with two same-size images, whose labels are identical.
//   - Persistence: images round-trip through history.txt as base64; older
//     text-only files still load; a corrupt image line is skipped.
//   - Size limits: oversized images are skipped; the total image budget
//     evicts the least-recently-used images and never text.
//   - The IPC form never carries image bytes.
//   - Copied text crafted to equal an image's key can't crash the poller or
//     be pasted in the image's place.
//
// The "PNGs" here are synthetic: a real signature and IHDR chunk followed by
// filler. The core only ever reads the header (dimensions) and treats the
// rest as opaque bytes, so that is all it needs. Real encode/decode is the
// platform backends' job and is checked by hand on each OS.

#include "ClipboardManager.h"
#include "ImageData.h"
#include "PopupModel.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

namespace
{
    /// Clipboard replaced by memory. Like a real clipboard it holds either
    /// text or an image (or, via setBoth, both), and writing one clears the
    /// other. Locked because the poll thread and the test thread both use it.
    class FakeClipboardManager : public ClipboardManager
    {
    public:
        using ClipboardManager::ClipboardManager;

        void setText(const std::string &text)
        {
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            m_text = text;
            m_png.clear();
        }
        void setImage(const std::string &png)
        {
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            m_text.clear();
            m_png = png;
        }
        void setBoth(const std::string &text, const std::string &png)
        {
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            m_text = text;
            m_png = png;
        }
        std::string text()
        {
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            return m_text;
        }
        std::string image()
        {
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            return m_png;
        }
        int readCount()
        {
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            return m_reads;
        }
        int writeCount()
        {
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            return m_writes;
        }

    protected:
        std::string readClipboard() override
        {
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            ++m_reads;
            return m_text;
        }
        std::string readClipboardImage() override { return image(); }
        void writeClipboard(const std::string &t) override
        {
            setText(t);
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            ++m_writes;
        }
        void writeClipboardImage(const std::string &png) override
        {
            setImage(png);
            std::lock_guard<std::mutex> lock(m_fakeMutex);
            ++m_writes;
        }

    private:
        std::mutex m_fakeMutex;
        std::string m_text;
        std::string m_png;
        int m_writes = 0;
        int m_reads = 0;
    };

    int g_failures = 0;

    // Not assert(): Release builds (what CI runs) define NDEBUG and would
    // compile it out. See paste_entry_by_content_test.cpp.
    void check(bool condition, const std::string &description)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << description << "\n";
            ++g_failures;
        }
    }

    void putBigEndian32(std::string &s, uint32_t v)
    {
        s += static_cast<char>((v >> 24) & 0xFF);
        s += static_cast<char>((v >> 16) & 0xFF);
        s += static_cast<char>((v >> 8) & 0xFF);
        s += static_cast<char>(v & 0xFF);
    }

    /// A header-valid PNG of the given dimensions. `seed` varies the filler
    /// so equal-size images still have different bytes.
    std::string makePng(uint32_t width, uint32_t height, char seed, size_t fillerBytes = 64)
    {
        std::string png("\x89PNG\r\n\x1a\n", 8);
        putBigEndian32(png, 13);
        png += "IHDR";
        putBigEndian32(png, width);
        putBigEndian32(png, height);
        png += std::string("\x08\x06\x00\x00\x00", 5); // depth, colour type, etc.
        png += std::string(4, '\0');                     // CRC (not checked)
        png += std::string(fillerBytes, seed);
        return png;
    }

    /// Poll until `pred` holds or ~3 s pass. The poller runs on its own
    /// thread, so tests wait for an observable effect instead of sleeping a
    /// fixed time.
    bool waitFor(const std::function<bool()> &pred)
    {
        for (int i = 0; i < 300; ++i)
        {
            if (pred())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return pred();
    }

    /// Let the poller run several full cycles.
    void settle() { std::this_thread::sleep_for(std::chrono::milliseconds(80)); }

    /// Runs a manager's poll loop on a thread for the lifetime of the scope.
    ///
    /// start() treats whatever is on the clipboard when it begins as already
    /// seen, so the constructor waits until the loop has read the clipboard
    /// a couple of times. Otherwise a test's first copy can land before that
    /// initial read and be silently ignored as pre-existing content.
    struct Poller
    {
        FakeClipboardManager &mgr;
        std::thread thread;
        explicit Poller(FakeClipboardManager &m) : mgr(m), thread([&m] { m.start(); })
        {
            const int before = m.readCount();
            waitFor([&] { return m.readCount() >= before + 2; });
        }
        ~Poller()
        {
            mgr.stop();
            thread.join();
        }
    };

    std::string tempFile(const std::string &name)
    {
        return (std::filesystem::temp_directory_path() / name).string();
    }

    // ─── ImageData helpers ───────────────────────────────────────────────────

    void testHelpers()
    {
        uint32_t w = 0, h = 0;
        check(ImageData::pngDimensions(makePng(1280, 720, 'a'), w, h) && w == 1280 && h == 720,
              "pngDimensions reads width and height from IHDR");
        check(!ImageData::pngDimensions("", w, h), "empty data is not a PNG");
        check(!ImageData::pngDimensions("GIF89a........................", w, h), "GIF is not a PNG");
        check(!ImageData::pngDimensions(makePng(10, 10, 'a').substr(0, 20), w, h),
              "truncated header is rejected");
        check(!ImageData::pngDimensions(makePng(0, 10, 'a'), w, h), "zero width is rejected");

        // Base64 round trip at every padding length, plus all byte values.
        std::string all;
        for (int i = 0; i < 256; ++i)
            all += static_cast<char>(i);
        for (size_t len = 0; len <= 6; ++len)
        {
            const std::string in = all.substr(0, len);
            std::string out;
            check(ImageData::base64Decode(ImageData::base64Encode(in), out) && out == in,
                  "base64 round trip, length " + std::to_string(len));
        }
        std::string out;
        check(ImageData::base64Decode(ImageData::base64Encode(all), out) && out == all,
              "base64 round trip of every byte value");
        check(ImageData::base64Encode("Man") == "TWFu" && ImageData::base64Encode("M") == "TQ==",
              "base64 matches RFC 4648 vectors");
        check(!ImageData::base64Decode("abc", out), "base64 rejects bad length");
        check(!ImageData::base64Decode("ab$=", out), "base64 rejects bad character");
        check(!ImageData::base64Decode("a=bc", out), "base64 rejects padding in the middle");

        check(ImageData::label(1280, 720, 340 * 1024) == "[Image 1280x720, 340 KB]", "label in KB");
        check(ImageData::label(10, 10, 3 * 1024 * 1024 + 512 * 1024) == "[Image 10x10, 3.5 MB]",
              "label in MB");
    }

    // ─── Polling ─────────────────────────────────────────────────────────────

    void testPollerRecordsAndDedups()
    {
        FakeClipboardManager mgr(50, 5);
        const std::string imgA = makePng(100, 50, 'a');
        Poller poller(mgr);

        mgr.setImage(imgA);
        check(waitFor([&] { return mgr.history().size() == 1; }), "copying an image records an entry");
        {
            auto h = mgr.history();
            check(!h.empty() && h[0].isImage(), "entry is an image");
            check(!h.empty() && h[0].png && *h[0].png == imgA, "entry holds the exact PNG bytes");
            check(!h.empty() && h[0].content == ImageData::label(100, 50, imgA.size()),
                  "entry content is the label");
        }

        mgr.setText("some text");
        check(waitFor([&] { return mgr.history().size() == 2; }), "text after the image is recorded");

        mgr.setImage(imgA); // same image again
        check(waitFor([&] { auto h = mgr.history(); return !h.empty() && h[0].isImage(); }),
              "re-copied image moves to the front");
        settle();
        check(mgr.history().size() == 2, "re-copying the same image does not add a duplicate");

        mgr.setBoth("text wins", makePng(9, 9, 'z'));
        check(waitFor([&] { auto h = mgr.history(); return !h.empty() && h[0].content == "text wins"; }),
              "clipboard with text and an image records the text");
        settle();
        check(mgr.history().size() == 3, "...and does not also record the image");
    }

    // ─── Paste an image that is not the latest entry ─────────────────────────

    void testPasteOlderImage()
    {
        FakeClipboardManager mgr(50, 5);
        const std::string imgA = makePng(640, 480, 'a');
        const std::string imgB = makePng(800, 600, 'b');
        Poller poller(mgr);

        mgr.setImage(imgA);
        check(waitFor([&] { return mgr.history().size() == 1; }), "older: A recorded");
        mgr.setImage(imgB);
        check(waitFor([&] { return mgr.history().size() == 2; }), "older: B recorded");
        mgr.setText("newest text");
        check(waitFor([&] { return mgr.history().size() == 3; }), "older: text recorded");

        // History is now [text, B, A]. Choose A, the oldest, the way the
        // popup does: by the key on its row.
        PopupModel model("");
        const PopupModel::View view = model.build(mgr);
        check(view.rows.size() == 3, "older: popup shows 3 rows");
        if (view.rows.size() != 3)
            return;
        check(view.rows[2].display == ImageData::label(640, 480, imgA.size()), "older: row 3 shows A's label");

        const int writesBefore = mgr.writeCount();
        check(mgr.pasteEntryByKey(view.rows[2].key), "older: pasting A by key succeeds");
        check(mgr.writeCount() == writesBefore + 1, "older: exactly one clipboard write");
        check(mgr.image() == imgA, "older: clipboard holds A's bytes, not B's");
        check(mgr.text().empty(), "older: the text was replaced on the clipboard");

        auto h = mgr.history();
        check(h.size() == 3, "older: still 3 entries");
        if (h.size() == 3)
        {
            check(h[0].isImage() && *h[0].png == imgA, "older: A promoted to the front");
            check(h[1].content == "newest text", "older: text second");
            check(h[2].isImage() && *h[2].png == imgB, "older: B third");
        }

        // The poller now sees A on the clipboard. It must recognise it as what
        // was just pasted, not record it again.
        settle();
        check(mgr.history().size() == 3, "older: poller does not re-record the pasted image");
    }

    void testSameSizeImagesAreDistinct()
    {
        FakeClipboardManager mgr(50, 5);
        const std::string img1 = makePng(300, 200, '1');
        const std::string img2 = makePng(300, 200, '2'); // same size → same label
        Poller poller(mgr);

        mgr.setImage(img1);
        check(waitFor([&] { return mgr.history().size() == 1; }), "same-size: first recorded");
        mgr.setImage(img2);
        check(waitFor([&] { return mgr.history().size() == 2; }),
              "same-size: second is a new entry, not a duplicate");

        PopupModel model("");
        const PopupModel::View view = model.build(mgr);
        if (view.rows.size() != 2)
        {
            check(false, "same-size: popup shows 2 rows");
            return;
        }
        check(view.rows[0].display == view.rows[1].display, "same-size: labels are identical");
        check(view.rows[0].key != view.rows[1].key, "same-size: keys differ");

        check(mgr.pasteEntryByKey(view.rows[1].key) && mgr.image() == img1,
              "same-size: pasting the older one writes its own bytes");
    }

    // ─── Persistence ─────────────────────────────────────────────────────────

    void testSaveLoadRoundTrip()
    {
        const std::string path = tempFile("image_entry_test_history.txt");
        const std::string imgA = makePng(64, 32, 'a', 5000);
        {
            FakeClipboardManager mgr(50, 5);
            Poller poller(mgr);
            mgr.setText("line one\nline two");
            waitFor([&] { return mgr.history().size() == 1; });
            mgr.setImage(imgA);
            waitFor([&] { return mgr.history().size() == 2; });
            mgr.saveHistory(path);
        }

        {
            std::ifstream in(path);
            std::string first;
            std::getline(in, first);
            check(first.rfind("I|", 0) == 0, "image saved as an I| line");
            check(first.find(ImageData::base64Encode(imgA)) != std::string::npos,
                  "image bytes saved inline as base64");
        }
#ifndef _WIN32
        const auto perms = std::filesystem::status(path).permissions();
        check((perms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) ==
                  std::filesystem::perms::none,
              "history file holding images is owner-only (0600)");
#endif

        FakeClipboardManager loaded(50, 5);
        loaded.loadHistory(path);
        auto h = loaded.history();
        check(h.size() == 2, "round trip: 2 entries loaded");
        if (h.size() == 2)
        {
            check(h[0].isImage() && h[0].png && *h[0].png == imgA, "round trip: image bytes identical");
            check(h[0].content == ImageData::label(64, 32, imgA.size()), "round trip: label rebuilt");
            check(!h[1].isImage() && h[1].content == "line one\nline two", "round trip: text intact");
        }
        std::remove(path.c_str());
    }

    void testOldAndCorruptFiles()
    {
        const std::string path = tempFile("image_entry_test_old.txt");
        {
            std::ofstream out(path);
            out << "1700000002|bravo\n";                               // pre-image format
            out << "I|1700000001|not*base64\n";                       // corrupt base64
            out << "I|1700000001|" << ImageData::base64Encode("not a png") << "\n"; // not a PNG
            out << "I|garbage\n";                                      // no timestamp separator
            out << "1700000000|alpha\n";
        }
        FakeClipboardManager mgr(50, 5);
        mgr.loadHistory(path);
        auto h = mgr.history();
        check(h.size() == 2, "old/corrupt: bad image lines skipped, text lines kept");
        if (h.size() == 2)
            check(h[0].content == "bravo" && h[1].content == "alpha", "old/corrupt: order kept");
        std::remove(path.c_str());
    }

    // ─── Limits ──────────────────────────────────────────────────────────────

    void testOversizedImageSkipped()
    {
        FakeClipboardManager mgr(50, 5);
        Poller poller(mgr);
        mgr.setImage(makePng(10, 10, 'x', ImageData::kMaxImageBytes)); // header pushes it over
        settle();
        check(mgr.history().empty(), "image over the byte cap is not recorded");

        mgr.setImage(makePng(100000, 100000, 'y')); // 10^10 pixels
        settle();
        check(mgr.history().empty(), "image over the pixel cap is not recorded");

        mgr.setText("after");
        check(waitFor([&] { return mgr.history().size() == 1; }), "recording resumes after a skipped image");
    }

    void testImageBudgetEvictsOldestImages()
    {
        FakeClipboardManager mgr(50, 5);
        Poller poller(mgr);
        const size_t each = 15u * 1024u * 1024u; // 5 of these exceed the 64 MB budget

        mgr.setText("keep me");
        waitFor([&] { return mgr.history().size() == 1; });
        for (char i = 0; i < 5; ++i)
        {
            mgr.setImage(makePng(10, 10, static_cast<char>('a' + i), each));
            const char want = static_cast<char>('a' + i);
            waitFor([&] { auto h = mgr.history(); return !h.empty() && h[0].isImage() && h[0].png->back() == want; });
        }

        auto h = mgr.history();
        size_t images = 0, total = 0;
        bool haveText = false, haveOldest = false;
        for (const auto &e : h)
        {
            if (e.isImage())
            {
                ++images;
                total += e.png->size();
                haveOldest = haveOldest || e.png->back() == 'a';
            }
            else
                haveText = haveText || e.content == "keep me";
        }
        check(total <= ImageData::kMaxTotalImageBytes, "image budget: total within the budget");
        check(images == 4, "image budget: exactly one image evicted");
        check(!haveOldest, "image budget: the least-recently-used image was the one evicted");
        check(haveText, "image budget: text entries are never evicted for space");
        check(!h.empty() && h[0].isImage() && h[0].png->back() == 'e', "image budget: newest image kept");
    }

    void testIpcCarriesNoImageBytes()
    {
        FakeClipboardManager mgr(50, 5);
        const std::string img = makePng(20, 20, 'q', 300);
        Poller poller(mgr);
        mgr.setImage(img);
        waitFor([&] { return mgr.history().size() == 1; });

        const std::string wire = mgr.serializeHistory();
        check(wire.find(ImageData::label(20, 20, img.size())) != std::string::npos, "IPC shows the label");
        check(wire.find(ImageData::base64Encode(img)) == std::string::npos, "IPC does not carry the image");
        check(wire.find("I|") == std::string::npos, "IPC uses the plain text line format");
    }

    void testClearWithImageOnClipboard()
    {
        FakeClipboardManager mgr(50, 5);
        Poller poller(mgr);
        mgr.setImage(makePng(5, 5, 'c'));
        waitFor([&] { return mgr.history().size() == 1; });
        mgr.clearHistory();
        settle();
        check(mgr.history().empty(), "clear stays cleared while the same image is still on the clipboard");
    }

    // Copied text that is byte-for-byte an image's key must neither crash the
    // poller (it used to dereference the text entry's null png) nor be
    // mistaken for the image when pasting.
    void testCraftedTextCannotPoseAsImage()
    {
        const std::string img = makePng(30, 30, 'k');
        ClipboardEntry probe{std::string{}};
        ClipboardEntry::makeImage(img, probe);
        const std::string imageKey = probe.key();
        const std::string crafted = imageKey; // "\x01image:<hash>"

        check(ClipboardEntry(crafted).key() != imageKey, "crafted: text key differs from the image key");

        // Image first, then the crafted text (the order that crashed).
        {
            FakeClipboardManager mgr(50, 5);
            Poller poller(mgr);
            mgr.setImage(img);
            check(waitFor([&] { return mgr.history().size() == 1; }), "crafted: image recorded");
            mgr.setText(crafted);
            check(waitFor([&] { return mgr.history().size() == 2; }),
                  "crafted: text recorded as its own entry (and the poller survived)");

            check(mgr.pasteEntryByKey(imageKey) && mgr.image() == img,
                  "crafted: the image key still pastes the image");
            check(mgr.pasteEntryByContent(crafted) && mgr.text() == crafted,
                  "crafted: the text pastes as text");
            settle();
            check(mgr.history().size() == 2, "crafted: no duplicates after pasting both");
        }

        // Crafted text first, then the image.
        {
            FakeClipboardManager mgr(50, 5);
            Poller poller(mgr);
            mgr.setText(crafted);
            check(waitFor([&] { return mgr.history().size() == 1; }), "crafted (reverse): text recorded");
            mgr.setImage(img);
            check(waitFor([&] { auto h = mgr.history(); return h.size() == 2 && h[0].isImage(); }),
                  "crafted (reverse): image recorded as a new entry, not merged into the text");
        }
    }
}

int main()
{
    testHelpers();
    testPollerRecordsAndDedups();
    testPasteOlderImage();
    testSameSizeImagesAreDistinct();
    testSaveLoadRoundTrip();
    testOldAndCorruptFiles();
    testOversizedImageSkipped();
    testImageBudgetEvictsOldestImages();
    testIpcCarriesNoImageBytes();
    testClearWithImageOnClipboard();
    testCraftedTextCannotPoseAsImage();

    if (g_failures == 0)
    {
        std::cout << "image_entry_test: all checks passed\n";
        return 0;
    }
    std::cerr << "image_entry_test: " << g_failures << " check(s) failed\n";
    return 1;
}
