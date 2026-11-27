// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace IdentityFile {

class Fd {
public:
    explicit Fd(int fd) : value(fd) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int get() const { return value; }

private:
    int value;
};

inline bool trusted(const struct stat &file)
{
    return file.st_uid == 0 && !(file.st_mode & (S_IWGRP | S_IWOTH));
}

// Resolve each component relative to an already verified parent. The caller
// owns the returned descriptor and applies any role-specific mode checks.
inline int openTrusted(const std::string &path)
{
    if (path.empty() || path.front() != '/' || path.find('\0') != std::string::npos
            || path.find('\n') != std::string::npos)
        return -1;

    const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
    int fd = open("/", flags | O_DIRECTORY);
    size_t start = 1;
    for (;;) {
        Fd parent(fd);
        struct stat info;
        if (fstat(parent.get(), &info) < 0 || !trusted(info))
            return -1;

        auto end = path.find('/', start);
        auto part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..")
            return -1;
        if (end == std::string::npos) {
            fd = openat(parent.get(), part.c_str(), flags | O_NONBLOCK);
            if (fd < 0)
                return -1;
            if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && trusted(info))
                return fd;
            close(fd);
            return -1;
        }
        fd = openat(parent.get(), part.c_str(), flags | O_DIRECTORY);
        start = end + 1;
    }
}

} // namespace IdentityFile
