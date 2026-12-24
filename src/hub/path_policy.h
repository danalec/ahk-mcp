// SPDX-License-Identifier: AGPL-3.0-only
// File-access path policy: allowlisted roots + symlink guard for the file tools.

#pragma once

#include <string>
#include <vector>

namespace hub {

class PathPolicy {
public:
    void Configure(const std::vector<std::string> &extra_roots);
    std::string ResolveReal(const std::string &path) const;
    bool IsAllowed(const std::string &path) const;
    std::vector<std::string> Roots() const;

private:
    std::vector<std::wstring> roots_;
};

} // namespace hub
