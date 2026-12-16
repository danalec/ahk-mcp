// SPDX-License-Identifier: Apache-2.0
// File-access path policy implementation. See path_policy.h.

#include "path_policy.h"
#include "../common/encoding.h"

#include <windows.h>
#include <algorithm>

namespace hub {
namespace {

std::wstring NormalizeRoot(const std::string &p)
{
    std::wstring wp = enc::Utf8ToWide(p);
    wchar_t full[4096];
    DWORD n = GetFullPathNameW(wp.c_str(), 4096, full, nullptr);
    std::wstring abs = (n > 0 && n < 4096) ? std::wstring(full, n) : wp;
    while (!abs.empty() && (abs.back() == L'\\' || abs.back() == L'/')) abs.pop_back();
    std::string low = enc::ToLowerAscii(enc::WideToUtf8(abs));
    return enc::Utf8ToWide(low);
}

std::wstring StripPrefix(const std::wstring &p)
{
    if (p.rfind(L"\\\\?\\", 0) == 0) return p.substr(4);
    return p;
}

} // namespace

void PathPolicy::Configure(const std::vector<std::string> &extra_roots)
{
    roots_.clear();
    wchar_t cwd[4096];
    DWORD n = GetCurrentDirectoryW(4096, cwd);
    if (n > 0 && n < 4096) roots_.push_back(NormalizeRoot(enc::WideToUtf8(std::wstring(cwd, n))));
    for (const auto &r : extra_roots)
        if (!r.empty()) roots_.push_back(NormalizeRoot(r));
}

std::string PathPolicy::ResolveReal(const std::string &path) const
{
    std::wstring wp = enc::Utf8ToWide(path);
    wchar_t full[4096];
    DWORD n = GetFullPathNameW(wp.c_str(), 4096, full, nullptr);
    if (n == 0 || n >= 4096) return std::string();
    std::wstring abs(full, n);

    HANDLE h = CreateFileW(abs.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        wchar_t real[4096];
        DWORD rn = GetFinalPathNameByHandleW(h, real, 4096, FILE_NAME_NORMALIZED);
        CloseHandle(h);
        if (rn > 0 && rn < 4096)
            return enc::WideToUtf8(StripPrefix(std::wstring(real, rn)));
        return enc::WideToUtf8(abs);
    }
    // Target does not exist yet (e.g. file_create): resolve the parent directory.
    size_t slash = abs.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return enc::WideToUtf8(abs);
    std::wstring parent = abs.substr(0, slash);
    std::wstring name = abs.substr(slash + 1);
    HANDLE hp = CreateFileW(parent.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (hp != INVALID_HANDLE_VALUE)
    {
        wchar_t real[4096];
        DWORD rn = GetFinalPathNameByHandleW(hp, real, 4096, FILE_NAME_NORMALIZED);
        CloseHandle(hp);
        if (rn > 0 && rn < 4096)
            return enc::WideToUtf8(StripPrefix(std::wstring(real, rn)) + L"\\" + name);
    }
    return enc::WideToUtf8(abs);
}

bool PathPolicy::IsAllowed(const std::string &path) const
{
    std::string real = ResolveReal(path);
    if (real.empty()) return false;
    std::wstring low = enc::Utf8ToWide(enc::ToLowerAscii(real));
    for (const auto &root : roots_)
    {
        if (low == root) return true;
        if (low.size() > root.size() && low.compare(0, root.size(), root) == 0 &&
            (low[root.size()] == L'\\' || low[root.size()] == L'/'))
            return true;
    }
    return false;
}

std::vector<std::string> PathPolicy::Roots() const
{
    std::vector<std::string> out;
    for (const auto &r : roots_) out.push_back(enc::WideToUtf8(r));
    return out;
}

} // namespace hub
