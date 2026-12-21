#include "shared_library.hpp"
#include "worker_request.hpp"
#include "worker_runtime.hpp"

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/prctl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

#include <cerrno>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

extern char** environ;

namespace epub_catalog {
namespace {
const char* const service = "org.kindle.epub.scanner";
const char* const kControlSocketPath = "/var/run/kindle-epub/reader.sock";
const char* const kBackgroundJobs[] = {"stored", "kfxreader", "kfxview"};
constexpr int kReadyAttempts = 100;
constexpr useconds_t kReadyIntervalUs = 100000;
constexpr int kDaemonTimeoutMs = 10000;
volatile sig_atomic_t stopped = 0;
volatile sig_atomic_t helperStopped = 0;
int signalPipe[2] = {-1, -1};
std::mutex callbackMutex;

void stop(int /*signal*/) {
    const int saved = errno;
    stopped = 1;
    const char byte = 0;
    if (signalPipe[1] >= 0) {
        (void)write(signalPipe[1], &byte, 1);
    }
    errno = saved;
}

int ready(void* /*handle*/, const char* /*property*/, void* value, void* /*context*/) {
    if (value == nullptr) {
        return 1;
    }
    *static_cast<int*>(value) = 1;
    return 0;
}

bool runInitctl(const char* action, const char* job) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_RDWR, 0);
    char* arguments[] = {const_cast<char*>("initctl"),
                         const_cast<char*>(action),
                         const_cast<char*>(job),
                         nullptr};
    pid_t child = 0;
    const int spawnResult =
        posix_spawn(&child, "/sbin/initctl", &actions, nullptr, arguments, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (spawnResult != 0) {
        syslog(LOG_ERR, "initctl %s %s: spawn failed: %s", action, job, std::strerror(spawnResult));
        return false;
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            syslog(LOG_ERR, "initctl %s %s: wait failed: %s", action, job, std::strerror(errno));
            return false;
        }
    }
    const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
        syslog(LOG_WARNING, "initctl %s %s failed: status=%d", action, job, status);
    }
    return ok;
}

struct BackgroundState {
    bool suspended = false;
    std::time_t suspendedAt = 0;
    bool readerSeen = false;
    pid_t monitorPid = -1;
    int monitorFd = -1;
    std::string eventBuffer;
};

void startBackgroundServices(BackgroundState& state);

void stopEventMonitor(BackgroundState& state) {
    if (state.monitorFd >= 0) {
        close(state.monitorFd);
        state.monitorFd = -1;
    }
    if (state.monitorPid > 0) {
        kill(-state.monitorPid, SIGTERM);
        kill(state.monitorPid, SIGTERM);
        int status = 0;
        while (waitpid(state.monitorPid, &status, 0) < 0 && errno == EINTR) {
        }
        state.monitorPid = -1;
    }
    state.eventBuffer.clear();
    state.readerSeen = false;
}

void startEventMonitor(BackgroundState& state) {
    int descriptors[2] = {-1, -1};
    if (pipe(descriptors) != 0) {
        return;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, descriptors[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, descriptors[0]);
    posix_spawn_file_actions_addclose(&actions, descriptors[1]);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    sigset_t signals;
    sigemptyset(&signals);
    posix_spawnattr_setsigmask(&attributes, &signals);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK);
    posix_spawnattr_setpgroup(&attributes, 0);
    char* arguments[] = {
        const_cast<char*>("sh"),
        const_cast<char*>("-c"),
        const_cast<char*>(
            "while :; do /usr/bin/lipc-wait-event com.lab126.appmgrd appStateChange; done"),
        nullptr};
    pid_t child = 0;
    const int spawnResult =
        posix_spawn(&child, "/bin/sh", &actions, &attributes, arguments, environ);
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&actions);
    close(descriptors[1]);
    if (spawnResult != 0) {
        close(descriptors[0]);
        return;
    }
    const int flags = fcntl(descriptors[0], F_GETFL, 0);
    if (flags >= 0) {
        fcntl(descriptors[0], F_SETFL, flags | O_NONBLOCK);
    }
    state.monitorPid = child;
    state.monitorFd = descriptors[0];
    state.eventBuffer.clear();
    state.readerSeen = false;
}

bool handleEventLine(BackgroundState& state, const std::string& line) {
    if (!state.suspended) {
        return false;
    }
    const bool isReader = line.find("com.lab126.booklet.reader") != std::string::npos;
    if (isReader) {
        if (line.find("\"go\"") != std::string::npos ||
            line.find("\"start\"") != std::string::npos) {
            state.readerSeen = true;
            return false;
        }
        if (line.find("\"pause\"") != std::string::npos ||
            line.find("\"stop\"") != std::string::npos ||
            line.find("\"unload\"") != std::string::npos) {
            syslog(LOG_INFO, "reader paused/stopped; restoring background services");
            startBackgroundServices(state);
            return true;
        }
        return false;
    }
    if (state.readerSeen && line.find("\"go\"") != std::string::npos) {
        syslog(LOG_INFO, "reader left foreground; restoring background services");
        startBackgroundServices(state);
        return true;
    }
    return false;
}

void drainMonitorEvents(BackgroundState& state) {
    if (state.monitorFd < 0) {
        return;
    }
    char buffer[256];
    ssize_t count = 0;
    while ((count = read(state.monitorFd, buffer, sizeof(buffer))) > 0) {
        state.eventBuffer.append(buffer, static_cast<std::size_t>(count));
    }
    if (count == 0) {
        close(state.monitorFd);
        state.monitorFd = -1;
    }
    while (state.monitorFd >= 0) {
        const std::size_t newline = state.eventBuffer.find('\n');
        if (newline == std::string::npos) {
            break;
        }
        const std::string line = state.eventBuffer.substr(0, newline);
        state.eventBuffer.erase(0, newline + 1);
        if (handleEventLine(state, line)) {
            break;
        }
    }
}

void stopBackgroundServices(BackgroundState& state) {
    if (state.suspended) {
        return;
    }
    syslog(LOG_INFO, "suspending Kindle Store and KFX services for EPUB reading");
    for (const char* job : kBackgroundJobs) {
        runInitctl("stop", job);
    }
    state.suspended = true;
    state.suspendedAt = std::time(nullptr);
    startEventMonitor(state);
    // ReaderBooklet asks for its BookManager after appmgrd emits the reader
    // go event, so the monitor cannot observe that event. The suspended state
    // itself proves the reader is active until a pause/stop/other-app event.
    state.readerSeen = true;
}

void startBackgroundServices(BackgroundState& state) {
    if (!state.suspended) {
        return;
    }
    stopEventMonitor(state);
    syslog(LOG_INFO, "restoring Kindle Store and KFX services after EPUB reading");
    for (const char* job : kBackgroundJobs) {
        runInitctl("start", job);
    }
    state.suspended = false;
}

int openControlSocket() {
    const int descriptor = socket(AF_UNIX, SOCK_STREAM, 0);
    if (descriptor < 0) {
        syslog(LOG_ERR, "reader control socket: %s", std::strerror(errno));
        return -1;
    }
    const int descriptorFlags = fcntl(descriptor, F_GETFD, 0);
    if (descriptorFlags >= 0) {
        fcntl(descriptor, F_SETFD, descriptorFlags | FD_CLOEXEC);
    }
    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, kControlSocketPath, sizeof(address.sun_path) - 1);
    unlink(kControlSocketPath);
    if (bind(descriptor, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address)) !=
            0 ||
        chmod(kControlSocketPath, 0666) != 0 || listen(descriptor, 4) != 0) {
        syslog(LOG_ERR, "reader control socket setup: %s", std::strerror(errno));
        unlink(kControlSocketPath);
        close(descriptor);
        return -1;
    }
    const int statusFlags = fcntl(descriptor, F_GETFL, 0);
    if (statusFlags >= 0) {
        fcntl(descriptor, F_SETFL, statusFlags | O_NONBLOCK);
    }
    return descriptor;
}

void handleControlClient(int client, BackgroundState& state) {
    struct timeval timeout = {};
    timeout.tv_sec = 2;
    timeout.tv_usec = 0;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    char buffer[32] = {};
    const ssize_t count = recv(client, buffer, sizeof(buffer) - 1, 0);
    if (count > 0) {
        std::string command(buffer, static_cast<std::size_t>(count));
        while (!command.empty() &&
               (command.back() == '\n' || command.back() == '\r' || command.back() == ' ')) {
            command.pop_back();
        }
        if (command == "suspend") {
            stopBackgroundServices(state);
            (void)send(client, "ok\n", 3, 0);
        } else if (command == "resume") {
            startBackgroundServices(state);
            (void)send(client, "ok\n", 3, 0);
        } else {
            (void)send(client, "err\n", 4, 0);
        }
    }
    close(client);
}

void helperStop(int /*signal*/) {
    helperStopped = 1;
}

int runBackgroundControl() {
    struct sigaction action = {};
    action.sa_handler = helperStop;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGINT, &action, nullptr);
    struct sigaction ignore = {};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, nullptr);
    const int controlSocket = openControlSocket();
    syslog(LOG_INFO, "background helper socket fd=%d", controlSocket);
    BackgroundState background;
    struct pollfd waiters[2] = {{controlSocket, POLLIN, 0}, {-1, POLLIN, 0}};
    while (helperStopped == 0) {
        waiters[0].fd = controlSocket;
        waiters[1].fd = background.monitorFd;
        waiters[0].revents = 0;
        waiters[1].revents = 0;
        const int polled = poll(waiters, 2, 1000);
        if (polled < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (controlSocket >= 0 && (waiters[0].revents & POLLIN) != 0) {
            for (;;) {
                const int client = accept(controlSocket, nullptr, nullptr);
                if (client < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }
                handleControlClient(client, background);
            }
        }
        if (background.monitorFd >= 0 &&
            (waiters[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            drainMonitorEvents(background);
        }
    }
    syslog(LOG_INFO, "background helper exiting");
    if (background.suspended) {
        startBackgroundServices(background);
    }
    if (controlSocket >= 0) {
        close(controlSocket);
        unlink(kControlSocketPath);
    }
    return 0;
}

int change(void* /*handle*/, const char* property, void* value, void* /*context*/) {
    try {
        const std::lock_guard<std::mutex> lock(callbackMutex);
        if (property == nullptr || value == nullptr) {
            throw std::runtime_error("Scanner event is missing its operation or payload");
        }
        // Stock libEBridge sends glob:uuid:path. Split only twice: colons
        // are legal in the filename. New files have an empty UUID.
        const std::string message(static_cast<const char*>(value));
        const std::size_t first = message.find(':');
        const std::size_t second =
            first == std::string::npos ? first : message.find(':', first + 1);
        if (second == std::string::npos) {
            throw std::runtime_error("Malformed scanner event");
        }
        const std::string glob = message.substr(0, first);
        const std::string uuid = message.substr(first + 1, second - first - 1);
        const std::string path = message.substr(second + 1);
        if (glob != "*.epub" && glob != "*.EPUB") {
            throw std::runtime_error("Unexpected scanner glob");
        }
        const char* existing = uuid.empty() ? nullptr : uuid.c_str();
        if (std::strcmp(property, "delete") == 0) {
            deleteFile(DeleteRequest(path.c_str(), existing));
        } else if (std::strcmp(property, "add") == 0 || std::strcmp(property, "update") == 0) {
            importFile(ImportRequest(path.c_str(), existing, PathScope::Documents));
        } else {
            throw std::runtime_error("Unknown scanner operation");
        }
        syslog(LOG_INFO, "%s %s", property, path.c_str());
        return 0;
    } catch (const std::exception& error) {
        syslog(LOG_ERR, "%s: %s", property != nullptr ? property : "(null)", error.what());
        // Error 8 makes the bridge try delete+add; use a general failure so
        // malformed books never delete an existing entry or reading progress.
    } catch (...) {
        syslog(LOG_ERR, "Scanner callback failed unexpectedly");
    }
    return 1;
}

int run(int readyFd) {
    using Open = void* (*)(const char*, int*);
    using Close = void (*)(void*);
    using Callback = int (*)(void*, const char*, void*, void*);
    using Register = int (*)(void*, const char*, Callback, Callback, void*);
    int result = 1;
    openlog("kindle-epub-scanner", LOG_PID, LOG_USER);
    const pid_t helper = fork();
    if (helper == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() == 1) {
            _exit(0);
        }
        if (readyFd >= 0) {
            ::close(readyFd);
        }
        _exit(runBackgroundControl());
    }
    if (helper < 0) {
        syslog(LOG_WARNING, "background helper fork failed: %s", std::strerror(errno));
    } else {
        syslog(LOG_INFO, "background helper spawned pid=%ld", static_cast<long>(helper));
    }
    try {
        if (pipe2(signalPipe, O_CLOEXEC | O_NONBLOCK) != 0) {
            throw std::runtime_error("Cannot create EPUB scanner signal pipe");
        }
        stopped = 0;
        const kindle_epub::SharedLibrary library("liblipc.so.1");
        const Close closeLipc = library.resolve<Close>("LipcClose");
        int error = 0;
        std::unique_ptr<void, Close> lipc(library.resolve<Open>("LipcOpenEx")(service, &error),
                                          closeLipc);
        if (!lipc || error != 0) {
            throw std::runtime_error("Cannot claim EPUB scanner LIPC service");
        }
        const Register registerProperty = library.resolve<Register>("LipcRegisterStringProperty");
        const char* properties[] = {"add", "update", "delete"};
        for (const char* property : properties) {
            if (registerProperty(lipc.get(), property, nullptr, change, nullptr) != 0) {
                throw std::runtime_error("Cannot register EPUB scanner property");
            }
        }
        if (library.resolve<Register>("LipcRegisterIntProperty")(
                lipc.get(), "ready", ready, nullptr, nullptr) != 0) {
            throw std::runtime_error("Cannot register EPUB scanner readiness");
        }
        struct sigaction action = {};
        action.sa_handler = stop;
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, nullptr);
        sigaction(SIGINT, &action, nullptr);
        if (readyFd >= 0) {
            const char ready = 0;
            if (write(readyFd, &ready, 1) != 1) {
                throw std::runtime_error("Daemon parent disconnected");
            }
            ::close(readyFd);
            readyFd = -1;
        }
        syslog(LOG_INFO, "ready: %s", service);
        struct pollfd signalWaiter = {signalPipe[0], POLLIN, 0};
        while (stopped == 0) {
            if (poll(&signalWaiter, 1, -1) < 0 && errno != EINTR) {
                throw std::runtime_error("EPUB scanner signal wait failed");
            }
        }
        result = 0;
    } catch (const std::exception& error) {
        syslog(LOG_ERR, "%s", error.what());
        std::fprintf(stderr, "kindle-epub-scanner: %s\n", error.what());
    }
    if (readyFd >= 0) {
        ::close(readyFd);
    }
    for (int& descriptor : signalPipe) {
        if (descriptor >= 0) {
            ::close(descriptor);
        }
        descriptor = -1;
    }
    closelog();
    return result;
}
} // namespace

namespace {
bool waitUntilReady() {
    using Open = void* (*)();
    using Close = void (*)(void*);
    using Get = int (*)(void*, const char*, const char*, int*);
    try {
        const kindle_epub::SharedLibrary library("liblipc.so.1");
        const Close closeLipc = library.resolve<Close>("LipcClose");
        std::unique_ptr<void, Close> lipc(library.resolve<Open>("LipcOpenNoName")(), closeLipc);
        if (!lipc) {
            throw std::runtime_error("Cannot probe EPUB scanner readiness");
        }
        const Get get = library.resolve<Get>("LipcGetIntProperty");
        for (int attempt = 0; attempt < kReadyAttempts; ++attempt) {
            int value = 0;
            if (get(lipc.get(), service, "ready", &value) == 0 && value == 1) {
                return true;
            }
            usleep(kReadyIntervalUs);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "kindle-epub-scanner: %s\n", error.what());
    }
    return false;
}

[[noreturn]] void runDaemon(int readyFd) {
    if (setsid() < 0) {
        _exit(1);
    }
    const int null = open("/dev/null", O_RDWR);
    if (null < 0) {
        _exit(1);
    }
    for (int descriptor = 0; descriptor < 3; ++descriptor) {
        dup2(null, descriptor);
    }
    if (null > 2) {
        close(null);
    }
    _exit(run(readyFd));
}

} // namespace

int serve(bool daemonize) {
    const int lock = open("/var/run/kindle-epub/scanner.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock < 0) {
        std::perror("EPUB scanner lock");
        return 1;
    }
    if (flock(lock, LOCK_EX | LOCK_NB) != 0) {
        const int error = errno;
        close(lock);
        if (error == EWOULDBLOCK) {
            return waitUntilReady() ? 0 : 1;
        }
        std::fprintf(stderr, "EPUB scanner lock: %s\n", std::strerror(error));
        return 1;
    }
    if (!daemonize) {
        const int result = run(-1);
        close(lock);
        return result;
    }
    int ready[2];
    if (pipe(ready) != 0) {
        close(lock);
        return 1;
    }
    const pid_t child = fork();
    if (child < 0) {
        close(lock);
        close(ready[0]);
        close(ready[1]);
        return 1;
    }
    if (child == 0) {
        close(ready[0]);
        runDaemon(ready[1]);
    }
    close(ready[1]);
    close(lock);
    struct pollfd waiter = {ready[0], POLLIN, 0};
    int status;
    do {
        status = poll(&waiter, 1, kDaemonTimeoutMs);
    } while (status < 0 && errno == EINTR);
    char result = 1;
    const bool success = status > 0 && read(ready[0], &result, 1) == 1 && result == 0;
    close(ready[0]);
    if (!success) {
        kill(child, SIGTERM);
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
        }
        std::fprintf(stderr, "EPUB scanner failed to become ready; see syslog\n");
    }
    return success ? 0 : 1;
}
} // namespace epub_catalog
