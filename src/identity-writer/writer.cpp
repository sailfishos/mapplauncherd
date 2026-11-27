// SPDX-License-Identifier: LGPL-2.1-or-later
#include "../common/identityfile.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <fstream>
#include <grp.h>
#include <list>
#include <memory>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace {

void require(bool ok, const char *reason)
{
    if (!ok)
        throw std::runtime_error(reason);
}

using IdentityFile::Fd;

std::string proc(pid_t pid, const char *file)
{
    return "/proc/" + std::to_string(pid) + "/" + file;
}

struct Process {
    pid_t parent;
    unsigned long long birth;
};

Process process(pid_t pid)
{
    std::ifstream input(proc(pid, "stat"));
    std::string data((std::istreambuf_iterator<char>(input)), {});
    auto end = data.rfind(") ");
    require(end != std::string::npos, "missing process");
    std::istringstream fields(data.substr(end + 2));
    Process result;
    char state;
    fields >> state >> result.parent;
    std::string ignored;
    for (int field = 5; field < 22; ++field)
        fields >> ignored;
    require(bool(fields >> result.birth), "invalid process stat");
    return result;
}

uid_t realUid(pid_t pid)
{
    std::ifstream input(proc(pid, "status"));
    std::string line;
    while (std::getline(input, line)) {
        uid_t uid;
        if (sscanf(line.c_str(), "Uid: %u", &uid) == 1)
            return uid;
    }
    throw std::runtime_error("missing process uid");
}

struct stat fileStat(const std::string &path)
{
    struct stat value;
    require(stat(path.c_str(), &value) == 0, "cannot inspect file");
    return value;
}

struct stat fileStat(int fd)
{
    struct stat value;
    require(fstat(fd, &value) == 0, "cannot inspect descriptor");
    return value;
}

bool sameFile(const struct stat &left, const struct stat &right)
{
    return left.st_dev == right.st_dev && left.st_ino == right.st_ino;
}

bool runs(pid_t pid, const char *first, const char *second)
{
    auto image = fileStat(proc(pid, "exe"));
    return sameFile(image, fileStat(first)) || sameFile(image, fileStat(second));
}

unsigned long long senderBirth(pid_t pid, pid_t bootstrap, unsigned long long birth)
{
    auto sender = process(pid);
    const char *qt = "/usr/libexec/mapplauncherd/booster-silica-qt5";
    const char *media = "/usr/libexec/mapplauncherd/booster-silica-media";
    require(runs(pid, qt, media) && runs(sender.parent, qt, media), "unexpected booster");
    if (sender.parent != bootstrap) {
        pid_t ancestor = process(sender.parent).parent;
        while (ancestor != bootstrap) {
            require(ancestor > 1 && runs(ancestor, "/usr/bin/firejail", "/usr/bin/sailjail"),
                    "unexpected booster ancestry");
            ancestor = process(ancestor).parent;
        }
        require(runs(bootstrap, "/usr/bin/firejail", "/usr/bin/sailjail"), "unexpected bootstrap");
    }
    require(process(bootstrap).birth == birth, "bootstrap lifetime changed");
    return sender.birth;
}

struct stat installedBinary(pid_t pid, const std::string &path, int sourceFd)
{
    Fd installed(IdentityFile::openTrusted(path));
    auto file = fileStat(installed.get());
    auto source = fileStat(sourceFd);
    require(S_ISREG(source.st_mode) && IdentityFile::trusted(source)
            && sameFile(source, fileStat(proc(pid, "root") + path)), "unexpected application descriptor");
    require((file.st_mode & 0111)
            && file.st_size > 0 && file.st_size == source.st_size, "invalid installed executable");
    if (!sameFile(file, source)) {
        // Sailjail can put an identical private copy on a different filesystem.
        char original[65536], copy[sizeof original];
        for (off_t pos = 0; pos < file.st_size; ) {
            size_t length = std::min<off_t>(sizeof original, file.st_size - pos);
            ssize_t n = pread(installed.get(), original, length, pos);
            require(n > 0 && pread(sourceFd, copy, n, pos) == n && !memcmp(original, copy, n),
                    "private executable differs from installed file");
            pos += n;
        }
    }
    return file;
}

template <typename T>
T socketOption(int fd, int option)
{
    T value;
    socklen_t size = sizeof value;
    require(getsockopt(fd, SOL_SOCKET, option, &value, &size) == 0 && size == sizeof value,
            "cannot inspect socket");
    return value;
}

bool inGroup(const ucred &peer, const char *name)
{
    auto group = getgrnam(name);
    return group && peer.gid == group->gr_gid;
}

void answer(int socket, const struct stat &file, const std::string &path)
{
    std::string response = std::to_string(file.st_dev) + "\n" + std::to_string(file.st_ino) + "\n" + path;
    size_t offset = 0;
    while (offset < response.size()) {
        auto n = send(socket, response.data() + offset, response.size() - offset, MSG_NOSIGNAL | MSG_DONTWAIT);
        require(n > 0, "lookup reply failed");
        offset += n;
    }
}

std::string exePath(pid_t pid)
{
    char path[PATH_MAX];
    auto n = readlink(proc(pid, "exe").c_str(), path, sizeof path);
    require(n > 0 && size_t(n) < sizeof path, "invalid executable link");
    return std::string(path, n);
}

void nativeLookup()
{
    auto peer = socketOption<ucred>(0, SO_PEERCRED);
    const char *home = "/usr/bin/lipstick";
    require(inGroup(peer, "privileged") && exePath(peer.pid) == home
            && sameFile(fileStat(proc(peer.pid, "exe")), fileStat(home)), "unexpected lookup caller");
    timeval timeout = {1, 0};
    require(setsockopt(0, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0, "lookup timeout");
    std::string request;
    while (request.find('\n') == std::string::npos) {
        char buffer[129];
        auto n = recv(0, buffer, sizeof buffer - request.size(), 0);
        require(n > 0, "incomplete lookup");
        request.append(buffer, n);
        require(request.size() <= 128, "oversized lookup");
    }
    int pid;
    unsigned long long birth;
    std::istringstream fields(request);
    require(bool(fields >> pid >> birth) && pid > 1
            && request == std::to_string(pid) + " " + std::to_string(birth) + "\n", "invalid lookup");
    require(realUid(pid) == peer.uid && process(pid).birth == birth, "stale native process");
    auto path = exePath(pid);
    require(path.compare(0, 9, "/usr/bin/") == 0 && path.find('/', 9) == std::string::npos
            && path != "/usr/bin/sailfish-qml" && path != "/usr/bin/invoker"
            && path != "/usr/bin/sailjail", "unexpected native executable");
    auto exe = proc(pid, "exe");
    Fd fd(open(exe.c_str(), O_RDONLY | O_CLOEXEC));
    char magic[4];
    require(pread(fd.get(), magic, sizeof magic, 0) == sizeof magic && !memcmp(magic, "\177ELF", 4),
            "native executable is not ELF");
    auto file = installedBinary(pid, path, fd.get());
    require(process(pid).birth == birth && exePath(pid) == path
            && sameFile(fileStat(fd.get()), fileStat(exe)) && sameFile(file, fileStat(path)),
            "native process changed");
    answer(0, file, path);
}

class Launch {
public:
    Launch(pid_t pid, unsigned long long birth, const std::string &path, int source, int lifetime)
        : pid(pid), birth(birth), path(path), booster(fileStat(proc(pid, "exe"))),
          installed(installedBinary(pid, path, source)), binary(dup(source)), pidfd(dup(lifetime)),
          listener(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0))
    {
        require(binary.get() >= 0 && pidfd.get() >= 0 && listener.get() >= 0, "cannot track launch");
    }

    ~Launch()
    {
        if (!boundPath.empty())
            unlink(boundPath.c_str());
    }

    void listenForLookups()
    {
        std::string name = "/run/mapplauncherd-identity/" + std::to_string(pid) + "-" + std::to_string(birth);
        sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        require(name.size() < sizeof address.sun_path, "socket path too long");
        memcpy(address.sun_path, name.c_str(), name.size() + 1);
        require(bind(listener.get(), reinterpret_cast<sockaddr *>(&address), sizeof address) == 0,
                "cannot bind lookup socket");
        boundPath.swap(name);
        require(chmod(boundPath.c_str(), 0666) == 0 && listen(listener.get(), 8) == 0, "cannot listen");
    }

    void lookup() const
    {
        Fd peer(accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
        if (peer.get() < 0 || process(pid).birth != birth || !sameFile(booster, fileStat(proc(pid, "exe")))
                || !sameFile(installed, fileStat(path)))
            return;
        // A pidfd survives exec. Also require an executable mapping of the attested file.
        auto image = fileStat(binary.get());
        std::ifstream maps(proc(pid, "maps"));
        std::string line;
        while (std::getline(maps, line)) {
            char permissions[5];
            unsigned majorId, minorId;
            unsigned long long inode;
            if (sscanf(line.c_str(), "%*s %4s %*s %x:%x %llu", permissions, &majorId, &minorId, &inode) == 4
                    && strchr(permissions, 'x') && inode == image.st_ino
                    && makedev(majorId, minorId) == image.st_dev) {
                answer(peer.get(), installed, path);
                return;
            }
        }
    }

    int lifetimeFd() const { return pidfd.get(); }
    int lookupFd() const { return listener.get(); }

private:
    pid_t pid;
    unsigned long long birth;
    std::string path;
    struct stat booster, installed;
    Fd binary, pidfd, listener;
    std::string boundPath;
};

bool referencesSender(int fd, pid_t pid)
{
    std::ifstream input("/proc/self/fdinfo/" + std::to_string(fd));
    std::string line;
    while (std::getline(input, line)) {
        int task;
        if (sscanf(line.c_str(), "Pid: %d", &task) == 1)
            return task == pid;
    }
    return false;
}

using Launches = std::list<std::unique_ptr<Launch>>;

bool receive(const ucred &bootstrap, unsigned long long birth, Launches &launches)
{
    char path[4096];
    iovec data = { path, sizeof path };
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(ucred)) + CMSG_SPACE(3 * sizeof(int))];
    msghdr message = {};
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof control;
    ssize_t n = recvmsg(0, &message, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR)
        return true;
    if (n < 0)
        throw std::system_error(errno, std::generic_category(), "receiving launch");

    // Own every received descriptor before rejecting malformed or truncated messages.
    struct Rights {
        int fds[sizeof control / sizeof(int)];
        size_t count = 0;
        ~Rights() { for (size_t i = 0; i < count; ++i) close(fds[i]); }
    } rights;
    ucred sender = {};
    for (auto c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level != SOL_SOCKET)
            continue;
        if (c->cmsg_type == SCM_RIGHTS) {
            size_t bytes = c->cmsg_len - CMSG_LEN(0);
            memcpy(rights.fds + rights.count, CMSG_DATA(c), bytes);
            rights.count += bytes / sizeof(int);
        } else if (c->cmsg_type == SCM_CREDENTIALS && c->cmsg_len == CMSG_LEN(sizeof sender)) {
            memcpy(&sender, CMSG_DATA(c), sizeof sender);
        }
    }
    if (n == 0)
        return false;
    require(!(message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) && rights.count == 3, "invalid launch message");
    require(sender.pid > 0 && sender.uid == bootstrap.uid && referencesSender(rights.fds[1], sender.pid),
            "unexpected sender credentials or pidfd");
    auto start = senderBirth(sender.pid, bootstrap.pid, birth);
    int reply = rights.fds[2];
    require(socketOption<int>(reply, SO_DOMAIN) == AF_UNIX && socketOption<int>(reply, SO_TYPE) == SOCK_DGRAM,
            "invalid reply socket");
    std::unique_ptr<Launch> launch(new Launch(sender.pid, start, std::string(path, n), rights.fds[0], rights.fds[1]));
    launch->listenForLookups();
    require(send(reply, "K", 1, MSG_NOSIGNAL | MSG_DONTWAIT) == 1, "cannot acknowledge launch");
    launches.push_back(std::move(launch));
    return true;
}

void collect()
{
    auto peer = socketOption<ucred>(0, SO_PEERCRED);
    require(peer.uid != 0 && inGroup(peer, "mapplauncherd-identity"), "unexpected bootstrap credentials");
    auto birth = process(peer.pid).birth;
    int enabled = 1;
    require(setsockopt(0, SOL_SOCKET, SO_PASSCRED, &enabled, sizeof enabled) == 0, "cannot obtain credentials");

    Launches launches;
    bool connected = true;
    while (connected || !launches.empty()) {
        std::vector<pollfd> events = {{connected ? 0 : -1, POLLIN, 0}};
        for (const auto &launch : launches) {
            events.push_back({launch->lifetimeFd(), POLLIN, 0});
            events.push_back({launch->lookupFd(), POLLIN, 0});
        }
        int count = poll(events.data(), events.size(), -1);
        if (count < 0 && errno == EINTR)
            continue;
        require(count >= 0, "poll failed");
        size_t i = 1;
        for (auto it = launches.begin(); it != launches.end(); i += 2) {
            if (events[i].revents) {
                it = launches.erase(it);
                continue;
            }
            if (events[i + 1].revents) {
                try {
                    (*it)->lookup();
                } catch (const std::runtime_error &) {
                    // The client or the inspected process can exit during lookup.
                }
            }
            ++it;
        }
        if (events[0].revents) {
            try {
                connected = receive(peer, birth, launches);
            } catch (const std::system_error &) {
                throw;
            } catch (const std::runtime_error &error) {
                fprintf(stderr, "Rejected booster launch: %s\n", error.what());
            }
        }
    }
}
} // namespace

int main(int argc, char **argv)
{
    bool native = argc == 2 && !strcmp(argv[1], "--native");
    try {
        if (native)
            nativeLookup();
        else if (argc == 1)
            collect();
        else
            return EXIT_FAILURE;
    } catch (const std::runtime_error &error) {
        if (!native) {
            fprintf(stderr, "%s\n", error.what());
            return EXIT_FAILURE;
        }
    }
    return EXIT_SUCCESS;
}
