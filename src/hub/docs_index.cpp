// SPDX-License-Identifier: Apache-2.0
// BM25 documentation search. See docs_index.h.

#include "docs_index.h"
#include "tool_index.h"
#include "../common/encoding.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <map>

namespace hub {
namespace {

bool ReadWholeFile(const std::string &path, std::string &out)
{
    HANDLE h = CreateFileW(enc::Utf8ToWide(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 64 * 1024 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    BOOL ok = ReadFile(h, &out[0], (DWORD)out.size(), &rd, nullptr);
    CloseHandle(h);
    if (ok) out.resize((size_t)rd);
    return ok != FALSE;
}

std::string StrField(const json::Value &o, const char *key)
{
    const json::Value *v = o.find(key);
    return (v && v->IsString()) ? v->AsString() : std::string();
}

void Accumulate(std::unordered_map<std::string, double> &tf, double &dl,
                const std::string &text, double weight)
{
    for (const auto &t : TokenizeForSearch(text))
    {
        tf[t] += weight;
        dl += weight;
    }
}

} // namespace

bool DocsIndex::Load(const std::string &path)
{
    std::lock_guard<std::mutex> lk(mu_);
    std::string text;
    entries_.clear();
    idf_.clear();
    loaded_ = false;
    path_ = path;
    if (!ReadWholeFile(path, text)) return false;
    json::Value root;
    if (!json::Parse(text, root) || !root.IsObject()) return false;
    const json::Value *arr = root.find("entries");
    if (!arr || !arr->IsArray()) return false;
    for (const auto &it : arr->items)
    {
        if (!it.IsObject()) continue;
        Entry e;
        e.name = StrField(it, "name");
        e.kind = StrField(it, "kind");
        e.description = StrField(it, "description");
        e.signature = StrField(it, "signature");
        e.url = StrField(it, "url");
        e.dialect = StrField(it, "dialect");
        if (e.name.empty()) continue;
        Accumulate(e.tf, e.doc_len, e.name, 3.0);
        Accumulate(e.tf, e.doc_len, e.signature, 2.0);
        Accumulate(e.tf, e.doc_len, e.kind, 1.0);
        Accumulate(e.tf, e.doc_len, e.description, 1.0);
        entries_.push_back(std::move(e));
    }
    Rebuild();
    loaded_ = true;
    return true;
}

void DocsIndex::Rebuild()
{
    std::map<std::string, double> df;
    double total = 0.0;
    for (const auto &e : entries_)
    {
        total += e.doc_len;
        for (const auto &kv : e.tf) df[kv.first] += 1.0;
    }
    double n = (double)entries_.size();
    avg_dl_ = entries_.empty() ? 1.0 : total / n;
    for (const auto &kv : df)
        idf_[kv.first] = std::log(1.0 + (n - kv.second + 0.5) / (kv.second + 0.5));
}

bool DocsIndex::Loaded() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return loaded_;
}
std::string DocsIndex::Path() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return path_;
}
size_t DocsIndex::Count() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return entries_.size();
}

json::Value DocsIndex::Search(const std::string &query, const std::string &kind, int limit)
{
    std::lock_guard<std::mutex> lk(mu_);
    json::Value out = json::Value::Object();
    if (!loaded_)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("documentation corpus not loaded"));
        out.Set("hint", json::Value::String(
            "fetch the corpus at runtime: python tools/fetch_docs.py (writes gitignored oracles/docs/ahk_docs.json), "
            "or pass corpus=<path> / set AHK_MCP_DOCS_FILE"));
        return out;
    }
    if (limit < 1) limit = 1;
    if (limit > 100) limit = 100;
    std::string kind_low = enc::ToLowerAscii(kind);
    auto qtokens = TokenizeForSearch(query);
    struct Hit { size_t idx; double score; };
    std::vector<Hit> hits;
    const double k1 = 1.5, b = 0.75;
    for (size_t i = 0; i < entries_.size(); ++i)
    {
        const Entry &e = entries_[i];
        if (!kind_low.empty() && enc::ToLowerAscii(e.kind) != kind_low) continue;
        double score = 0.0;
        for (const auto &t : qtokens)
        {
            auto ti = e.tf.find(t);
            if (ti == e.tf.end()) continue;
            auto ii = idf_.find(t);
            double idf = (ii == idf_.end()) ? 0.0 : ii->second;
            double tf = ti->second;
            score += idf * (tf * (k1 + 1.0)) / (tf + k1 * (1.0 - b + b * e.doc_len / avg_dl_));
        }
        if (score > 0.0) hits.push_back(Hit{i, score});
    }
    std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) { return a.score > b.score; });
    json::Value matches = json::Value::Array();
    for (size_t i = 0; i < hits.size() && (int)i < limit; ++i)
    {
        const Entry &e = entries_[hits[i].idx];
        json::Value m = json::Value::Object();
        m.Set("name", json::Value::String(e.name));
        m.Set("kind", json::Value::String(e.kind));
        m.Set("description", json::Value::String(e.description));
        if (!e.signature.empty()) m.Set("signature", json::Value::String(e.signature));
        if (!e.url.empty()) m.Set("url", json::Value::String(e.url));
        m.Set("dialect", json::Value::String(e.dialect.empty() ? "v2" : e.dialect));
        m.Set("score", json::Value::Double(hits[i].score));
        matches.Push(std::move(m));
    }
    out.Set("ok", json::Value::Bool(true));
    out.Set("query", json::Value::String(query));
    out.Set("total", json::Value::Int((int64_t)hits.size()));
    out.Set("matches", std::move(matches));
    return out;
}

json::Value DocsIndex::Categories()
{
    std::lock_guard<std::mutex> lk(mu_);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(loaded_));
    std::map<std::string, int> counts;
    for (const auto &e : entries_) counts[e.kind]++;
    json::Value arr = json::Value::Array();
    for (const auto &kv : counts)
    {
        json::Value o = json::Value::Object();
        o.Set("kind", json::Value::String(kv.first));
        o.Set("count", json::Value::Int(kv.second));
        arr.Push(std::move(o));
    }
    out.Set("categories", std::move(arr));
    out.Set("entries", json::Value::Int((int64_t)entries_.size()));
    return out;
}

json::Value DocsIndex::ListKind(const std::string &kind, int limit)
{
    std::lock_guard<std::mutex> lk(mu_);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(loaded_));
    if (limit < 1) limit = 1;
    if (limit > 500) limit = 500;
    std::string kind_low = enc::ToLowerAscii(kind);
    json::Value arr = json::Value::Array();
    int n = 0;
    for (const auto &e : entries_)
    {
        if (!kind_low.empty() && enc::ToLowerAscii(e.kind) != kind_low) continue;
        if (n >= limit) break;
        json::Value m = json::Value::Object();
        m.Set("name", json::Value::String(e.name));
        m.Set("kind", json::Value::String(e.kind));
        m.Set("description", json::Value::String(e.description));
        if (!e.signature.empty()) m.Set("signature", json::Value::String(e.signature));
        arr.Push(std::move(m));
        ++n;
    }
    out.Set("kind", json::Value::String(kind));
    out.Set("entries", std::move(arr));
    return out;
}

} // namespace hub
