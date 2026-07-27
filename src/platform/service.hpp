#pragma once

#include "platform/paths.h"
#include "ClipboardManager.h"

#include <string>

namespace Service
{
    // Path where the PID file will be saved
    const std::string PID_FILE_PATH = getDataDir() + "clipboard-manager.pid"; // For Windows, we will adapt this dynamically
    const std::string SOCKET_PATH = getSocketPath();

    /**
     * @brief Detach into the background as a daemon.
     *
     * On Unix this forks, starts a new session, and then RE-EXECUTES this same
     * binary — hence the argv passthrough. The re-exec is not optional
     * bookkeeping: macOS's libdispatch/XPC (which AppKit is built on) are
     * explicitly unsupported in a forked child that never calls exec(), and
     * running the popup that way sent AppKit into an infinite
     * launch-service-retry loop that pegged a full CPU core. exec() gives the
     * daemon a clean process image and fixes it. See the implementation in
     * service_unix.cpp for the full explanation.
     *
     * @param argv  The original argv, re-used verbatim for the exec. The
     *              re-executed process is told not to daemonize again via an
     *              environment marker, so it proceeds straight to running.
     */
    int daemonize(char *argv[]);

    /// True when this process is the post-exec daemon (see daemonize()), i.e.
    /// it must NOT try to daemonize a second time.
    bool isReExecutedDaemon();
    int stop();
    void createHistoryRequestSocket(ClipboardManager &manager);
    void requestHistory();

    /**
     * @brief Check whether a clipboard-manager daemon is already running.
     *
     * Reads the PID file and verifies the process it names is still alive
     * (kill(pid, 0) on Unix / OpenProcess+GetExitCodeProcess on Windows — the
     * same liveness check --kill already relies on). A stale PID file (the
     * process crashed or the machine rebooted without a clean --kill) is
     * treated as "not running" and does not block a fresh start.
     *
     * This can't fully distinguish "our own daemon" from an unrelated process
     * that happens to have been assigned the same PID since ours exited (PID
     * reuse) — a rare enough collision in practice that this project accepts
     * the same level of rigor --kill already uses, rather than adding
     * per-platform executable-path verification for a single-user tool.
     *
     * @return The PID of the running daemon if one is found, or 0 if none is.
     */
    long isAlreadyRunning();
}