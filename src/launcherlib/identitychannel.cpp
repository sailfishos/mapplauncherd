#include "identitychannel.h"
#include "../common/identityfile.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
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
bool preloadConfig = false;

bool sameFile(int fd, const std::string &path)
{
    struct stat opened, named;
    return fstat(fd, &opened) == 0 && lstat(path.c_str(), &named) == 0
            && IdentityFile::trusted(named) && opened.st_dev == named.st_dev
            && opened.st_ino == named.st_ino;
}

int openPidFd()
{
#ifdef SYS_pidfd_open
    // pidfd_open always returns a close-on-exec descriptor.
    int fd = syscall(SYS_pidfd_open, getpid(), 0);
    if (fd >= 0)
        return fd;
    throw std::runtime_error(std::string("pidfd_open failed: ") + strerror(errno));
#else
    throw std::runtime_error("pidfd_open is not supported by these kernel headers");
#endif
}

void sendRecord(int fd, const std::string &path, int binaryFd, int pidFd, int replyFd)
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
        throw std::runtime_error(std::string("identity record send failed: ") + strerror(errno));
    }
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

void beginPreload()
{
    if (identityFd < 0)
        return;

    // Qt and GLib cache the config directory before the invoker connects.
    // Use the session account in the child's own filesystem namespace.
    // Keep HOME empty and the bootstrap's code and plugin paths unchanged.
    const uid_t uid = getuid();
    const passwd *account = getpwuid(uid);
    if (!uid || !account || account->pw_uid != uid || !account->pw_dir
            || account->pw_dir[0] != '/' || !account->pw_dir[1])
        throw std::runtime_error("Cannot determine booster account home");
    const std::string config = std::string(account->pw_dir) + "/.config";
    if (setenv("XDG_CONFIG_HOME", config.c_str(), 1) < 0)
        throw std::runtime_error("Cannot set booster configuration directory");
    preloadConfig = true;
}

void endPreload()
{
    if (preloadConfig) {
        unsetenv("XDG_CONFIG_HOME");
        preloadConfig = false;
    }
}

void publish(const std::string &path)
{
    if (identityFd < 0)
        return;

    using IdentityFile::Fd;
    Fd channel(identityFd);
    identityFd = -1;
    Fd binary(IdentityFile::openTrusted(path));
    if (binary.get() < 0)
        return;

    Fd pid(openPidFd());
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair) < 0)
        throw std::runtime_error(std::string("creating identity reply socket failed: ") + strerror(errno));
    Fd reply(pair[0]);
    {
        Fd remote(pair[1]);
        sendRecord(channel.get(), path, binary.get(), pid.get(), remote.get());
    }

    struct pollfd pfd = { reply.get(), POLLIN, 0 };
    int rc;
    do { rc = poll(&pfd, 1, 500); } while (rc < 0 && errno == EINTR);
    char ack = 0;
    bool acknowledged = rc == 1 && (pfd.revents & POLLIN)
            && recv(reply.get(), &ack, sizeof ack, MSG_DONTWAIT) == 1 && ack == 'K';
    if (!acknowledged)
        throw std::runtime_error("identity supervisor did not acknowledge the record");
    if (!sameFile(binary.get(), path))
        throw std::runtime_error("application changed before loading");
}

}
