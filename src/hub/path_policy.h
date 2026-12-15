// SPDX-License-Identifier: Apache-2.0
// File-access path policy: allowlisted roots + symlink guard for the file tools.

#pragma once

#include <string>
#include <vector>

namespace hub {

class PathPolicy {
public:
    void Configure(const std::vector<std::string> &extra_roots);
    // Absolute, symlink-resolved real path (empty on failure).
    std::string ResolveReal(const std::string &path) const;
    // True when the resolved real path stays inside an allowed root.
    bool IsAllowed(const std::string &path) const;
    std::vector<std::string> Roots() const;

private:
    std::vector<std::wstring> roots_;
};

} // namespace hub
