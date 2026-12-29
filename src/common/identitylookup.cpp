// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Jolla Mobile Ltd
#include "identitylookup.h"
#include "identityfile.h"

#include <cstring>
#include <fstream>
#include <limits.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/un.h>

namespace {

bool processStart(pid_t pid, std::string &start)
{
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!std::getline(stat, line))
        return false;
    const auto close = line.rfind(')');
    if (close == std::string::npos)
        return false;
    std::istringstream fields(line.substr(close + 1));
    for (int field = 3; field <= 22; ++field) {
        if (!(fields >> start))
            return false;
    }
    return start.find_first_not_of("0123456789") == std::string::npos;
}

bool readReply(int fd, std::string &reply)
{
    // The writer closes the stream after device, inode and path. A short
    // read alone cannot establish that the path is complete.
    char buffer[512];
    while (reply.size() <= PATH_MAX + 42) {
        const auto count = recv(fd, buffer, sizeof buffer, 0);
        if (count < 0)
            return false;
        if (!count)
            return true;
        reply.append(buffer, count);
    }
    return false;
}

}

bool IdentityLookup::lookup(pid_t pid, Result &result)
{
    std::string start;
    if (pid <= 0 || !processStart(pid, start))
        return false;

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto name = "/run/mapplauncherd-identity/" + std::to_string(pid) + "-" + start;
    if (name.size() >= sizeof address.sun_path)
        return false;
    std::memcpy(address.sun_path, name.c_str(), name.size() + 1);

    IdentityFile::Fd socketFd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    const int fd = socketFd.get();
    const timeval timeout{1, 0};
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout)
            || setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout)
            || connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address))
        return false;

    ucred peer{};
    socklen_t length = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) || length != sizeof peer || peer.uid)
        return false;

    std::string reply, current;
    if (!readReply(fd, reply) || !processStart(pid, current) || current != start)
        return false;

    const auto separator = reply.rfind('\n');
    if (separator == std::string::npos)
        return false;
    const auto path = reply.substr(separator + 1);
    IdentityFile::Fd binary(IdentityFile::openTrusted(path));
    struct stat info;
    if (binary.get() < 0 || fstat(binary.get(), &info)
            || reply != std::to_string(info.st_dev) + "\n" + std::to_string(info.st_ino) + "\n" + path)
        return false;

    result.device = info.st_dev;
    result.inode = info.st_ino;
    result.path = path;
    return true;
}
