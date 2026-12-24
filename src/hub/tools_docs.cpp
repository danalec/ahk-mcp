// SPDX-License-Identifier: AGPL-3.0-only
// MCP tool wrapper for documentation search (runtime-loaded corpus).

#include "tools_internal.h"
#include <windows.h>

namespace hub {
namespace {

std::string EnvVarA(const char *name)
{
    char buf[4096];
    DWORD n = GetEnvironmentVariableA(name, buf, 4096);
    return (n > 0 && n < 4096) ? std::string(buf, n) : std::string();
}

std::string ExeDirA()
{
    wchar_t buf[4096];
    DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return enc::WideToUtf8(slash == std::wstring::npos ? p : p.substr(0, slash));
}

std::string ResolveCorpus(const json::Value &args)
{
    const json::Value *cv = args.find("corpus");
    if (cv && cv->IsString() && !cv->AsString().empty()) return cv->AsString();
    std::string env = EnvVarA("AHK_MCP_DOCS_FILE");
    if (!env.empty()) return env;
    return ExeDirA() + "\\..\\oracles\\docs\\ahk_docs.json";
}

} // namespace

json::Value ToolRegistry::ToolDocSearch(const json::Value &args)
{
    std::string corpus = ResolveCorpus(args);
    if (!docs_.Loaded() || docs_.Path() != corpus)
        docs_.Load(corpus);
    const json::Value *qv = args.find("query");
    std::string query = (qv && qv->IsString()) ? qv->AsString() : std::string();
    if (query.empty())
        return detail::ErrJson("query is required");
    const json::Value *kv = args.find("kind");
    std::string kind = (kv && kv->IsString()) ? kv->AsString() : std::string();
    int limit = 10;
    const json::Value *lv = args.find("limit");
    if (lv && lv->IsNumber()) limit = (int)lv->AsInt64(10);
    return docs_.Search(query, kind, limit);
}

json::Value ToolRegistry::DocsResource(const std::string &kind)
{
    std::string corpus = EnvVarA("AHK_MCP_DOCS_FILE");
    if (corpus.empty()) corpus = ExeDirA() + "\\..\\oracles\\docs\\ahk_docs.json";
    if (!docs_.Loaded() || docs_.Path() != corpus)
        docs_.Load(corpus);
    return docs_.ListKind(kind, 200);
}

} // namespace hub
