// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Jolla Mobile Ltd
#pragma once

#include <sys/types.h>
#include <string>

namespace IdentityLookup {

struct Result {
    dev_t device = 0;
    ino_t inode = 0;
    std::string path;
};

// Query the authenticated launch record for pid. The result is valid only
// while the caller keeps the process identity and executable under review.
bool lookup(pid_t pid, Result &result);

}
