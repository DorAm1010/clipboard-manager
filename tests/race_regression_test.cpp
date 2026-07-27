// race_regression_test.cpp
//
// Regression test for the start/stop data race that could hang shutdown.
//
// Asserts the invariant that stop() is the only writer of m_running: if
// start() ever writes it again, a stop() arriving before the polling thread
// reaches that write is lost, the poll loop never exits, and join() blocks
// forever.
//
// The test runs the "launch start() on a thread, then immediately stop()"
// sequence many times. If the invariant is broken, some iteration's join()
// hangs and CTest's per-test TIMEOUT (set in CMakeLists.txt) fails the test.
// Otherwise every cycle completes and the process exits 0.
//
// This is a stress/timing test, not a formal proof. A ThreadSanitizer build
// would detect the race deterministically and is a worthwhile addition.
//
// See docs/ENGINEERING_NOTES.md for the original failure.

#include "ClipboardManager.h"

#include <chrono>
#include <iostream>
#include <ostream>
#include <streambuf>
#include <thread>

int main()
{
    // The race window is at startup, so many short cycles exercise it well.
    // A few hundred iterations make a surviving regression virtually certain
    // to hang rather than slip through intermittently.
    constexpr int kIterations = 300;

    // The manager prints "Started/Stopped" lines on every cycle. Silence its
    // stdout for the duration so the test output stays readable; restore it
    // afterwards for the final summary line.
    std::streambuf *const realCout = std::cout.rdbuf();
    class NullBuffer : public std::streambuf
    {
        int overflow(int c) override { return c; } // discard everything
    } nullBuffer;
    std::cout.rdbuf(&nullBuffer);

    for (int i = 0; i < kIterations; ++i)
    {
        // Small poll interval so a (correctly) running loop wakes quickly; the
        // history bound is irrelevant here.
        ClipboardManager mgr(/*maxHistory=*/16, /*pollIntervalMs=*/5);

        std::thread worker([&mgr]() { mgr.start(); });

        // Immediately request a stop: the ordering under test, where stop()
        // may execute before the worker thread runs start()'s body.
        mgr.stop();

        // If the invariant is broken this join() blocks forever and CTest's
        // TIMEOUT fails the test; otherwise it returns promptly every time.
        worker.join();
    }

    std::cout.rdbuf(realCout); // restore stdout
    std::cout << "race_regression: " << kIterations
              << " start/stop cycles completed without hanging\n";
    return 0;
}
