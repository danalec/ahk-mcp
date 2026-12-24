// SPDX-License-Identifier: AGPL-3.0-only
// Progressive Tool Discovery & BM25/Semantic Tool RAG index for ahk-mcp.exe.

#include "tool_index.h"
#include "../common/encoding.h"

#include <winhttp.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_set>

namespace hub {

namespace {

bool IsAlnumAscii(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool IsUpperAscii(unsigned char c)
{
    return c >= 'A' && c <= 'Z';
}

bool IsLowerAscii(unsigned char c)
{
    return c >= 'a' && c <= 'z';
}

void FlushToken(const std::string &raw, std::vector<std::string> &out)
{
    if (raw.empty())
        return;
    // Split camelCase / PascalCase inside an alphanumeric run:
    // e.g. "crashReport" -> "crash", "report"; "XMLParser" -> "xml", "parser";
    // keep digits attached ("win32", "dr0", "sha256", "v2").
    size_t start = 0;
    for (size_t i = 1; i < raw.size(); ++i)
    {
        unsigned char prev = (unsigned char)raw[i - 1];
        unsigned char cur = (unsigned char)raw[i];
        unsigned char next = (i + 1 < raw.size()) ? (unsigned char)raw[i + 1] : 0;
        bool boundary = false;
        if (IsLowerAscii(prev) && IsUpperAscii(cur))
            boundary = true;
        else if (IsUpperAscii(prev) && IsUpperAscii(cur) && next && IsLowerAscii(next))
            boundary = true;
        if (boundary)
        {
            std::string sub = enc::ToLowerAscii(raw.substr(start, i - start));
            if (!sub.empty())
                out.push_back(std::move(sub));
            start = i;
        }
    }
    std::string tail = enc::ToLowerAscii(raw.substr(start));
    if (!tail.empty())
        out.push_back(std::move(tail));
}

uint64_t Fnv1a64(uint64_t h, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; ++i)
    {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t HashString(uint64_t h, const std::string &s)
{
    h = Fnv1a64(h, s.data(), s.size());
    const char sep = '\x1f';
    return Fnv1a64(h, &sep, 1);
}

std::string BuiltinDomainTags(const std::string &name)
{
    if (name == "watchpoint_set" || name == "watchpoint_remove")
        return "hardware dr0 dr1 dr2 dr3 data breakpoint memory write watch register";
    if (name.rfind("ghydra_", 0) == 0)
        return "ghidra decompile decomp rva rebase crash xrefs disasm reverse engineering annotations";
    if (name == "run" || name == "check" || name == "probe_matrix" || name == "diff_trace")
        return "execute script validate syntax check crash fault av veh parity diverge compare";
    if (name == "profile_get" || name == "trace_control" || name == "trace_read")
        return "profile profiler hotspot coverage timing flight recorder ring win32 iat call graph";
    if (name.rfind("debug_", 0) == 0 || name.rfind("breakpoint_", 0) == 0 ||
        name == "stack_get" || name == "vars_get" || name == "var_set" ||
        name == "eval" || name == "call" || name == "symbols_list" ||
        name == "runtime_inspect" || name == "memory_read" || name == "modules_list")
        return "debug dbgp debugger breakpoint step pause stack variables evaluate inspect memory modules attach";
    if (name == "gui_render")
        return "gui window render popup dialog msgbox show hide headless";
    if (name == "artifact_query")
        return "artifact spill slice path search regex rag large output handle";
    if (name == "pipeline_run")
        return "pipeline dag workflow parallel batch preset chain orchestrate graph";
    if (name == "upstream_config" || name == "upstream_call")
        return "upstream mcp server aggregator proxy external";
    if (name == "tool_search" || name == "tool_call")
        return "rag tool search discovery invoke deferred";
    if (name == "version" || name == "oracle_config" || name == "rust_ahk_surface")
        return "version oracle checksum sha256 config dialect rust";
    if (name.rfind("uia_", 0) == 0)
        return "uia automation ui inspection window control element tree selector path highlight cursor accessibility read-only live inspect find";
    if (name == "navigate")
        return "navigate lsp thqby definition references rename hover symbols workspace source code intelligence goto language server";
    if (name == "doc_search")
        return "docs documentation search reference builtin function variable class method manual help bm25";
    if (name.rfind("library_", 0) == 0)
        return "library catalog lib import include symbols functions classes scan search dependency";
    if (name == "tool_settings")
        return "settings disable enable alias tools configuration per-tool";
    if (name == "analytics")
        return "analytics usage statistics calls success failure duration metrics journal";
    if (name.rfind("file_", 0) == 0 || name == "active_file")
        return "file view list create edit read write active editor allowlist path source";
    if (name.rfind("vscode_", 0) == 0)
        return "vscode visual studio code open problems diagnostics editor ide";
    if (name == "watch_validate")
        return "watch validate save file change monitor auto recheck onchange validation";
    return std::string();
}

void AccumulateTokens(const std::vector<std::string> &toks, double weight,
                      std::unordered_map<std::string, double> &tf, double &doc_len)
{
    for (const auto &t : toks)
    {
        tf[t] += weight;
        doc_len += weight;
    }
}

bool WildcardMatchI(const std::string &pat_low, const std::string &str_low)
{
    size_t p = 0, s = 0, star = std::string::npos, match = 0;
    while (s < str_low.size())
    {
        if (p < pat_low.size() && (pat_low[p] == '?' || pat_low[p] == str_low[s]))
        {
            ++p;
            ++s;
        }
        else if (p < pat_low.size() && pat_low[p] == '*')
        {
            star = p++;
            match = s;
        }
        else if (star != std::string::npos)
        {
            p = star + 1;
            s = ++match;
        }
        else
        {
            return false;
        }
    }
    while (p < pat_low.size() && pat_low[p] == '*')
        ++p;
    return p == pat_low.size();
}

bool CrackHttpUrl(const std::string &url, std::wstring &out_host, INTERNET_PORT &out_port,
                  std::wstring &out_path, bool &out_https)
{
    std::wstring wurl = enc::Utf8ToWide(url);
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[1024]{};
    wchar_t extra[512]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = _countof(path);
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = _countof(extra);
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc))
        return false;
    out_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    out_host = host;
    out_port = uc.nPort;
    out_path = std::wstring(path) + std::wstring(extra);
    if (out_path.empty())
        out_path = L"/";
    return !out_host.empty();
}

bool PostEmbeddings(const std::string &embed_url, const std::string &model,
                    const std::vector<std::string> &inputs, DWORD timeout_ms,
                    std::vector<std::vector<float>> &out_vecs)
{
    out_vecs.clear();
    if (embed_url.empty() || inputs.empty())
        return false;

    std::wstring host, path;
    INTERNET_PORT port = 0;
    bool is_https = false;
    if (!CrackHttpUrl(embed_url, host, port, path, is_https))
        return false;

    json::Value req = json::Value::Object();
    if (!model.empty())
        req.Set("model", json::Value::String(model));
    json::Value arr = json::Value::Array();
    for (const auto &s : inputs)
        arr.Push(json::Value::String(s));
    req.Set("input", std::move(arr));
    std::string body = json::Dump(req);

    HINTERNET hSess = WinHttpOpen(L"ahk-mcp/2.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess)
        return false;
    DWORD to = std::max<DWORD>(200, timeout_ms);
    WinHttpSetTimeouts(hSess, to, to, to, to);
    DWORD retries = 0;
    WinHttpSetOption(hSess, WINHTTP_OPTION_CONNECT_RETRIES, &retries, sizeof(retries));

    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), port, 0);
    if (!hConn)
    {
        WinHttpCloseHandle(hSess);
        return false;
    }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq)
    {
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        return false;
    }

    const wchar_t *hdrs = L"Content-Type: application/json\r\nAccept: application/json\r\nConnection: close\r\n";
    BOOL ok = WinHttpSendRequest(hReq, hdrs, (DWORD)-1L, (LPVOID)body.data(),
                                 (DWORD)body.size(), (DWORD)body.size(), 0) &&
              WinHttpReceiveResponse(hReq, nullptr);

    std::string resp_body;
    DWORD status = 0;
    if (ok)
    {
        DWORD sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (status >= 200 && status < 300)
        {
            for (;;)
            {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0)
                    break;
                std::string chunk(avail, '\0');
                DWORD got = 0;
                if (!WinHttpReadData(hReq, &chunk[0], avail, &got) || got == 0)
                    break;
                resp_body.append(chunk.data(), (size_t)got);
                if (resp_body.size() > 16 * 1024 * 1024)
                    break;
            }
        }
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);

    if (!ok || status < 200 || status >= 300 || resp_body.empty())
        return false;

    json::Value doc;
    if (!json::Parse(resp_body, doc) || !doc.IsObject())
        return false;
    const json::Value *data = doc.find("data");
    if (!data || !data->IsArray() || data->items.size() != inputs.size())
        return false;

    out_vecs.resize(inputs.size());
    for (size_t i = 0; i < data->items.size(); ++i)
    {
        const json::Value &item = data->items[i];
        size_t idx = i;
        if (const json::Value *iv = item.find("index"))
        {
            int64_t ii = iv->AsInt64((int64_t)i);
            if (ii >= 0 && (size_t)ii < inputs.size())
                idx = (size_t)ii;
        }
        const json::Value *emb = item.find("embedding");
        if (!emb || !emb->IsArray() || emb->items.empty())
            return false;
        std::vector<float> vec;
        vec.reserve(emb->items.size());
        for (const auto &v : emb->items)
        {
            if (!v.IsNumber())
                return false;
            vec.push_back((float)v.AsDouble(0.0));
        }
        out_vecs[idx] = std::move(vec);
    }
    for (const auto &v : out_vecs)
        if (v.empty())
            return false;
    return true;
}

double CosineSim(const std::vector<float> &a, const std::vector<float> &b)
{
    if (a.empty() || a.size() != b.size())
        return 0.0;
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (size_t i = 0; i < a.size(); ++i)
    {
        double x = a[i];
        double y = b[i];
        dot += x * y;
        na += x * x;
        nb += y * y;
    }
    if (na <= 0.0 || nb <= 0.0)
        return 0.0;
    return dot / (std::sqrt(na) * std::sqrt(nb));
}

} // namespace

std::vector<std::string> TokenizeForSearch(const std::string &text)
{
    std::vector<std::string> tokens;
    std::string cur;
    for (unsigned char c : text)
    {
        if (IsAlnumAscii(c))
        {
            cur.push_back((char)c);
        }
        else if (!cur.empty())
        {
            FlushToken(cur, tokens);
            cur.clear();
        }
    }
    if (!cur.empty())
        FlushToken(cur, tokens);
    return tokens;
}

void ToolIndex::Configure(const RagConfig &cfg)
{
    std::lock_guard<std::mutex> lock(mu_);
    cfg_ = cfg;
    if (cfg_.top_k <= 0)
        cfg_.top_k = 8;
    if (cfg_.timeout_ms == 0)
        cfg_.timeout_ms = 2500;
    embed_backoff_until_ms_ = 0;
}

void ToolIndex::ConfigureFromJson(const json::Value &rag_obj)
{
    if (!rag_obj.IsObject())
        return;
    RagConfig c = Config();
    if (const json::Value *v = rag_obj.find("mode"))
        if (v->IsString() && !v->AsString().empty())
            c.mode = enc::ToLowerAscii(v->AsString());
    if (const json::Value *v = rag_obj.find("embedUrl"))
    {
        if (v->IsString())
            c.embed_url = v->AsString();
    }
    else if (const json::Value *v2 = rag_obj.find("embed_url"))
    {
        if (v2->IsString())
            c.embed_url = v2->AsString();
    }
    if (const json::Value *v = rag_obj.find("embedModel"))
    {
        if (v->IsString() && !v->AsString().empty())
            c.embed_model = v->AsString();
    }
    else if (const json::Value *v2 = rag_obj.find("embed_model"))
    {
        if (v2->IsString() && !v2->AsString().empty())
            c.embed_model = v2->AsString();
    }
    if (const json::Value *v = rag_obj.find("topK"))
        c.top_k = (int)std::clamp<int64_t>(v->AsInt64(8), 1, 25);
    if (const json::Value *v = rag_obj.find("timeoutMs"))
        c.timeout_ms = (DWORD)std::max<int64_t>(200, v->AsInt64(2500));
    Configure(c);
}

RagConfig ToolIndex::Config() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return cfg_;
}

uint64_t ToolIndex::CatalogHash() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return catalog_hash_;
}

size_t ToolIndex::TotalIndexed() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return docs_.size();
}

void ToolIndex::Rebuild(std::vector<IndexedTool> tools)
{
    uint64_t h = 14695981039346656037ULL;
    for (const auto &t : tools)
    {
        h = HashString(h, t.name);
        h = HashString(h, t.source);
        h = HashString(h, t.exposure);
        h = HashString(h, t.description);
        h = HashString(h, json::Dump(t.input_schema));
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (h == catalog_hash_ && !dirty_.load() && docs_.size() == tools.size())
        return;

    docs_.clear();
    idf_.clear();
    docs_.reserve(tools.size());

    std::unordered_map<std::string, size_t> df;
    double sum_len = 0.0;

    for (auto &t : tools)
    {
        DocEntry doc;
        if (t.extra_tags.empty() && t.source == "builtin")
            t.extra_tags = BuiltinDomainTags(t.name);

        doc.name_lower = enc::ToLowerAscii(t.name);
        doc.source_lower = enc::ToLowerAscii(t.source);

        // Extract parameter names/descriptions from inputSchema if not already populated
        std::string param_desc_concat;
        if (const json::Value *props = t.input_schema.find("properties"))
        {
            if (props->IsObject())
            {
                bool fill_params = t.params.empty();
                for (const auto &m : props->members)
                {
                    if (fill_params)
                        t.params.push_back(m.first);
                    param_desc_concat += " ";
                    param_desc_concat += m.first;
                    if (const json::Value *pd = m.second.find("description"))
                    {
                        if (pd->IsString())
                        {
                            param_desc_concat += " ";
                            param_desc_concat += pd->AsString();
                        }
                    }
                }
            }
        }
        if (t.required.empty())
        {
            if (const json::Value *req = t.input_schema.find("required"))
            {
                if (req->IsArray())
                    for (const auto &r : req->items)
                        if (r.IsString())
                            t.required.push_back(r.AsString());
            }
        }

        AccumulateTokens(TokenizeForSearch(t.name), 3.0, doc.tf, doc.doc_len);
        AccumulateTokens(TokenizeForSearch(t.source + " " + t.extra_tags), 2.0, doc.tf, doc.doc_len);
        AccumulateTokens(TokenizeForSearch(t.description), 1.5, doc.tf, doc.doc_len);
        AccumulateTokens(TokenizeForSearch(param_desc_concat), 1.0, doc.tf, doc.doc_len);

        if (doc.doc_len < 1.0)
            doc.doc_len = 1.0;
        sum_len += doc.doc_len;

        doc.search_text = t.name + " [" + t.source + "] " + t.description;
        if (!t.extra_tags.empty())
            doc.search_text += " (" + t.extra_tags + ")";
        if (!param_desc_concat.empty())
            doc.search_text += param_desc_concat;

        for (const auto &kv : doc.tf)
            df[kv.first] += 1;

        doc.meta = std::move(t);
        docs_.push_back(std::move(doc));
    }

    const double n_docs = (double)std::max<size_t>(1, docs_.size());
    avg_doc_len_ = docs_.empty() ? 1.0 : (sum_len / n_docs);
    for (const auto &kv : df)
    {
        double f = (double)kv.second;
        idf_[kv.first] = std::log((n_docs - f + 0.5) / (f + 0.5) + 1.0);
    }

    if (h != catalog_hash_)
    {
        embed_cache_hash_ = 0;
        embed_cache_key_.clear();
        doc_embeddings_.clear();
    }
    catalog_hash_ = h;
    dirty_.store(false);
}

bool ToolIndex::TrySemanticRerank(const std::string &query,
                                  uint64_t snap_hash,
                                  const std::vector<DocEntry> &docs_snap,
                                  std::vector<std::vector<float>> &cached_vecs_snap,
                                  const std::vector<size_t> &candidate_indices,
                                  std::vector<double> &out_cos_scores)
{
    RagConfig cfg;
    std::string cache_key;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cfg = cfg_;
        if (cfg.embed_url.empty() || cfg.mode == "bm25" || docs_snap.empty())
            return false;
        if (embed_backoff_until_ms_ != 0 && GetTickCount64() < embed_backoff_until_ms_)
            return false;
        cache_key = cfg.embed_url + "|" + cfg.embed_model;
    }

    if (cached_vecs_snap.size() != docs_snap.size())
    {
        std::vector<std::string> catalog_texts;
        catalog_texts.reserve(docs_snap.size());
        for (const auto &d : docs_snap)
            catalog_texts.push_back(d.search_text);
        std::vector<std::vector<float>> fresh_vecs;
        if (!PostEmbeddings(cfg.embed_url, cfg.embed_model, catalog_texts, cfg.timeout_ms, fresh_vecs))
        {
            std::lock_guard<std::mutex> lock(mu_);
            embed_backoff_until_ms_ = GetTickCount64() + 15000ULL;
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        if (catalog_hash_ == snap_hash)
        {
            embed_cache_hash_ = snap_hash;
            embed_cache_key_ = cache_key;
            doc_embeddings_ = fresh_vecs;
        }
        cached_vecs_snap = std::move(fresh_vecs);
    }

    std::vector<std::vector<float>> q_vecs;
    if (!PostEmbeddings(cfg.embed_url, cfg.embed_model, {query}, cfg.timeout_ms, q_vecs) || q_vecs.empty())
    {
        std::lock_guard<std::mutex> lock(mu_);
        embed_backoff_until_ms_ = GetTickCount64() + 15000ULL;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        embed_backoff_until_ms_ = 0;
    }
    const auto &qv = q_vecs[0];

    out_cos_scores.assign(candidate_indices.size(), 0.0);
    for (size_t i = 0; i < candidate_indices.size(); ++i)
    {
        size_t idx = candidate_indices[i];
        if (idx < cached_vecs_snap.size())
            out_cos_scores[i] = CosineSim(qv, cached_vecs_snap[idx]);
    }
    return true;
}

json::Value ToolIndex::Search(const json::Value &args)
{
    std::string query = args.find("query") ? args.find("query")->AsString() : std::string();
    std::string upstream_filter = args.find("upstream") ? enc::ToLowerAscii(args.find("upstream")->AsString()) : std::string();
    bool include_schema = args.find("include_schema") ? args.find("include_schema")->AsBool(false) : false;

    int default_k = 8;
    bool can_embed = false;
    uint64_t snap_hash = 0;
    std::vector<DocEntry> docs_snap;
    std::unordered_map<std::string, double> idf_snap;
    std::vector<std::vector<float>> cached_vecs_snap;
    double avg_len_snap = 1.0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        default_k = cfg_.top_k > 0 ? cfg_.top_k : 8;
        can_embed = !cfg_.embed_url.empty() && cfg_.mode != "bm25";
        snap_hash = catalog_hash_;
        docs_snap = docs_;
        idf_snap = idf_;
        avg_len_snap = avg_doc_len_;
        std::string cache_key = cfg_.embed_url + "|" + cfg_.embed_model;
        if (can_embed && embed_cache_hash_ == catalog_hash_ && embed_cache_key_ == cache_key &&
            doc_embeddings_.size() == docs_.size())
        {
            cached_vecs_snap = doc_embeddings_;
        }
    }

    int limit = args.find("limit") ? (int)args.find("limit")->AsInt64(default_k) : default_k;
    limit = std::clamp(limit, 1, 25);

    std::string q_low = enc::ToLowerAscii(query);
    std::vector<std::string> q_tokens = TokenizeForSearch(query);
    bool has_wildcard = (q_low.find('*') != std::string::npos || q_low.find('?') != std::string::npos);

    struct Scored {
        size_t idx = 0;
        double bm25 = 0.0;
        double final_score = 0.0;
    };
    std::vector<Scored> scored;
    scored.reserve(docs_snap.size());

    const double k1 = 1.5;
    const double b = 0.75;

    for (size_t i = 0; i < docs_snap.size(); ++i)
    {
        const auto &d = docs_snap[i];
        if (!upstream_filter.empty())
        {
            if (upstream_filter == "builtin")
            {
                if (d.source_lower != "builtin")
                    continue;
            }
            else if (d.source_lower != upstream_filter &&
                     d.name_lower.rfind(upstream_filter + "__", 0) != 0)
            {
                continue;
            }
        }

        double score = 0.0;
        if (!q_low.empty())
        {
            if (d.name_lower == q_low)
                score += 20.0;
            else if (has_wildcard && WildcardMatchI(q_low, d.name_lower))
                score += 10.0;
            else if (d.name_lower.rfind(q_low, 0) == 0)
                score += 8.0;
            else if (d.name_lower.find(q_low) != std::string::npos)
                score += 3.0;
        }

        for (const auto &qt : q_tokens)
        {
            auto it_tf = d.tf.find(qt);
            if (it_tf != d.tf.end())
            {
                double idf = 0.5;
                auto it_idf = idf_snap.find(qt);
                if (it_idf != idf_snap.end())
                    idf = it_idf->second;
                double f = it_tf->second;
                double denom = f + k1 * (1.0 - b + b * (d.doc_len / avg_len_snap));
                score += idf * ((f * (k1 + 1.0)) / denom);
            }
            else if (qt.size() >= 3)
            {
                // Prefix match against indexed tokens (e.g. "decomp" -> "decompile", "watch" -> "watchpoint")
                double best_pfx = 0.0;
                for (const auto &kv : d.tf)
                {
                    if (kv.first.rfind(qt, 0) == 0)
                    {
                        double idf = 0.5;
                        auto it_idf = idf_snap.find(kv.first);
                        if (it_idf != idf_snap.end())
                            idf = it_idf->second;
                        double f = kv.second * 0.7;
                        double denom = f + k1 * (1.0 - b + b * (d.doc_len / avg_len_snap));
                        double cand = idf * ((f * (k1 + 1.0)) / denom);
                        if (cand > best_pfx)
                            best_pfx = cand;
                    }
                }
                score += best_pfx;
            }
        }

        if (q_low.empty() || score > 0.0 || can_embed)
            scored.push_back({i, score, score});
    }

    auto cmp_bm25 = [&](const Scored &a, const Scored &b) {
        if (a.bm25 != b.bm25)
            return a.bm25 > b.bm25;
        return docs_snap[a.idx].name_lower < docs_snap[b.idx].name_lower;
    };
    std::sort(scored.begin(), scored.end(), cmp_bm25);

    std::string mode_used = "bm25";
    if (can_embed && !query.empty() && !scored.empty())
    {
        double max_bm25 = scored[0].bm25;
        size_t cand_count = (max_bm25 > 0.0)
                                ? std::min<size_t>(scored.size(), std::max<size_t>((size_t)limit * 3, 24))
                                : scored.size();
        std::vector<size_t> cands;
        cands.reserve(cand_count);
        for (size_t i = 0; i < cand_count; ++i)
            cands.push_back(scored[i].idx);
        std::vector<double> cos_scores;
        if (TrySemanticRerank(query, snap_hash, docs_snap, cached_vecs_snap, cands, cos_scores))
        {
            mode_used = "hybrid";
            for (size_t i = 0; i < cand_count; ++i)
            {
                double norm_b = (max_bm25 > 0.0) ? (scored[i].bm25 / max_bm25) : 0.0;
                double norm_c = std::max(0.0, cos_scores[i]);
                scored[i].final_score = 0.4 * norm_b + 0.6 * norm_c;
            }
            scored.resize(cand_count);
            std::sort(scored.begin(), scored.end(), [&](const Scored &a, const Scored &b) {
                if (a.final_score != b.final_score)
                    return a.final_score > b.final_score;
                return docs_snap[a.idx].name_lower < docs_snap[b.idx].name_lower;
            });
        }
        else if (!q_low.empty())
        {
            scored.erase(std::remove_if(scored.begin(), scored.end(),
                                        [](const Scored &s) { return s.bm25 <= 0.0; }),
                         scored.end());
        }
    }
    else if (!q_low.empty())
    {
        scored.erase(std::remove_if(scored.begin(), scored.end(),
                                    [](const Scored &s) { return s.bm25 <= 0.0; }),
                     scored.end());
    }

    if (scored.size() > (size_t)limit)
        scored.resize((size_t)limit);

    json::Value matches = json::Value::Array();
    for (const auto &s : scored)
    {
        const IndexedTool &t = docs_snap[s.idx].meta;
        json::Value m = json::Value::Object();
        m.Set("name", json::Value::String(t.name));
        m.Set("source", json::Value::String(t.source));
        m.Set("exposure", json::Value::String(t.exposure));
        double rounded = std::round(s.final_score * 10000.0) / 10000.0;
        m.Set("score", json::Value::Double(rounded));
        m.Set("description", json::Value::String(t.description));
        if (!t.required.empty())
        {
            json::Value req = json::Value::Array();
            for (const auto &r : t.required)
                req.Push(json::Value::String(r));
            m.Set("required", std::move(req));
        }
        if (!t.params.empty())
        {
            json::Value pa = json::Value::Array();
            for (const auto &p : t.params)
                pa.Push(json::Value::String(p));
            m.Set("params", std::move(pa));
        }
        if (include_schema && t.input_schema.IsObject())
            m.Set("inputSchema", t.input_schema);
        matches.Push(std::move(m));
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("mode", json::Value::String(mode_used));
    out.Set("totalIndexed", json::Value::Int((int64_t)docs_snap.size()));
    out.Set("matches", std::move(matches));
    return out;
}

} // namespace hub
