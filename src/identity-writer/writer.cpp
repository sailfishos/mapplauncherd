// SPDX-License-Identifier: LGPL-2.1-or-later
#include "../common/identityfile.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <grp.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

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

} // namespace

int main(int argc, char **argv)
{
    if (argc != 2 || strcmp(argv[1], "--native"))
        return EXIT_FAILURE;
    try {
        nativeLookup();
    } catch (const std::runtime_error &) {
        // Closing the socket without a reply indicates an unverified identity.
    }
    return EXIT_SUCCESS;
}
