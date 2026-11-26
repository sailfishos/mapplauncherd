#include "identitychannel.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <stdexcept>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

// Sailfish's older aarch64 SDK headers predate the arm64 pidfd_open ABI.
#if !defined(SYS_pidfd_open) && defined(__aarch64__)
#define SYS_pidfd_open 434
#endif

namespace {
int identityFd = -1;

bool trustedFile(const struct stat &info)
{
    return info.st_uid == 0 && !(info.st_mode & (S_IWGRP | S_IWOTH));
}

int openTrustedBinary(const std::string &path)
{
    if (path.empty() || path[0] != '/')
        return -1;

    struct stat info;
    if (lstat("/", &info) < 0 || !trustedFile(info))
        return -1;

    // Check every directory before using the pathname. The loader must open
    // the original name for $ORIGIN, so only report paths that the session
    // user cannot redirect or rewrite.
    std::string::size_type start = 1;
    for (;;) {
        const auto end = path.find('/', start);
        const auto component = path.substr(start, end - start);
        if (component.empty() || component == "." || component == "..")
            return -1;
        if (end == std::string::npos)
            break;
        if (lstat(path.substr(0, end).c_str(), &info) < 0
                || !S_ISDIR(info.st_mode) || !trustedFile(info))
            return -1;
        start = end + 1;
    }

    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (fstat(fd, &info) < 0 || !S_ISREG(info.st_mode) || !trustedFile(info)) {
        close(fd);
        return -1;
    }
    return fd;
}

bool sameFile(int fd, const std::string &path)
{
    struct stat opened, named;
    return fstat(fd, &opened) == 0 && lstat(path.c_str(), &named) == 0
            && trustedFile(named) && opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
}

int openPidFd(std::string *error)
{
#ifdef SYS_pidfd_open
    int fd = static_cast<int>(syscall(SYS_pidfd_open, getpid(), 0));
    if (fd < 0) {
        if (error)
            *error = std::string("pidfd_open failed: ") + strerror(errno);
        return -1;
    }
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        if (error)
            *error = std::string("setting pidfd close-on-exec failed: ") + strerror(errno);
        close(fd);
        return -1;
    }
    return fd;
#else
    if (error)
        *error = "pidfd_open is not supported by this kernel headers";
    return -1;
#endif
}

bool sendRecord(int fd, const std::string &path, int binaryFd, int pidFd, int replyFd, std::string *error)
{
    struct iovec iov = { const_cast<char *>(path.data()), path.size() };
    char control[CMSG_SPACE(3 * sizeof(int))];
    memset(control, 0, sizeof control);
    struct msghdr msg;
    memset(&msg, 0, sizeof msg);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;

    struct cmsghdr *rights = CMSG_FIRSTHDR(&msg);
    rights->cmsg_level = SOL_SOCKET;
    rights->cmsg_type = SCM_RIGHTS;
    rights->cmsg_len = CMSG_LEN(3 * sizeof(int));
    int fds[3] = { binaryFd, pidFd, replyFd };
    memcpy(CMSG_DATA(rights), fds, sizeof fds);

    if (sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) != static_cast<ssize_t>(path.size())) {
        if (error)
            *error = std::string("identity record send failed: ") + strerror(errno);
        return false;
    }
    return true;
}
}

namespace IdentityChannel {

void captureFromStdin()
{
    // Standard input survives the normal session and Sailjail launch paths.
    // Move the reporting socket away from application I/O before any fork.
    int type = 0;
    socklen_t length = sizeof type;
    struct sockaddr_un address = {};
    socklen_t addressLength = sizeof address;
    struct ucred peer;
    socklen_t peerLength = sizeof peer;
    if (getsockopt(STDIN_FILENO, SOL_SOCKET, SO_TYPE, &type, &length) < 0
            || type != SOCK_SEQPACKET
            || getpeername(STDIN_FILENO, reinterpret_cast<struct sockaddr *>(&address), &addressLength) < 0
            || address.sun_family != AF_UNIX
            || strncmp(address.sun_path, "/run/mapplauncherd-identity/report", sizeof address.sun_path)
            || getsockopt(STDIN_FILENO, SOL_SOCKET, SO_PEERCRED, &peer, &peerLength) < 0
            || peer.uid != 0)
        return;

    identityFd = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    const int nullFd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (identityFd < 0 || nullFd < 0 || dup2(nullFd, STDIN_FILENO) < 0)
        throw std::runtime_error("Cannot isolate booster identity socket");
    close(nullFd);
    if (prctl(PR_SET_DUMPABLE, 0) < 0)
        throw std::runtime_error("Cannot protect booster identity socket");
}

static void discard()
{
    if (identityFd != -1) {
        close(identityFd);
        identityFd = -1;
    }
}

bool publish(const std::string &path, std::string *error)
{
    if (identityFd == -1)
        return true;

    int binaryFd = openTrustedBinary(path);
    if (binaryFd < 0) {
        discard();
        return true;
    }

    const int pidFd = openPidFd(error);
    if (pidFd < 0) {
        discard();
        close(binaryFd);
        return false;
    }
    int reply[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, reply) < 0) {
        if (error) *error = std::string("creating identity reply socket failed: ") + strerror(errno);
        close(pidFd);
        discard();
        close(binaryFd);
        return false;
    }

    bool sent = sendRecord(identityFd, path, binaryFd, pidFd, reply[1], error);
    close(pidFd);
    close(reply[1]);
    discard();
    if (!sent) {
        close(binaryFd);
        close(reply[0]);
        return false;
    }

    struct pollfd pfd = { reply[0], POLLIN, 0 };
    int rc;
    do { rc = poll(&pfd, 1, 500); } while (rc < 0 && errno == EINTR);
    char ack = 0;
    bool acknowledged = rc == 1 && (pfd.revents & POLLIN)
            && recv(reply[0], &ack, sizeof ack, MSG_DONTWAIT) == 1 && ack == 'K';
    close(reply[0]);
    const bool unchanged = acknowledged && sameFile(binaryFd, path);
    close(binaryFd);
    if (!unchanged && error) {
        *error = acknowledged ? "application changed before loading"
                              : "identity supervisor did not acknowledge the record";
    }
    return unchanged;
}

}
