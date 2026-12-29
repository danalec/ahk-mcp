// SPDX-License-Identifier: AGPL-3.0-only
// File tools (allowlisted), active-file awareness, and VS Code integration.

#include "tools_internal.h"
#include <windows.h>
#include <shellapi.h>

namespace hub {
namespace {

std::string ArgStr(const json::Value &args, const char *key)
{
    const json::Value *v = args.find(key);
    return (v && v->IsString()) ? v->AsString() : std::string();
}

bool WriteWhole(const std::string &path, const std::string &data, bool create_new)
{
    HANDLE h = CreateFileW(enc::Utf8ToWide(path).c_str(), GENERIC_WRITE, 0, nullptr,
                           create_new ? CREATE_NEW : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &wr, nullptr);
    CloseHandle(h);
    return ok != FALSE && wr == data.size();
}

size_t CountOccur(const std::string &hay, const std::string &needle)
{
    if (needle.empty()) return 0;
    size_t n = 0, pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) { ++n; pos += needle.size(); }
    return n;
}

} // namespace

void ToolRegistry::ConfigurePathPolicy(const std::vector<std::string> &extra_roots)
{
    paths_.Configure(extra_roots);
}

json::Value ToolRegistry::ToolFileView(const json::Value &args)
{
    std::string file = ArgStr(args, "file");
    if (file.empty()) return detail::ErrJson("file is required");
    if (!paths_.IsAllowed(file)) return detail::ErrJson("path not in allowed roots: " + file);
    std::string src;
    if (!detail::ReadFileUtf8ForInline(file, src))
        return detail::ErrJson("could not read file: " + file);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("file", json::Value::String(file));
    out.Set("bytes", json::Value::Int((int64_t)src.size()));
    out.Set("content", json::Value::String(src));
    return out;
}

json::Value ToolRegistry::ToolFileList(const json::Value &args)
{
    std::string dir = ArgStr(args, "dir");
    if (dir.empty()) dir = ".";
    std::string pattern = ArgStr(args, "pattern");
    if (pattern.empty()) pattern = "*";
    if (!paths_.IsAllowed(dir)) return detail::ErrJson("path not in allowed roots: " + dir);
    std::wstring search = enc::Utf8ToWide(dir + "\\" + pattern);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(search.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return detail::ErrJson("could not list directory: " + dir);
    json::Value entries = json::Value::Array();
    do
    {
        std::string name = enc::WideToUtf8(fd.cFileName);
        if (name == "." || name == "..") continue;
        json::Value e = json::Value::Object();
        e.Set("name", json::Value::String(name));
        e.Set("isDir", json::Value::Bool((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0));
        e.Set("size", json::Value::Int(((int64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow));
        entries.Push(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("dir", json::Value::String(dir));
    out.Set("entries", std::move(entries));
    return out;
}

json::Value ToolRegistry::ToolFileCreate(const json::Value &args)
{
    std::string file = ArgStr(args, "file");
    if (file.empty()) return detail::ErrJson("file is required");
    if (!paths_.IsAllowed(file)) return detail::ErrJson("path not in allowed roots: " + file);
    const json::Value *cv = args.find("content");
    std::string content = (cv && cv->IsString()) ? cv->AsString() : std::string();
    const json::Value *ov = args.find("overwrite");
    bool overwrite = ov && ov->AsBool(false);
    if (!WriteWhole(file, content, !overwrite))
        return detail::ErrJson("could not create file (exists? use overwrite:true): " + file);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("file", json::Value::String(file));
    out.Set("bytesWritten", json::Value::Int((int64_t)content.size()));
    return out;
}

json::Value ToolRegistry::ToolFileEdit(const json::Value &args)
{
    std::string file = ArgStr(args, "file");
    std::string old_s = ArgStr(args, "old_string");
    std::string new_s = ArgStr(args, "new_string");
    if (file.empty() || old_s.empty()) return detail::ErrJson("file and old_string are required");
    if (!paths_.IsAllowed(file)) return detail::ErrJson("path not in allowed roots: " + file);
    std::string src;
    if (!detail::ReadFileUtf8ForInline(file, src))
        return detail::ErrJson("could not read file: " + file);
    size_t n = CountOccur(src, old_s);
    if (n == 0) return detail::ErrJson("old_string not found in file");
    const json::Value *ra = args.find("replace_all");
    bool replace_all = ra && ra->AsBool(false);
    if (n > 1 && !replace_all)
        return detail::ErrJson("old_string matches " + std::to_string(n) + " times; use replace_all:true");
    std::string result;
    if (replace_all)
    {
        size_t pos = 0;
        while (true)
        {
            size_t f = src.find(old_s, pos);
            if (f == std::string::npos) { result += src.substr(pos); break; }
            result += src.substr(pos, f - pos) + new_s;
            pos = f + old_s.size();
        }
    }
    else
    {
        size_t f = src.find(old_s);
        result = src.substr(0, f) + new_s + src.substr(f + old_s.size());
    }
    if (!WriteWhole(file, result, false))
        return detail::ErrJson("could not write file: " + file);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("file", json::Value::String(file));
    out.Set("replacements", json::Value::Int((int64_t)(replace_all ? n : 1)));
    return out;
}

json::Value ToolRegistry::ToolActiveFile(const json::Value &args)
{
    std::string action = ArgStr(args, "action");
    if (action.empty()) action = "get";
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    if (action == "set")
    {
        std::string file = ArgStr(args, "file");
        if (file.empty()) return detail::ErrJson("file is required for set");
        if (!paths_.IsAllowed(file)) return detail::ErrJson("path not in allowed roots: " + file);
        active_file_ = file;
    }
    out.Set("action", json::Value::String(action));
    out.Set("activeFile", json::Value::String(active_file_));
    return out;
}

json::Value ToolRegistry::ToolVscodeOpen(const json::Value &args)
{
    std::string file = ArgStr(args, "file");
    if (file.empty()) return detail::ErrJson("file is required");
    if (!paths_.IsAllowed(file)) return detail::ErrJson("path not in allowed roots: " + file);
    wchar_t found[4096];
    const wchar_t *names[] = {L"code.cmd", L"code.exe", L"code"};
    std::wstring launcher;
    for (const wchar_t *nm : names)
    {
        DWORD n = SearchPathW(nullptr, nm, nullptr, 4096, found, nullptr);
        if (n > 0 && n < 4096) { launcher = std::wstring(found, n); break; }
    }
    if (launcher.empty())
        return detail::ErrJson("VS Code launcher (code) not found on PATH");
    HINSTANCE r = ShellExecuteW(nullptr, L"open", launcher.c_str(),
                                enc::Utf8ToWide("\"" + file + "\"").c_str(), nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32)
        return detail::ErrJson("failed to launch VS Code");
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("file", json::Value::String(file));
    out.Set("launcher", json::Value::String(enc::WideToUtf8(launcher)));
    return out;
}

json::Value ToolRegistry::ToolVscodeProblems(const json::Value &args)
{
    std::string file = ArgStr(args, "file");
    if (file.empty()) return detail::ErrJson("file is required");
    json::Value chk = json::Value::Object();
    chk.Set("file", json::Value::String(file));
    json::Value res = ToolCheck(chk);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("file", json::Value::String(file));
    out.Set("diagnostics", std::move(res));
    return out;
}

} // namespace hub
