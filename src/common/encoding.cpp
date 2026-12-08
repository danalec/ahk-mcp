// UTF-8, UTF-16, BOM, CP_ACP fallback, and Win32 CRT argv quoting helpers.

#include "encoding.h"

#include <windows.h>
#include <vector>

namespace enc {

std::string WideToUtf8(const std::wstring &w)
{
    if (w.empty())
        return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return std::string();
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string &s)
{
    if (s.empty())
        return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0)
        return std::wstring();
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n);
    return out;
}

bool IsValidUtf8(const std::string &s)
{
    if (s.empty())
        return true;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    return n > 0;
}

std::string OutputToUtf8(const std::string &raw)
{
    if (raw.empty() || IsValidUtf8(raw))
        return raw;
    int wn = MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), nullptr, 0);
    if (wn <= 0)
        return raw;
    std::wstring w((size_t)wn, L'\0');
    MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), &w[0], wn);
    return WideToUtf8(w);
}

std::string EnsureUtf8Bom(const std::string &utf8)
{
    if (utf8.size() >= 3 &&
        (unsigned char)utf8[0] == 0xEF &&
        (unsigned char)utf8[1] == 0xBB &&
        (unsigned char)utf8[2] == 0xBF)
    {
        return utf8;
    }
    std::string out;
    out.reserve(utf8.size() + 3);
    out.push_back((char)0xEF);
    out.push_back((char)0xBB);
    out.push_back((char)0xBF);
    out.append(utf8);
    return out;
}

std::wstring QuoteWin32Arg(const std::wstring &arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        return arg;

    std::wstring out = L"\"";
    size_t i = 0;
    while (i < arg.size())
    {
        size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\')
        {
            ++i;
            ++backslashes;
        }
        if (i == arg.size())
        {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"')
        {
            out.append(backslashes * 2 + 1, L'\\');
            out += L'"';
        }
        else
        {
            out.append(backslashes, L'\\');
            out += arg[i];
        }
        ++i;
    }
    out += L'"';
    return out;
}

std::string ToLowerAscii(std::string s)
{
    for (char &c : s)
    {
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
    }
    return s;
}

} // namespace enc
