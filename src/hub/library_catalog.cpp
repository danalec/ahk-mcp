// SPDX-License-Identifier: Apache-2.0
// AutoHotkey library catalog implementation. See library_catalog.h.

#include "library_catalog.h"
#include "../common/encoding.h"

#include <windows.h>
#include <algorithm>
#include <regex>
#include <string>
#include <vector>

namespace hub {
namespace {

json::Value Err(const std::string &msg)
{
    json::Value o = json::Value::Object();
    o.Set("ok", json::Value::Bool(false));
    o.Set("error", json::Value::String(msg));
    return o;
}

bool ReadWholeFile(const std::string &path, std::string &out, int64_t *size)
{
    HANDLE h = CreateFileW(enc::Utf8ToWide(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 8 * 1024 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    if (size) *size = sz.QuadPart;
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    BOOL ok = ReadFile(h, &out[0], (DWORD)out.size(), &rd, nullptr);
    CloseHandle(h);
    if (ok) out.resize((size_t)rd);
    return ok != FALSE;
}

std::vector<std::string> SplitLines(const std::string &text)
{
    std::vector<std::string> lines;
    std::string cur;
    for (char c : text)
    {
        if (c == '\n') { lines.push_back(cur); cur.clear(); }
        else if (c != '\r') cur += c;
    }
    lines.push_back(cur);
    return lines;
}

std::string BaseName(const std::string &path)
{
    size_t slash = path.find_last_of("\\/");
    std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    size_t dot = name.find_last_of('.');
    if (dot != std::string::npos) name = name.substr(0, dot);
    return name;
}

std::string ParentDirName(const std::string &path)
{
    size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) return "";
    std::string dir = path.substr(0, slash);
    size_t s2 = dir.find_last_of("\\/");
    return (s2 == std::string::npos) ? dir : dir.substr(s2 + 1);
}

std::string ExeDir()
{
    wchar_t buf[4096];
    DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return enc::WideToUtf8(slash == std::wstring::npos ? p : p.substr(0, slash));
}

std::string ArgStr(const json::Value &args, const char *key)
{
    const json::Value *v = args.find(key);
    return (v && v->IsString()) ? v->AsString() : std::string();
}

} // namespace

std::vector<std::string> LibraryCatalog::ResolveDirs(const json::Value &args)
{
    std::vector<std::string> dirs;
    const json::Value *dv = args.find("dirs");
    if (dv && dv->IsArray())
    {
        for (const auto &it : dv->items)
            if (it.IsString() && !it.AsString().empty()) dirs.push_back(it.AsString());
    }
    if (dirs.empty())
    {
        char buf[8192];
        DWORD n = GetEnvironmentVariableA("AHK_MCP_LIB_DIRS", buf, 8192);
        if (n > 0 && n < 8192)
        {
            std::string env(buf, n);
            size_t start = 0;
            while (start <= env.size())
            {
                size_t sep = env.find(';', start);
                std::string part = env.substr(start, (sep == std::string::npos) ? std::string::npos : sep - start);
                if (!part.empty()) dirs.push_back(part);
                if (sep == std::string::npos) break;
                start = sep + 1;
            }
        }
    }
    if (dirs.empty())
    {
        dirs.push_back(ExeDir() + "\\..\\Lib");
        dirs.push_back(ExeDir() + "\\..\\oracles\\lib");
    }
    return dirs;
}

LibraryCatalog::Lib LibraryCatalog::ParseFile(const std::string &path)
{
    Lib lib;
    lib.path = path;
    lib.name = BaseName(path);
    lib.category = ParentDirName(path);
    std::string text;
    if (!ReadWholeFile(path, text, &lib.size)) return lib;

    // Scope-aware path: ask the real parser (Rust ahk `symbols`) when available.
    if (symbol_provider_)
    {
        json::Value r = symbol_provider_(text);
        const json::Value *okv = r.find("ok");
        const json::Value *syms = r.find("symbols");
        if (okv && okv->AsBool(false) && syms && syms->IsArray())
        {
            auto sf = [](const json::Value &o, const char *k) -> std::string {
                const json::Value *v = o.find(k);
                return (v && v->IsString()) ? v->AsString() : std::string();
            };
            static const std::regex inc_re("^\\s*#Include\\s+[<\"]?([^>\"\\s]+)");
            static const std::regex com_re("^\\s*;\\s*(.*)");
            bool desc_set = false;
            std::smatch m;
            for (const auto &line : SplitLines(text))
            {
                if (!desc_set && std::regex_search(line, m, com_re)) { lib.description = m[1].str(); desc_set = true; }
                if (std::regex_search(line, m, inc_re)) lib.includes.push_back(m[1].str());
            }
            for (const auto &s : syms->items)
            {
                Symbol sym;
                sym.name = sf(s, "name");
                std::string k = sf(s, "kind");
                if (k == "function") sym.kind = "Function";
                else if (k == "class") sym.kind = "Class";
                else if (k == "struct") sym.kind = "Struct";
                else if (k == "method") sym.kind = "Method";
                else if (k == "property") sym.kind = "Property";
                else if (k == "field") sym.kind = "Field";
                else if (k == "accessor") sym.kind = "Accessor";
                else if (k == "hotkey") sym.kind = "Hotkey";
                else if (k == "label") sym.kind = "Label";
                else sym.kind = k;
                sym.container = sf(s, "container");
                const json::Value *lv = s.find("line");
                sym.line = lv ? (int)lv->AsInt64(0) : 0;
                lib.symbols.push_back(std::move(sym));
            }
            lib.scope_aware = true;
            return lib;
        }
    }

    static const std::regex func_re("^\\s*([A-Za-z_]\\w*)\\s*\\([^)]*\\)\\s*\\{");
    static const std::regex class_re("^\\s*class\\s+([A-Za-z_]\\w*)");
    static const std::regex hotkey_re("^\\s*([^:\\s][^:]*?)\\s*::");
    static const std::regex label_re("^\\s*([A-Za-z_]\\w*)\\s*:(?!:)");
    static const std::regex include_re("^\\s*#Include\\s+[<\"]?([^>\"\\s]+)");
    static const std::regex comment_re("^\\s*;\\s*(.*)");

    auto lines = SplitLines(text);
    int depth = 0;
    std::string active_class;
    int class_depth = -1;
    bool desc_set = false;
    std::smatch m;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        const std::string &line = lines[i];
        if (!desc_set && std::regex_search(line, m, comment_re))
        {
            lib.description = m[1].str();
            desc_set = true;
        }
        if (std::regex_search(line, m, include_re))
            lib.includes.push_back(m[1].str());
        if (std::regex_search(line, m, class_re))
        {
            active_class = m[1].str();
            class_depth = depth;
            lib.symbols.push_back(Symbol{active_class, "Class", "", (int)i + 1});
        }
        else if (std::regex_search(line, m, func_re))
        {
            bool is_method = (class_depth >= 0 && depth > class_depth);
            lib.symbols.push_back(Symbol{m[1].str(), is_method ? "Method" : "Function",
                                         is_method ? active_class : "", (int)i + 1});
        }
        else if (std::regex_search(line, m, hotkey_re))
            lib.symbols.push_back(Symbol{m[1].str(), "Hotkey", "", (int)i + 1});
        else if (std::regex_search(line, m, label_re))
            lib.symbols.push_back(Symbol{m[1].str(), "Label", "", (int)i + 1});

        for (char c : line)
        {
            if (c == '{') ++depth;
            else if (c == '}') --depth;
        }
        if (class_depth >= 0 && depth <= class_depth)
        {
            active_class.clear();
            class_depth = -1;
        }
    }
    return lib;
}

std::vector<LibraryCatalog::Lib> LibraryCatalog::Scan(const std::vector<std::string> &dirs)
{
    std::vector<Lib> libs;
    std::vector<std::string> seen;
    for (const auto &dir : dirs)
    {
        std::wstring pattern = enc::Utf8ToWide(dir + "\\*.ahk");
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::string full = dir + "\\" + enc::WideToUtf8(fd.cFileName);
            if (std::find(seen.begin(), seen.end(), full) != seen.end()) continue;
            seen.push_back(full);
            libs.push_back(ParseFile(full));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(libs.begin(), libs.end(), [](const Lib &a, const Lib &b) { return a.name < b.name; });
    return libs;
}

json::Value LibraryCatalog::List(const json::Value &args)
{
    auto libs = Scan(ResolveDirs(args));
    std::string query = enc::ToLowerAscii(ArgStr(args, "query"));
    std::string category = ArgStr(args, "category");
    json::Value arr = json::Value::Array();
    for (const auto &lib : libs)
    {
        if (!category.empty() && lib.category != category) continue;
        if (!query.empty())
        {
            std::string hay = enc::ToLowerAscii(lib.name + " " + lib.description + " " + lib.category);
            if (hay.find(query) == std::string::npos) continue;
        }
        json::Value o = json::Value::Object();
        o.Set("name", json::Value::String(lib.name));
        o.Set("path", json::Value::String(lib.path));
        o.Set("category", json::Value::String(lib.category));
        o.Set("sizeBytes", json::Value::Int(lib.size));
        o.Set("description", json::Value::String(lib.description));
        o.Set("symbolCount", json::Value::Int((int64_t)lib.symbols.size()));
        json::Value classes = json::Value::Array();
        for (const auto &s : lib.symbols)
            if (s.kind == "Class") classes.Push(json::Value::String(s.name));
        o.Set("classes", std::move(classes));
        json::Value inc = json::Value::Array();
        for (const auto &s : lib.includes) inc.Push(json::Value::String(s));
        o.Set("includes", std::move(inc));
        arr.Push(std::move(o));
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("count", json::Value::Int((int64_t)libs.size()));
    out.Set("libraries", std::move(arr));
    return out;
}

json::Value LibraryCatalog::Info(const json::Value &args)
{
    std::string name = ArgStr(args, "name");
    std::string path = ArgStr(args, "path");
    auto libs = Scan(ResolveDirs(args));
    for (const auto &lib : libs)
    {
        if ((!name.empty() && lib.name == name) || (!path.empty() && lib.path == path))
        {
            json::Value o = json::Value::Object();
            o.Set("name", json::Value::String(lib.name));
            o.Set("path", json::Value::String(lib.path));
            o.Set("category", json::Value::String(lib.category));
            o.Set("sizeBytes", json::Value::Int(lib.size));
            o.Set("description", json::Value::String(lib.description));
            o.Set("scopeAware", json::Value::Bool(lib.scope_aware));
            json::Value inc = json::Value::Array();
            for (const auto &s : lib.includes) inc.Push(json::Value::String(s));
            o.Set("includes", std::move(inc));
            json::Value syms = json::Value::Array();
            for (const auto &s : lib.symbols)
            {
                json::Value so = json::Value::Object();
                so.Set("name", json::Value::String(s.name));
                so.Set("kind", json::Value::String(s.kind));
                if (!s.container.empty()) so.Set("container", json::Value::String(s.container));
                so.Set("line", json::Value::Int(s.line));
                syms.Push(std::move(so));
            }
            o.Set("symbols", std::move(syms));
            json::Value out = json::Value::Object();
            out.Set("ok", json::Value::Bool(true));
            out.Set("library", std::move(o));
            return out;
        }
    }
    return Err("library not found: " + (name.empty() ? path : name));
}

json::Value LibraryCatalog::Search(const json::Value &args)
{
    std::string query = ArgStr(args, "query");
    if (query.empty()) return Err("query is required");
    std::string q = enc::ToLowerAscii(query);
    int limit = 20;
    const json::Value *lv = args.find("limit");
    if (lv && lv->IsNumber()) limit = (int)lv->AsInt64(20);
    if (limit < 1) limit = 1;
    if (limit > 100) limit = 100;
    auto libs = Scan(ResolveDirs(args));
    struct Hit { std::string symbol, kind, container, library, path; int line; int score; };
    std::vector<Hit> hits;
    for (const auto &lib : libs)
    {
        for (const auto &s : lib.symbols)
        {
            std::string nm = enc::ToLowerAscii(s.name);
            int score = 0;
            if (nm == q) score = 100;
            else if (nm.find(q) != std::string::npos) score = 60;
            if (score > 0)
                hits.push_back(Hit{s.name, s.kind, s.container, lib.name, lib.path, s.line, score});
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) { return a.score > b.score; });
    json::Value arr = json::Value::Array();
    for (size_t i = 0; i < hits.size() && (int)i < limit; ++i)
    {
        json::Value o = json::Value::Object();
        o.Set("symbol", json::Value::String(hits[i].symbol));
        o.Set("kind", json::Value::String(hits[i].kind));
        if (!hits[i].container.empty()) o.Set("container", json::Value::String(hits[i].container));
        o.Set("library", json::Value::String(hits[i].library));
        o.Set("path", json::Value::String(hits[i].path));
        o.Set("line", json::Value::Int(hits[i].line));
        o.Set("score", json::Value::Int(hits[i].score));
        arr.Push(std::move(o));
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("total", json::Value::Int((int64_t)hits.size()));
    out.Set("matches", std::move(arr));
    return out;
}

json::Value LibraryCatalog::Import(const json::Value &args)
{
    std::string name = ArgStr(args, "name");
    std::string path = ArgStr(args, "path");
    std::string target = ArgStr(args, "target_dir");
    if (target.empty()) return Err("target_dir is required");
    auto libs = Scan(ResolveDirs(args));
    const Lib *found = nullptr;
    for (const auto &lib : libs)
        if ((!name.empty() && lib.name == name) || (!path.empty() && lib.path == path)) { found = &lib; break; }
    if (!found) return Err("library not found: " + (name.empty() ? path : name));

    std::string filename = BaseName(found->path) + ".ahk";
    std::string dest = target + "\\" + filename;
    std::string attribution = "; Imported by ahk-mcp library_import from " + found->path + "\n"
                              "; The library retains its own license; this header records provenance.\n";
    const json::Value *av = args.find("apply");
    bool apply = av && av->AsBool(false);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("source", json::Value::String(found->path));
    out.Set("dest", json::Value::String(dest));
    out.Set("sizeBytes", json::Value::Int(found->size));
    out.Set("attribution", json::Value::String(attribution));

    if (!apply)
    {
        out.Set("applied", json::Value::Bool(false));
        out.Set("note", json::Value::String("preview only; pass apply:true to write"));
        return out;
    }

    DWORD attr = GetFileAttributesW(enc::Utf8ToWide(dest).c_str());
    const json::Value *ov = args.find("overwrite");
    bool overwrite = ov && ov->AsBool(false);
    if (attr != INVALID_FILE_ATTRIBUTES && !overwrite)
        return Err("destination exists (pass overwrite:true to replace): " + dest);

    CreateDirectoryW(enc::Utf8ToWide(target).c_str(), nullptr);
    std::string content;
    if (!ReadWholeFile(found->path, content, nullptr))
        return Err("could not read source library: " + found->path);
    std::string payload = attribution + content;
    HANDLE h = CreateFileW(enc::Utf8ToWide(dest).c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return Err("could not create destination: " + dest);
    DWORD wr = 0;
    BOOL ok = WriteFile(h, payload.data(), (DWORD)payload.size(), &wr, nullptr);
    CloseHandle(h);
    if (!ok) return Err("write failed: " + dest);
    out.Set("applied", json::Value::Bool(true));
    out.Set("bytesWritten", json::Value::Int((int64_t)wr));
    return out;
}

} // namespace hub
