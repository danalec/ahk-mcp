// UTF-8, UTF-16, BOM, CP_ACP fallback, and Win32 CRT argv quoting helpers.

#pragma once

#include <string>

namespace enc {

std::string WideToUtf8(const std::wstring &w);
std::wstring Utf8ToWide(const std::string &s);

// Returns true if `s` is valid UTF-8.
bool IsValidUtf8(const std::string &s);

// Converts child stdout/stderr to UTF-8: keeps valid UTF-8 unchanged,
// otherwise treats bytes as CP_ACP (needed for AHK v1, v2.1, H-v2 FileAppend).
std::string OutputToUtf8(const std::string &raw);

// Prepends a single UTF-8 BOM (EF BB BF) if not already present.
std::string EnsureUtf8Bom(const std::string &utf8);

// Exact MSVC CRT CommandLineToArgvW quoting for passing A_Args intact.
std::wstring QuoteWin32Arg(const std::wstring &arg);

// Lowercase ASCII helper.
std::string ToLowerAscii(std::string s);

// Trim leading/trailing ASCII whitespace (' ', '\t', '\r', '\n').
std::string TrimAscii(const std::string &s);

// Environment variable lookup (empty if unset or empty).
std::wstring EnvW(const wchar_t *name);

// True if `p` exists and is not a directory.
bool FileExistsW(const std::wstring &p);

// Parent directory component of `p` (before last '\' or '/'), or empty.
std::wstring DirOf(const std::wstring &p);

} // namespace enc
