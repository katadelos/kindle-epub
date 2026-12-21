#include "mobi8/background.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <syslog.h>
#include <unistd.h>

namespace kindle_epub {
namespace {

const char kControlSocketPath[] = "/var/run/kindle-epub/reader.sock";
pthread_mutex_t stateMutex = PTHREAD_MUTEX_INITIALIZER;

bool isFrameworkCvm() {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%ld/comm", static_cast<long>(getpid()));
    const int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) {
        return false;
    }
    char name[32] = {};
    const ssize_t length = read(descriptor, name, sizeof(name) - 1);
    close(descriptor);
    if (length <= 0) {
        return false;
    }
    ssize_t end = length;
    while (end > 0 && (name[end - 1] == '\n' || name[end - 1] == '\r')) {
        --end;
    }
    name[end] = 0;
    return std::strcmp(name, "cvm") == 0;
}

bool sendControlCommand(const char* command, bool waitForReply) {
    const int descriptor = socket(AF_UNIX, SOCK_STREAM, 0);
    if (descriptor < 0) {
        return false;
    }
    struct timeval timeout = {};
    timeout.tv_sec = 5;
    timeout.tv_usec = 0;
    setsockopt(descriptor, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(descriptor, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, kControlSocketPath, sizeof(address.sun_path) - 1);
    if (connect(descriptor, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address)) !=
        0) {
        syslog(LOG_INFO, "kindle-epub: background socket connect failed: %s", std::strerror(errno));
        close(descriptor);
        return false;
    }
    const std::size_t length = std::strlen(command);
    std::size_t written = 0;
    while (written < length) {
        const ssize_t count = send(descriptor, command + written, length - written, 0);
        if (count <= 0) {
            close(descriptor);
            return false;
        }
        written += static_cast<std::size_t>(count);
    }
    bool ok = true;
    if (waitForReply) {
        char reply[16];
        const ssize_t count = recv(descriptor, reply, sizeof(reply), 0);
        ok = count >= 2 && reply[0] == 'o' && reply[1] == 'k';
    }
    close(descriptor);
    return ok;
}

} // namespace

void suspendBackgroundForReading() {
    if (!isFrameworkCvm()) {
        return;
    }
    pthread_mutex_lock(&stateMutex);
    sendControlCommand("suspend\n", true);
    pthread_mutex_unlock(&stateMutex);
}

void resumeBackgroundAfterReading() {
    if (!isFrameworkCvm()) {
        return;
    }
    pthread_mutex_lock(&stateMutex);
    sendControlCommand("resume\n", false);
    pthread_mutex_unlock(&stateMutex);
}

} // namespace kindle_epub
