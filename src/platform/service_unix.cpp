#if !defined(_WIN32)

#include "service.hpp"
#include "IpcProtocol.h"
#include "platform/paths.h"
#include "ClipboardManager.h"

#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <syslog.h>
#include <csignal>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h> // timeval for SO_RCVTIMEO
#include <poll.h>
#include <chrono>
#include <thread>
#include <filesystem>
#include <cstring>  // strlen, strerror
#include <cstdio>   // std::perror, std::remove
#include <cstdlib>  // EXIT_SUCCESS / EXIT_FAILURE, getenv, setenv
#include <cerrno>   // errno (re-exec failure reporting)
#include <system_error>

#if defined(__APPLE__)
#include <mach-o/dyld.h> // _NSGetExecutablePath (self path for the re-exec)
#endif

// MSG_NOSIGNAL prevents send() from raising SIGPIPE if the peer has closed the
// connection. Linux defines it in <sys/socket.h> (included above), but macOS
// does not — so we only fall back to 0 when the platform header didn't define
// it. This MUST come after <sys/socket.h> so we never redefine the real value.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace fs = std::filesystem;

namespace
{
    // The whole request must arrive within this long. The accept loop
    // serves one connection at a time, so this is what bounds how long any
    // single client can hold it — a per-read timeout alone would not: a
    // client trickling one byte just inside each timeout could keep the loop
    // busy for hours.
    constexpr std::chrono::milliseconds kRequestDeadline{2000};

    // Applied to both ends of every IPC connection.
    //
    // A send timeout, so a client that asks for a large reply and never reads
    // it cannot block the daemon in send() once the socket buffer fills. A
    // receive timeout, which bounds the CLI's wait for the daemon's reply.
    //
    // SO_NOSIGPIPE where the platform has it (macOS), because there
    // MSG_NOSIGNAL does not exist and falls back to 0 above. Without it, a
    // send() to a peer that has gone raises SIGPIPE, whose default action
    // terminates the process. Linux gets the same protection from
    // MSG_NOSIGNAL.
    void configureConnection(int fd)
    {
        timeval timeout{};
        timeout.tv_sec = 2;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    }

    // Reads up to the first newline. Returns false if the line is not
    // complete within kRequestDeadline, on disconnect, or once it exceeds
    // IpcProtocol::kMaxRequestBytes.
    bool readRequestLine(int fd, std::string &out)
    {
        configureConnection(fd);
        const auto deadline = std::chrono::steady_clock::now() + kRequestDeadline;
        out.clear();
        char buffer[512];
        while (out.size() <= IpcProtocol::kMaxRequestBytes)
        {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0)
            {
                return false;
            }
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            if (poll(&pfd, 1, static_cast<int>(remaining.count())) <= 0)
            {
                return false;
            }
            const ssize_t n = read(fd, buffer, sizeof(buffer));
            if (n <= 0)
            {
                return false;
            }
            out.append(buffer, static_cast<std::size_t>(n));
            const std::size_t newline = out.find('\n');
            if (newline != std::string::npos)
            {
                out.resize(newline);
                return true;
            }
        }
        return false;
    }

    // How long --kill waits for the daemon to finish shutting down.
    constexpr std::chrono::seconds kStopTimeout{10};

    // True once `pid` no longer runs. A zombie counts as exited: it has run
    // its last instruction and only awaits reaping by its parent, which for a
    // detached daemon is init — and in some containers nothing reaps at all,
    // so kill(pid, 0), which succeeds on a zombie, would never report it gone.
    bool processHasExited(pid_t pid)
    {
        if (kill(pid, 0) != 0 && errno == ESRCH)
        {
            return true;
        }
#if defined(__linux__)
        std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
        std::string content;
        if (std::getline(stat, content))
        {
            // Format: "pid (comm) state ...". comm may contain spaces and
            // parentheses, so find the state after the last ')'.
            const std::size_t close = content.rfind(')');
            if (close != std::string::npos && close + 2 < content.size() && content[close + 2] == 'Z')
            {
                return true;
            }
        }
#endif
        return false;
    }

    // Removes the PID file only if it still names `pid`, so a file written
    // by a newer daemon in the meantime is left alone.
    void removePidFileIfStillNames(pid_t pid)
    {
        std::ifstream in(Service::pidFilePath());
        pid_t recorded = 0;
        if (in >> recorded && recorded == pid)
        {
            in.close();
            std::remove(Service::pidFilePath().c_str());
        }
    }

    // send() may write less than asked on a stream socket.
    bool sendAll(int fd, const std::string &data)
    {
        std::size_t sent = 0;
        while (sent < data.size())
        {
            const ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0)
            {
                return false;
            }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }
}

long Service::isAlreadyRunning()
{
    std::ifstream pid_file(Service::pidFilePath());
    if (!pid_file.is_open())
    {
        return 0; // no PID file at all — nothing running
    }

    pid_t pid;
    pid_file >> pid;
    pid_file.close();

    if (pid <= 0)
    {
        return 0; // empty or malformed PID file
    }

    // kill(pid, 0) sends no actual signal — it just checks whether a process
    // with this PID exists and we're allowed to signal it. See this
    // function's header comment (service.hpp) for the PID-reuse caveat.
    if (kill(pid, 0) == 0)
    {
        return static_cast<long>(pid);
    }

    return 0; // stale PID file — process no longer exists
}

namespace
{
    // Environment marker set on the child immediately before it re-executes
    // itself (see daemonize()). Its presence means "you are already detached —
    // do not fork/setsid/redirect again, just run."
    constexpr const char *kDaemonizedEnvVar = "CLIPBOARD_MANAGER_DAEMONIZED";

    // Absolute path to this running executable, used for the re-exec.
    // argv[0] is deliberately NOT used: it is whatever the caller typed, so it
    // can be a bare name found via PATH ("clipboard-manager") or a relative
    // path that no longer resolves after chdir("/") below.
    std::string selfExecutablePath()
    {
#if defined(__APPLE__)
        uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size); // first call: ask for the size
        std::string buffer(size, '\0');
        if (_NSGetExecutablePath(buffer.data(), &size) != 0)
        {
            return {};
        }
        buffer.resize(std::strlen(buffer.c_str()));
        return buffer;
#else
        // Linux: the kernel exposes the running binary here.
        std::error_code ec;
        fs::path resolved = fs::read_symlink("/proc/self/exe", ec);
        return ec ? std::string{} : resolved.string();
#endif
    }
}

bool Service::isReExecutedDaemon()
{
    return std::getenv(kDaemonizedEnvVar) != nullptr;
}

int Service::daemonize(char *argv[])
{
    openlog("clipboard_manager_daemon", LOG_PID, LOG_DAEMON);

    // 1. First fork
    pid_t pid = fork();
    if (pid < 0)
        return EXIT_FAILURE;
    if (pid > 0)
    {
        // --- Write the Child PID to file ---
        std::ofstream pid_file(Service::pidFilePath());
        if (pid_file.is_open())
        {
            pid_file << pid; // Safely grabs the current execution PID
            pid_file.close();
        }
        else
        {
            syslog(LOG_ERR, "Failed to write PID file.");
            return EXIT_FAILURE;
        }
        _exit(0); // Exit the parent process
    }

    // 2. Create new session
    if (setsid() < 0)
        return EXIT_FAILURE;

    // 3. Set file-creation mask and working directory.
    //
    // umask(077) clears the group/other permission bits on every file the
    // daemon creates (history file, PID file, socket), making them owner-only
    // (0600 / 0700). The history can contain passwords, and nothing here needs
    // to be group- or world-accessible.
    umask(077);
    if (chdir("/") < 0)
        return EXIT_FAILURE;

    // 4. Redirect the standard streams to /dev/null.
    int dev_null = open("/dev/null", O_RDWR);
    if (dev_null == -1)
    {
        syslog(LOG_ERR, "Failed to open /dev/null");
        return EXIT_FAILURE;
    }

    // Redirect standard streams to /dev/null safely
    dup2(dev_null, STDIN_FILENO);  // 0
    dup2(dev_null, STDOUT_FILENO); // 1
    dup2(dev_null, STDERR_FILENO); // 2

    // Now it's safe to close our original fd reference
    if (dev_null > 2)
    {
        close(dev_null);
    }

    syslog(LOG_INFO, "Daemon detached and securely bound to /dev/null.");

    // 5. Re-execute ourselves.
    //
    // Required, not cosmetic. A process that fork()s and keeps running without
    // exec() may only call async-signal-safe functions: only the forking
    // thread survives, so locks held by other threads stay locked forever and
    // library state is left inconsistent. Apple's libdispatch — which XPC, and
    // therefore all of AppKit, is built on — is explicitly not fork-safe, so
    // the first AppKit operation needing an XPC service fails and retries
    // without bound.
    //
    // exec() replaces the process image with a freshly initialised one, so
    // libdispatch and XPC start clean. Everything daemonization just set up
    // survives exec by design: the PID (so the PID file written by the parent
    // stays correct), the session from setsid(), the umask, the working
    // directory, and the /dev/null redirections on fds 0/1/2.
    const std::string self = selfExecutablePath();
    if (self.empty())
    {
        syslog(LOG_ERR, "Could not determine own executable path for re-exec.");
        closelog();
        return EXIT_FAILURE;
    }

    if (setenv(kDaemonizedEnvVar, "1", 1) != 0)
    {
        syslog(LOG_ERR, "Failed to set daemon marker before re-exec.");
        closelog();
        return EXIT_FAILURE;
    }

    execv(self.c_str(), argv);

    // execv only returns on failure.
    syslog(LOG_ERR, "Failed to re-exec daemon: %s", std::strerror(errno));
    closelog();
    return EXIT_FAILURE;
}

int Service::stop()
{
    std::ifstream pid_file(Service::pidFilePath());
    if (!pid_file.is_open())
    {
        std::cerr << "Error: Daemon does not appear to be running (No PID file found).\n";
        return EXIT_FAILURE;
    }

    pid_t pid = 0;
    pid_file >> pid;
    pid_file.close();
    if (pid <= 0)
    {
        std::cerr << "Error: the PID file is unreadable; removing it.\n";
        std::remove(Service::pidFilePath().c_str());
        return EXIT_FAILURE;
    }

    if (kill(pid, SIGTERM) != 0)
    {
        std::cerr << "The daemon (PID " << pid << ") is not running; removing its stale PID file.\n";
        removePidFileIfStillNames(pid);
        return EXIT_FAILURE;
    }

    std::cout << "Stopping the daemon (PID " << pid << ")..." << std::flush;

    // Wait for the process to be gone before reporting success. Shutdown
    // takes about a second and a half: the request server notices the stop
    // only on its next one-second poll, and the history is saved last. Until
    // the process has exited, the PID file stays, so `clipboard-manager -d`
    // refuses to start a second daemon alongside the one still shutting
    // down. Removing it early (as this used to) let `--kill && -d` start a
    // new daemon that read the history before the old one had saved it, and
    // whose socket the old one then deleted on its way out.
    const auto deadline = std::chrono::steady_clock::now() + kStopTimeout;
    while (!processHasExited(pid))
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            std::cout << "\n";
            std::cerr << "The daemon (PID " << pid << ") has not exited after "
                      << kStopTimeout.count() << " seconds.\n"
                      << "Its PID file is left in place, so a new daemon will not start alongside it.\n"
                      << "If it is stuck, force it with:  kill -9 " << pid
                      << "   (anything copied since it started will not be saved)\n";
            return EXIT_FAILURE;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // The daemon removes its own socket on the way out, and a new daemon
    // clears any stale one at startup, so the socket is not touched here:
    // deleting it from outside is exactly what could hit a newer daemon's.
    removePidFileIfStillNames(pid);
    std::cout << " stopped.\n";
    return EXIT_SUCCESS;
}

void Service::runRequestServer(ClipboardManager &manager)
{
    // 1. Clean up any stale socket files from a previous crashed run.
    // In production, failing to do this causes the bind() call to fail.
    if (fs::exists(Service::socketPath()))
    {
        fs::remove(Service::socketPath());
    }

    // 2. Create the socket file descriptor
    // AF_UNIX = Unix Domain, SOCK_STREAM = Connection-oriented byte stream (TCP-like)
    int server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd == -1)
    {
        std::perror("Failed to create socket");
        return;
    }

    // 3. Set up the address structure
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;

    // Ensure the path fits within the operating system limits (usually 108 bytes)
    if (Service::socketPath().length() >= sizeof(addr.sun_path))
    {
        std::cerr << "Socket path is too long.\n";
        close(server_fd);
        return;
    }
    std::strncpy(addr.sun_path, Service::socketPath().data(), sizeof(addr.sun_path) - 1);

    // 4. Bind the socket to the filesystem path
    if (bind(server_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == -1)
    {
        std::perror("Failed to bind socket");
        close(server_fd);
        return;
    }

    // 4b. Restrict the socket to the owner. On Linux, connecting to a Unix
    // domain socket requires write permission on the socket file, so 0600
    // prevents other local users from connecting and dumping the clipboard
    // history. (On macOS socket-file permissions are not enforced for connect,
    // but setting them is harmless and documents intent; the data dir is also
    // already 0700, which blocks traversal there.) Best-effort: a failure here
    // should not take the daemon down, but do log it.
    if (chmod(Service::socketPath().c_str(), S_IRUSR | S_IWUSR) == -1)
    {
        std::perror("Warning: failed to chmod socket to 0600");
    }

    // 5. Start listening for incoming client connections
    if (listen(server_fd, 10) == -1)
    {
        std::perror("Failed to listen on socket");
        close(server_fd);
        return;
    }

    // 6. Accept loop
    //
    // We must NOT block indefinitely in accept(), otherwise this thread can
    // never notice that the daemon is shutting down (isRunning() == false) and
    // the join() in runAsDaemon() would hang forever. Note that SO_RCVTIMEO
    // does NOT make accept() time out on macOS/BSD — it only affects recv() on
    // connected sockets. The portable solution is poll(): wait up to 1 second
    // for an incoming connection, then loop back and re-check isRunning().
    while (manager.isRunning())
    {
        struct pollfd pfd{};
        pfd.fd = server_fd;
        pfd.events = POLLIN;

        int ready = poll(&pfd, 1, 1000); // 1000 ms timeout
        if (ready <= 0)
        {
            // 0  → timed out (no connection): loop back and re-check isRunning()
            // -1 → error (e.g., EINTR from a signal): also just retry
            continue;
        }

        int client_fd = accept(server_fd, nullptr, nullptr);
        if (client_fd == -1)
        {
            continue;
        }

        std::string request;
        if (readRequestLine(client_fd, request))
        {
            const std::string reply =
                IpcProtocol::handle(manager, request, getHistoryFilePath());
            sendAll(client_fd, reply);
        }

        close(client_fd); // RAII wraps this in full systems
    }

    // Clean up
    close(server_fd);
    fs::remove(Service::socketPath());
}

bool Service::sendRequest(const std::string &request, std::string &reply)
{
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock == -1)
    {
        return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, Service::socketPath().data(), sizeof(addr.sun_path) - 1);

    if (connect(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == -1)
    {
        close(sock);
        return false;
    }

    configureConnection(sock);
    if (!sendAll(sock, request + "\n"))
    {
        close(sock);
        return false;
    }

    reply.clear();
    char buffer[4096];
    ssize_t bytes_received;
    while ((bytes_received = recv(sock, buffer, sizeof(buffer), 0)) > 0)
    {
        reply.append(buffer, static_cast<std::size_t>(bytes_received));
    }

    close(sock);
    // A timeout or reset mid-reply leaves a truncated answer; report failure
    // rather than act on half a snapshot.
    return bytes_received == 0;
}

#endif // !defined(_WIN32)