// SPDX-License-Identifier: AGPL-3.0-only
// MCP tool wrapper for clean-room source navigation, including rename apply.

#include "tools_internal.h"
#include <windows.h>
#include <algorithm>

namespace hub {
namespace {

bool WriteWholeNav(const std::string &path, const std::string &data)
{
    HANDLE h = CreateFileW(enc::Utf8ToWide(path).c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &wr, nullptr);
    CloseHandle(h);
    return ok != FALSE && wr == data.size();
}

// Byte offset of a 1-based (line, character) position. Characters are treated as
// byte offsets within the line (AHK sources are predominantly ASCII).
size_t PosOffset(const std::vector<size_t> &line_start, const std::string &src,
                 int line, int character)
{
    if (line < 1) line = 1;
    size_t ls = line_start[(size_t)line - 1];
    size_t le = (line < (int)line_start.size()) ? line_start[(size_t)line] : src.size();
    size_t off = ls + (size_t)(character > 0 ? character - 1 : 0);
    if (off > le) off = le;
    return off;
}

} // namespace

json::Value ToolRegistry::ToolNavigate(const json::Value &args)
{
    json::Value res = lsp_.Navigate(args, security_.sanitize_env);
    const json::Value *av = args.find("action");
    const json::Value *ap = args.find("apply");
    bool apply = ap && ap->AsBool(false);
    if (!apply || !av || av->AsString() != "rename")
        return res;
    if (!(res.find("ok") && res.find("ok")->AsBool(false)))
        return res;
    const json::Value *changes = res.find("changes");
    if (!changes || !changes->IsArray())
        return res;

    int written = 0;
    std::string err;
    for (const auto &fc : changes->items)
    {
        const json::Value *fv = fc.find("file");
        const json::Value *edits = fc.find("edits");
        if (!fv || !edits || !edits->IsArray()) continue;
        std::string file = fv->AsString();
        if (!paths_.IsAllowed(file)) { err = "path not in allowed roots: " + file; break; }
        std::string src;
        if (!detail::ReadFileUtf8ForInline(file, src)) { err = "could not read file: " + file; break; }

        std::vector<size_t> line_start;
        line_start.push_back(0);
        for (size_t i = 0; i < src.size(); ++i)
            if (src[i] == '\n') line_start.push_back(i + 1);

        struct Edit { size_t begin, end; std::string text; };
        std::vector<Edit> es;
        for (const auto &e : edits->items)
        {
            int l = (int)e.find("line")->AsInt64(1);
            int c = (int)e.find("character")->AsInt64(1);
            int el = (int)e.find("endLine")->AsInt64(l);
            int ec = (int)e.find("endCharacter")->AsInt64(c);
            const json::Value *nt = e.find("newText");
            Edit ed;
            ed.begin = PosOffset(line_start, src, l, c);
            ed.end = PosOffset(line_start, src, el, ec);
            ed.text = (nt && nt->IsString()) ? nt->AsString() : std::string();
            if (ed.end < ed.begin) ed.end = ed.begin;
            es.push_back(std::move(ed));
        }
        // Apply from the end so earlier offsets stay valid.
        std::sort(es.begin(), es.end(), [](const Edit &a, const Edit &b) { return a.begin > b.begin; });
        std::string out = src;
        for (const auto &ed : es)
            out = out.substr(0, ed.begin) + ed.text + out.substr(ed.end);
        if (!WriteWholeNav(file, out)) { err = "could not write file: " + file; break; }
        ++written;
    }
    if (!err.empty())
    {
        res.Set("ok", json::Value::Bool(false));
        res.Set("applied", json::Value::Bool(false));
        res.Set("error", json::Value::String(err));
    }
    else
    {
        res.Set("applied", json::Value::Bool(true));
        res.Set("filesWritten", json::Value::Int(written));
    }
    return res;
}

} // namespace hub
