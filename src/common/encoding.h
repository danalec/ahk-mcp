// UTF-8, UTF-16, BOM, CP_ACP fallback, and Win32 CRT argv quoting helpers.

#pragma once

#include <string>

namespace enc {

std::string WideToUtf8(const std::wstring &w);
std::wstring Utf8ToWide(const std::string &s);
bool IsValidUtf8(const std::string &s);

// Keeps valid UTF-8; otherwise decodes as CP_ACP (needed for AHK v1/v2.1/H-v2 FileAppend).
std::string OutputToUtf8(const std::string &raw);
std::string EnsureUtf8Bom(const std::string &utf8);

// Exact MSVC CRT CommandLineToArgvW quoting for passing A_Args intact.
std::wstring QuoteWin32Arg(const std::wstring &arg);

std::string ToLowerAscii(std::string s);
std::string TrimAscii(const std::string &s);
std::wstring EnvW(const wchar_t *name);
bool FileExistsW(const std::wstring &p);
std::wstring DirOf(const std::wstring &p);

} // namespace enc
