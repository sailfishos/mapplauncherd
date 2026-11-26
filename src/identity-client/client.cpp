// SPDX-License-Identifier: LGPL-2.1-only
// Copyright (c) 2026 Jolla Mobile Ltd

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <iterator>
#include <pwd.h>
#include <string>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr char identityGroup[] = "mapplauncherd-identity";
constexpr char reportSocket[] = "/run/mapplauncherd-identity/report";
constexpr char sailjail[] = "/usr/bin/sailjail";

int failure(const char *message)
{
    std::fprintf(stderr, "booster-identity-client: %s\n", message);
    return EXIT_FAILURE;
}

bool validProfile(const char *value)
{
    const size_t length = strnlen(value, 256);
    if (!length || length == 256 || value[0] == '.' || value[0] == '-')
        return false;
    for (size_t i = 0; i < length; ++i) {
        const char c = value[i];
        if ((c < 'a' || c > 'z') && (c < 'A' || c > 'Z') && (c < '0' || c > '9')
                && c != '_' && c != '-' && c != '.' && c != '+')
            return false;
    }
    return true;
}

bool closeInheritedDescriptors()
{
    DIR *directory = opendir("/proc/self/fd");
    if (!directory)
        return false;
    const int listing = dirfd(directory);
    errno = 0;
    while (const dirent *entry = readdir(directory)) {
        char *end = nullptr;
        long fd = strtol(entry->d_name, &end, 10);
        if (end != entry->d_name && !*end && fd > STDERR_FILENO && fd <= INT_MAX && fd != listing)
            close(static_cast<int>(fd));
        errno = 0;
    }
    const bool complete = errno == 0;
    closedir(directory);
    return complete;
}

bool secureCredentialTransition()
{
    // The kernel updates dumpability when setresgid or a setgid exec changes
    // credentials. Only allow values which keep the socket safe from ptrace.
    const int fd = open("/proc/sys/fs/suid_dumpable", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char value;
    const ssize_t size = read(fd, &value, sizeof value);
    close(fd);
    return size == 1 && (value == '0' || value == '2');
}

bool trustedExecutable(const char *path, gid_t realGroup, gid_t reportGroup)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == 0
            && !(info.st_mode & (S_IWGRP | S_IWOTH)) && (info.st_mode & S_ISGID)
            && info.st_gid != realGroup && info.st_gid != reportGroup;
}

bool trustedConfiguration(int fd, bool directory)
{
    struct stat info;
    return fstat(fd, &info) == 0 && info.st_uid == 0 && !(info.st_mode & (S_IWGRP | S_IWOTH))
            && (directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode) && (info.st_mode & S_IROTH));
}

int platformDirectory()
{
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int fd = open("/", flags);
    for (const char *part : {"var", "lib", "environment", "nemo"}) {
        if (!trustedConfiguration(fd, true)) {
            if (fd >= 0)
                close(fd);
            return -1;
        }
        const int next = openat(fd, part, flags);
        close(fd);
        fd = next;
    }
    if (!trustedConfiguration(fd, true)) {
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

std::string readPlatformFile(int directory, const char *name)
{
    constexpr size_t maxSize = 8192;
    const int fd = openat(directory, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return {};
    std::string text;
    if (trustedConfiguration(fd, false)) {
        char buffer[1024];
        while (text.size() <= maxSize) {
            const size_t remaining = maxSize + 1 - text.size();
            const ssize_t size = read(fd, buffer, std::min(sizeof buffer, remaining));
            if (size > 0) {
                text.append(buffer, size);
            } else if (!size) {
                close(fd);
                return text;
            } else if (errno != EINTR) {
                break;
            }
        }
    }
    close(fd);
    return {};
}

std::string trimmed(const std::string &text)
{
    const auto start = text.find_first_not_of(" \t\r");
    if (start == std::string::npos)
        return {};
    return text.substr(start, text.find_last_not_of(" \t\r") - start + 1);
}

bool allowedPlatformSetting(const std::string &key, const std::string &value)
{
    if (value.empty() || value.size() > 512)
        return false;
    if (key == "AG_SERVICES")
        return value == "/usr/share/accounts/services";
    if (key == "AG_SERVICE_TYPES")
        return value == "/usr/share/accounts/service-types";
    if (key == "AG_PROVIDERS")
        return value == "/usr/share/accounts/providers";
    if (key == "QT_MESSAGE_PATTERN")
        return std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c < 127; });

    // Select plugins by name only. Never accept an alternate library,
    // plugin, configuration, or executable search path.
    static const char *const names[] = {
        "QT_IM_MODULE", "QTCONTACTS_MANAGER_OVERRIDE", "QMLSCENE_DEVICE",
        "G_BROKEN_FILENAMES", "QML_FIXED_ANIMATION_STEP", "QSG_FIXED_ANIMATION_STEP",
        "EGL_PLATFORM", "EGL_DRIVER", "QT_QPA_PLATFORM",
        "QT_WAYLAND_DISABLE_WINDOWDECORATION", "QT_WAYLAND_COMPOSITOR_NO_THROTTLE",
        "QT_WAYLAND_RESIZE_AFTER_SWAP", "QT_WAYLAND_FORCE_DPI",
        "QT_DF_BASE", "QT_DF_BASEDEVIATION", "QT_DF_SCALEFORMAXDEV",
        "QT_DF_SCALEFORNODEV", "QT_DF_RANGE",
        "QT_GSTREAMER_CAMERABIN_SRC", "QT_GSTREAMER_PLAYBIN_FLAGS", "QT_GSTREAMER_CAMERABIN_FLAGS"
    };
    return std::any_of(std::begin(names), std::end(names), [&key](const char *name) { return key == name; })
            && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
                || c == '-' || c == '_' || c == '.';
    });
}

void readPlatformEnvironment(std::vector<std::string> &environment)
{
    const int directory = platformDirectory();
    if (directory < 0)
        return;
    for (const char *name : {"50-jolla-ui.conf", "60-multimedia.conf"}) {
        const std::string text = readPlatformFile(directory, name);
        size_t start = 0;
        while (start < text.size()) {
            const auto end = text.find('\n', start);
            const std::string line = trimmed(text.substr(start, end - start));
            start = end == std::string::npos ? text.size() : end + 1;
            const auto separator = line.find('=');
            if (line.empty() || line[0] == '#' || line[0] == ';' || separator == std::string::npos)
                continue;

            const std::string key = trimmed(line.substr(0, separator));
            std::string value = trimmed(line.substr(separator + 1));
            if (!value.empty() && (value[0] == '"' || value[0] == '\'')) {
                if (value.size() < 2 || value.back() != value[0])
                    continue;
                value = value.substr(1, value.size() - 2);
            }
            if (!allowedPlatformSetting(key, value))
                continue;
            const std::string prefix = key + '=';
            auto entry = std::find_if(environment.begin(), environment.end(), [&prefix](const std::string &item) {
                return item.compare(0, prefix.size(), prefix) == 0;
            });
            if (entry == environment.end())
                environment.push_back(prefix + value);
            else
                *entry = prefix + value;
        }
    }
    close(directory);
}

int connectReporter()
{
    const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    static_assert(sizeof reportSocket <= sizeof address.sun_path, "identity socket path length");
    std::memcpy(address.sun_path, reportSocket, sizeof reportSocket);
    ucred peer{};
    socklen_t length = sizeof peer;
    if (connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address) < 0
            || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) < 0
            || length != sizeof peer || peer.uid != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 2 && argc != 3)
        return failure("expected a Silica booster type and an optional application profile");
    const char *booster;
    if (std::strcmp(argv[1], "silica-qt5") == 0)
        booster = "/usr/libexec/mapplauncherd/booster-silica-qt5";
    else if (std::strcmp(argv[1], "silica-media") == 0)
        booster = "/usr/libexec/mapplauncherd/booster-silica-media";
    else
        return failure("unsupported booster type");
    const bool sandboxed = argc == 3;
    if (sandboxed && !validProfile(argv[2]))
        return failure("invalid application profile");

    const uid_t uid = getuid();
    gid_t realGroup, effectiveGroup, savedGroup;
    const group *credentials = getgrnam(identityGroup);
    if (!uid || geteuid() != uid || getresgid(&realGroup, &effectiveGroup, &savedGroup) < 0
            || !realGroup || !credentials || realGroup == credentials->gr_gid
            || effectiveGroup != credentials->gr_gid || savedGroup != effectiveGroup
            || !getauxval(AT_SECURE) || prctl(PR_SET_DUMPABLE, 0) < 0 || !secureCredentialTransition())
        return failure("expected a non-root session and protected reporting credentials");
    const gid_t reportGroup = effectiveGroup;
    if (!trustedExecutable(booster, realGroup, reportGroup)
            || (sandboxed && !trustedExecutable(sailjail, realGroup, reportGroup)))
        return failure("expected packaged booster and sandbox launcher binaries");

    const passwd *account = getpwuid(uid);
    if (!account || account->pw_uid != uid)
        return failure("no account for the session UID");
    const std::string runtime = "/run/user/" + std::to_string(uid);
    struct stat runtimeInfo;
    if (lstat(runtime.c_str(), &runtimeInfo) < 0 || !S_ISDIR(runtimeInfo.st_mode)
            || runtimeInfo.st_uid != uid || (runtimeInfo.st_mode & 0077))
        return failure("invalid user runtime directory");

    // The booster preloads code before receiving an application's environment.
    // Keep its working directory, library lookup and user config roots fixed.
    std::vector<std::string> environment{
        "PATH=/usr/bin:/bin", "PWD=/",
        "USER=" + std::string(account->pw_name), "LOGNAME=" + std::string(account->pw_name),
        "HOME=/usr/share/empty",
        "XDG_RUNTIME_DIR=" + runtime,
        "DBUS_SESSION_BUS_ADDRESS=unix:path=" + runtime + "/dbus/user_bus_socket",
        "LANG=C.UTF-8", "QT_QPA_PLATFORM=wayland", "EGL_PLATFORM=wayland",
        "WAYLAND_DISPLAY=/run/display/wayland-0"
    };
    if (chdir("/") < 0 || !closeInheritedDescriptors())
        return failure("could not prepare a clean launcher context");

    const int fd = connectReporter();
    if (fd < 0)
        return failure("could not connect to the root identity service");
    if (setresgid(realGroup, realGroup, realGroup) < 0 || prctl(PR_SET_DUMPABLE, 0) < 0) {
        close(fd);
        return failure("could not drop the reporting group");
    }
    // Read these public platform files only after dropping the reporting GID.
    readPlatformEnvironment(environment);
    std::vector<char *> env;
    for (auto &entry : environment)
        env.push_back(&entry[0]);
    env.push_back(nullptr);

    if (fd != STDIN_FILENO) {
        const int stdinFd = dup2(fd, STDIN_FILENO);
        close(fd);
        if (stdinFd < 0)
            return failure("could not pass the reporting socket");
    } else if (fcntl(fd, F_SETFD, 0) < 0) {
        close(fd);
        return failure("could not pass the reporting socket");
    }

    if (sandboxed) {
        std::string profile = std::string("--profile=") + argv[2];
        std::string application = std::string("--application=") + argv[2];
        char *arguments[] = {const_cast<char *>(sailjail), &profile[0], const_cast<char *>("--"),
                            const_cast<char *>(booster), &application[0], nullptr};
        execve(sailjail, arguments, env.data());
    } else {
        char *arguments[] = {const_cast<char *>(booster), nullptr};
        execve(booster, arguments, env.data());
    }
    std::perror("booster-identity-client: exec");
    return EXIT_FAILURE;
}
