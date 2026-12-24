// SPDX-License-Identifier: AGPL-3.0-only
// Ephemeral RAM Artifact Store (LRU bounded) & Session RAG for ahk-mcp.exe.

#include "artifact_store.h"
#include "tool_index.h"
#include "../common/encoding.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <regex>

namespace hub {

namespace {

using enc::TrimAscii;

bool IsValidArtifactId(const std::string &id)
{
    if (id.rfind("art-", 0) != 0 || id.size() < 5 || id.size() > 32)
        return false;
    for (size_t i = 4; i < id.size(); ++i)
        if (id[i] < '0' || id[i] > '9')
            return false;
    return true;
}

bool ParseSignedInt(const std::string &s, int64_t &out)
{
    if (s.empty())
        return false;
    char *endp = nullptr;
    long long v = strtoll(s.c_str(), &endp, 10);
    if (endp == s.c_str() || *endp != '\0')
        return false;
    out = (int64_t)v;
    return true;
}

std::string TruncateUtf8(const std::string &s, size_t max_bytes)
{
    if (s.size() <= max_bytes)
        return s;
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80)
        --cut;
    return s.substr(0, cut) + "...";
}

size_t CountLines(const std::string &s)
{
    if (s.empty())
        return 0;
    size_t n = 1;
    for (char c : s)
        if (c == '\n')
            ++n;
    return n;
}

std::vector<std::string> SplitLines(const std::string &s)
{
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= s.size())
    {
        size_t nl = s.find('\n', pos);
        if (nl == std::string::npos)
        {
            std::string tail = s.substr(pos);
            if (!tail.empty() && tail.back() == '\r')
                tail.pop_back();
            if (!tail.empty() || lines.empty())
                lines.push_back(std::move(tail));
            break;
        }
        std::string line = s.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(std::move(line));
        pos = nl + 1;
        if (pos == s.size())
            break;
    }
    return lines;
}

std::string ValueToSearchString(const json::Value &v)
{
    if (v.IsString())
        return v.AsString();
    return json::Dump(v);
}

bool ContainsCaseInsensitive(const std::string &haystack, const std::string &needle_low)
{
    if (needle_low.empty())
        return true;
    std::string h_low = enc::ToLowerAscii(haystack);
    return h_low.find(needle_low) != std::string::npos;
}

const char *JsonTypeName(const json::Value &v)
{
    switch (v.type)
    {
    case json::Value::Type::Null: return "null";
    case json::Value::Type::Bool: return "boolean";
    case json::Value::Type::Number: return "number";
    case json::Value::Type::String: return "string";
    case json::Value::Type::Array: return "array";
    case json::Value::Type::Object: return "object";
    }
    return "unknown";
}

const json::Value *FindPrimaryArray(const json::Value &payload, std::string &out_path)
{
    if (payload.IsArray())
    {
        out_path.clear();
        return &payload;
    }
    if (!payload.IsObject())
        return nullptr;

    static const char *kKeys[] = {"events", "results", "items", "hotspots", "callHotspots", "matches", "modules", "symbols"};
    for (const char *k : kKeys)
    {
        if (const json::Value *v = payload.find(k))
        {
            if (v->IsArray())
            {
                out_path = k;
                return v;
            }
        }
    }
    if (const json::Value *tr = payload.find("trace"))
    {
        if (const json::Value *ev = tr->find("events"))
        {
            if (ev->IsArray())
            {
                out_path = "trace.events";
                return ev;
            }
        }
    }
    if (const json::Value *jv = payload.find("json"))
    {
        if (jv->IsArray())
        {
            out_path = "json";
            return jv;
        }
        if (jv->IsObject())
        {
            for (const char *k : kKeys)
            {
                if (const json::Value *sub = jv->find(k))
                {
                    if (sub->IsArray())
                    {
                        out_path = std::string("json.") + k;
                        return sub;
                    }
                }
            }
        }
    }
    // Fallback: largest non-envelope array member at top level
    const json::Value *best = nullptr;
    for (const auto &m : payload.members)
    {
        if (m.first == "content")
            continue;
        if (m.second.IsArray() && (!best || m.second.items.size() > best->items.size()))
        {
            best = &m.second;
            out_path = m.first;
        }
    }
    return best;
}

const json::Value *FindPrimaryText(const json::Value &payload, std::string &out_path)
{
    if (payload.IsString())
    {
        out_path.clear();
        return &payload;
    }
    if (!payload.IsObject())
        return nullptr;

    static const char *kTextKeys[] = {"output", "text", "decompiled", "raw_stderr", "stderr", "message"};
    for (const char *k : kTextKeys)
    {
        if (const json::Value *v = payload.find(k))
        {
            if (v->IsString() && !v->AsString().empty())
            {
                out_path = k;
                return v;
            }
        }
    }
    const json::Value *best = nullptr;
    for (const auto &m : payload.members)
    {
        if (m.second.IsString() && (!best || m.second.AsString().size() > best->AsString().size()))
        {
            best = &m.second;
            out_path = m.first;
        }
    }
    return best;
}

json::Value ComputeStats(const json::Value &payload, size_t total_bytes)
{
    json::Value st = json::Value::Object();
    st.Set("type", json::Value::String(JsonTypeName(payload)));
    st.Set("totalBytes", json::Value::Int((int64_t)total_bytes));

    if (payload.IsObject())
    {
        json::Value top_keys = json::Value::Array();
        json::Value arr_lens = json::Value::Object();
        for (const auto &m : payload.members)
        {
            top_keys.Push(json::Value::String(m.first));
            if (m.second.IsArray())
                arr_lens.Set(m.first, json::Value::Int((int64_t)m.second.items.size()));
            else if (m.second.IsObject())
            {
                for (const auto &sub : m.second.members)
                {
                    if (sub.second.IsArray())
                        arr_lens.Set(m.first + "." + sub.first, json::Value::Int((int64_t)sub.second.items.size()));
                }
            }
        }
        st.Set("topKeys", std::move(top_keys));
        if (!arr_lens.members.empty())
            st.Set("arrayLengths", std::move(arr_lens));

        std::string arr_path;
        if (const json::Value *pa = FindPrimaryArray(payload, arr_path))
        {
            st.Set("primaryArrayPath", json::Value::String(arr_path));
            st.Set("eventCount", json::Value::Int((int64_t)pa->items.size()));
        }

        std::string txt_path;
        if (const json::Value *pt = FindPrimaryText(payload, txt_path))
        {
            st.Set("primaryTextPath", json::Value::String(txt_path));
            st.Set("textBytes", json::Value::Int((int64_t)pt->AsString().size()));
            st.Set("lineCount", json::Value::Int((int64_t)CountLines(pt->AsString())));
        }
    }
    else if (payload.IsArray())
    {
        st.Set("eventCount", json::Value::Int((int64_t)payload.items.size()));
    }
    else if (payload.IsString())
    {
        st.Set("textBytes", json::Value::Int((int64_t)payload.AsString().size()));
        st.Set("lineCount", json::Value::Int((int64_t)CountLines(payload.AsString())));
    }
    return st;
}

json::Value CompactPreviewItem(const json::Value &v)
{
    std::string dumped = json::Dump(v);
    if (dumped.size() <= 240)
        return v;
    if (v.IsString())
        return json::Value::String(TruncateUtf8(v.AsString(), 200));
    if (v.IsObject())
    {
        json::Value o = json::Value::Object();
        int count = 0;
        for (const auto &m : v.members)
        {
            if (count >= 6)
                break;
            if (m.second.IsString())
                o.Set(m.first, json::Value::String(TruncateUtf8(m.second.AsString(), 120)));
            else if (m.second.IsNumber() || m.second.IsBool() || m.second.IsNull())
                o.Set(m.first, m.second);
            else if (m.second.IsArray())
                o.Set(m.first, json::Value::String("<array len=" + std::to_string(m.second.items.size()) + ">"));
            else
                o.Set(m.first, json::Value::String("<object>"));
            ++count;
        }
        return o;
    }
    return json::Value::String(TruncateUtf8(dumped, 200));
}

json::Value ComputeSummary(const json::Value &payload)
{
    json::Value sum = json::Value::Object();
    if (payload.IsObject())
    {
        for (const auto &m : payload.members)
        {
            if (m.second.IsBool() || m.second.IsNumber())
                sum.Set(m.first, m.second);
            else if (m.second.IsString() && m.second.AsString().size() <= 160)
                sum.Set(m.first, m.second);
        }
    }

    std::string arr_path;
    if (const json::Value *pa = FindPrimaryArray(payload, arr_path))
    {
        const size_t n = pa->items.size();
        const size_t kHead = 3;
        json::Value head = json::Value::Array();
        for (size_t i = 0; i < std::min(n, kHead); ++i)
            head.Push(CompactPreviewItem(pa->items[i]));
        sum.Set("head", std::move(head));

        json::Value tail = json::Value::Array();
        size_t tail_start = n > kHead ? std::max(kHead, n - kHead) : n;
        for (size_t i = tail_start; i < n; ++i)
            tail.Push(CompactPreviewItem(pa->items[i]));
        sum.Set("tail", std::move(tail));
        return sum;
    }

    std::string txt_path;
    if (const json::Value *pt = FindPrimaryText(payload, txt_path))
    {
        const std::string &s = pt->AsString();
        sum.Set("headText", json::Value::String(TruncateUtf8(s, 256)));
        if (s.size() > 256)
        {
            size_t start = s.size() - std::min<size_t>(256, s.size());
            while (start < s.size() && ((unsigned char)s[start] & 0xC0) == 0x80)
                ++start;
            sum.Set("tailText", json::Value::String("..." + s.substr(start)));
        }
    }
    return sum;
}

bool CreateDirectoriesRecursiveW(const std::wstring &dir)
{
    if (dir.empty())
        return false;
    DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
        return true;
    size_t pos = 0;
    if (dir.size() >= 2 && dir[1] == L':')
        pos = 2;
    else if (dir.size() >= 2 && dir[0] == L'\\' && dir[1] == L'\\')
        pos = 2;
    while (pos < dir.size())
    {
        size_t sep = dir.find_first_of(L"\\/", pos + 1);
        std::wstring sub = (sep == std::wstring::npos) ? dir : dir.substr(0, sep);
        if (!sub.empty() && sub.back() != L':')
        {
            DWORD a = GetFileAttributesW(sub.c_str());
            if (a == INVALID_FILE_ATTRIBUTES)
            {
                if (!CreateDirectoryW(sub.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
                    return false;
            }
        }
        if (sep == std::wstring::npos)
            break;
        pos = sep;
    }
    attr = GetFileAttributesW(dir.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool WriteAllBytesW(const std::wstring &path, const std::string &data)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    size_t total = 0;
    while (total < data.size())
    {
        DWORD chunk = (DWORD)std::min<size_t>(data.size() - total, 1024 * 1024);
        DWORD wrote = 0;
        if (!WriteFile(h, data.data() + total, chunk, &wrote, nullptr) || wrote == 0)
        {
            CloseHandle(h);
            return false;
        }
        total += wrote;
    }
    FlushFileBuffers(h);
    CloseHandle(h);
    return true;
}

bool ReadAllBytesW(const std::wstring &path, std::string &out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 64 * 1024 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    size_t off = 0;
    while (off < out.size())
    {
        DWORD chunk = (DWORD)std::min<size_t>(out.size() - off, 1024 * 1024);
        DWORD rd = 0;
        if (!ReadFile(h, &out[off], chunk, &rd, nullptr) || rd == 0)
            break;
        off += rd;
    }
    out.resize(off);
    CloseHandle(h);
    return true;
}

} // namespace

bool ResolveJsonPath(const json::Value &root, const std::string &path,
                     json::Value &out_val, std::string &out_err)
{
    std::string p = TrimAscii(path);
    if (p.empty())
    {
        out_val = root;
        return true;
    }

    const json::Value *cur = &root;
    size_t i = 0;
    while (i < p.size())
    {
        if (p[i] == '.')
        {
            ++i;
            continue;
        }
        if (p[i] == '[')
        {
            size_t close = p.find(']', i + 1);
            if (close == std::string::npos)
            {
                out_err = "unclosed '[' in path '" + path + "'";
                return false;
            }
            std::string inner = TrimAscii(p.substr(i + 1, close - i - 1));
            i = close + 1;

            if (!cur->IsArray())
            {
                out_err = "cannot index non-array at '[" + inner + "]' in path '" + path + "'";
                return false;
            }
            const int64_t n = (int64_t)cur->items.size();

            // Check slice range: a..b, a..=b, or a:b
            size_t sep = inner.find("..");
            size_t sep_len = 2;
            bool inclusive = false;
            if (sep != std::string::npos)
            {
                if (sep + 2 < inner.size() && inner[sep + 2] == '=')
                {
                    sep_len = 3;
                    inclusive = true;
                }
            }
            else
            {
                sep = inner.find(':');
                sep_len = 1;
            }

            if (sep != std::string::npos)
            {
                std::string sa = TrimAscii(inner.substr(0, sep));
                std::string sb = TrimAscii(inner.substr(sep + sep_len));
                int64_t start = 0;
                int64_t end = n;
                if (!sa.empty())
                {
                    if (!ParseSignedInt(sa, start))
                    {
                        out_err = "invalid slice start '" + sa + "' in path '" + path + "'";
                        return false;
                    }
                    if (start < 0)
                        start += n;
                }
                if (!sb.empty())
                {
                    if (!ParseSignedInt(sb, end))
                    {
                        out_err = "invalid slice end '" + sb + "' in path '" + path + "'";
                        return false;
                    }
                    if (end < 0)
                        end += n;
                    if (inclusive)
                        end += 1;
                }
                start = std::clamp<int64_t>(start, 0, n);
                end = std::clamp<int64_t>(end, start, n);

                json::Value sliced = json::Value::Array();
                for (int64_t k = start; k < end; ++k)
                    sliced.Push(cur->items[(size_t)k]);

                if (i >= p.size())
                {
                    out_val = std::move(sliced);
                    return true;
                }
                // Recurse on sliced array if path continues
                return ResolveJsonPath(sliced, p.substr(i), out_val, out_err);
            }

            int64_t idx = 0;
            if (!ParseSignedInt(inner, idx))
            {
                out_err = "invalid array index '" + inner + "' in path '" + path + "'";
                return false;
            }
            if (idx < 0)
                idx += n;
            if (idx < 0 || idx >= n)
            {
                out_err = "array index out of bounds at '[" + inner + "]' (len=" + std::to_string(n) + ")";
                return false;
            }
            cur = &cur->items[(size_t)idx];
        }
        else
        {
            size_t end = i;
            while (end < p.size() && p[end] != '.' && p[end] != '[')
                ++end;
            std::string key = p.substr(i, end - i);
            i = end;
            if (!cur->IsObject())
            {
                out_err = "cannot access property '" + key + "' on " + JsonTypeName(*cur);
                return false;
            }
            const json::Value *next = cur->find(key.c_str());
            if (!next)
            {
                out_err = "key '" + key + "' not found in path '" + path + "'";
                return false;
            }
            cur = next;
        }
    }

    out_val = *cur;
    return true;
}

json::Value BuildUpstreamArtifactPayload(const std::string &tool_name, const json::Value &raw_mcp_result)
{
    if (!raw_mcp_result.IsObject())
        return raw_mcp_result;

    bool is_error = raw_mcp_result.find("isError") && raw_mcp_result.find("isError")->AsBool(false);
    std::string text;
    if (const json::Value *cv = raw_mcp_result.find("content"))
    {
        if (cv->IsArray())
        {
            for (const auto &item : cv->items)
            {
                const json::Value *ty = item.find("type");
                const json::Value *tx = item.find("text");
                if (ty && ty->AsString() == "text" && tx)
                {
                    if (!text.empty())
                        text += "\n";
                    text += tx->AsString();
                }
            }
        }
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(!is_error));
    out.Set("tool", json::Value::String(tool_name));
    if (is_error)
        out.Set("isError", json::Value::Bool(true));
    if (!text.empty())
    {
        out.Set("text", json::Value::String(text));
        json::Value parsed;
        if (json::Parse(text, parsed) && (parsed.IsObject() || parsed.IsArray()))
            out.Set("json", std::move(parsed));
    }
    if (const json::Value *sc = raw_mcp_result.find("structuredContent"))
        out.Set("structuredContent", *sc);
    if (const json::Value *cv = raw_mcp_result.find("content"))
        out.Set("content", *cv);
    return out;
}

void ArtifactStore::Configure(const ArtifactConfig &cfg)
{
    std::lock_guard<std::mutex> lock(mu_);
    cfg_ = cfg;
    if (cfg_.max_total_bytes == 0)
        cfg_.max_total_bytes = 64ULL * 1024 * 1024;
    std::wstring scan_dir = cfg_.persist_dir;
    if (scan_dir.empty())
    {
        wchar_t tmp[MAX_PATH];
        DWORD n = GetTempPathW(_countof(tmp), tmp);
        if (n > 0 && n < _countof(tmp))
            scan_dir = std::wstring(tmp, n) + L"ahk-mcp-artifacts";
    }
    if (!scan_dir.empty())
    {
        std::wstring sep = (scan_dir.back() == L'\\' || scan_dir.back() == L'/') ? L"" : L"\\";
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((scan_dir + sep + L"art-*.json").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    continue;
                std::string fn = enc::WideToUtf8(fd.cFileName);
                if (fn.size() > 9 && fn.rfind("art-", 0) == 0)
                {
                    size_t dot = fn.rfind('.');
                    if (dot != std::string::npos && dot > 4)
                    {
                        uint64_t val = strtoull(fn.substr(4, dot - 4).c_str(), nullptr, 10);
                        if (val > next_seq_)
                            next_seq_ = val;
                    }
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
    }
    EvictIfNeededLocked();
}

void ArtifactStore::ConfigureFromJson(const json::Value &artifacts_obj, bool compact_profile)
{
    ArtifactConfig cfg = Config();
    if (artifacts_obj.IsObject())
    {
        if (const json::Value *v = artifacts_obj.find("maxInlineBytes"))
            cfg.max_inline_bytes = (size_t)std::max<int64_t>(0, v->AsInt64(12288));
        else if (const json::Value *v2 = artifacts_obj.find("max_inline_bytes"))
            cfg.max_inline_bytes = (size_t)std::max<int64_t>(0, v2->AsInt64(12288));
        else
            cfg.max_inline_bytes = 12288;

        if (const json::Value *v = artifacts_obj.find("maxTotalBytes"))
            cfg.max_total_bytes = (size_t)std::max<int64_t>(1024, v->AsInt64(67108864));
        else if (const json::Value *v2 = artifacts_obj.find("max_total_bytes"))
            cfg.max_total_bytes = (size_t)std::max<int64_t>(1024, v2->AsInt64(67108864));

        if (const json::Value *v = artifacts_obj.find("dir"))
            cfg.persist_dir = enc::Utf8ToWide(v->AsString());
        else if (const json::Value *v2 = artifacts_obj.find("artifactsDir"))
            cfg.persist_dir = enc::Utf8ToWide(v2->AsString());
    }
    else if (compact_profile)
    {
        cfg.max_inline_bytes = 12288;
    }
    Configure(cfg);
}

ArtifactConfig ArtifactStore::Config() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return cfg_;
}

bool ArtifactStore::ShouldSpill(const std::string &tool_name, size_t serialized_bytes) const
{
    if (tool_name == "artifact_query" || tool_name == "tool_search")
        return false;
    std::lock_guard<std::mutex> lock(mu_);
    return cfg_.max_inline_bytes > 0 && serialized_bytes > cfg_.max_inline_bytes;
}

bool ArtifactStore::EnsurePersistDir(const std::wstring &dir) const
{
    return CreateDirectoriesRecursiveW(dir);
}

bool ArtifactStore::WriteArtifactFile(const std::wstring &dir, const Entry &e, std::string &out_path) const
{
    if (dir.empty() || !EnsurePersistDir(dir))
        return false;
    std::wstring sep = (dir.back() == L'\\' || dir.back() == L'/') ? L"" : L"\\";
    std::wstring wpath = dir + sep + enc::Utf8ToWide(e.id) + L".json";
    json::Value doc = json::Value::Object();
    doc.Set("id", json::Value::String(e.id));
    doc.Set("tool", json::Value::String(e.tool));
    doc.Set("createdMs", json::Value::Int((int64_t)e.created_ms));
    doc.Set("bytes", json::Value::Int((int64_t)e.bytes));
    doc.Set("payload", e.payload);
    if (!WriteAllBytesW(wpath, json::Dump(doc)))
        return false;
    out_path = enc::WideToUtf8(wpath);
    return true;
}

bool ArtifactStore::TryLoadFromDiskLocked(const std::string &id, Entry &out_entry) const
{
    if (!IsValidArtifactId(id))
        return false;
    std::wstring dir = cfg_.persist_dir;
    if (dir.empty())
    {
        wchar_t tmp[MAX_PATH];
        DWORD n = GetTempPathW(_countof(tmp), tmp);
        if (n > 0 && n < _countof(tmp))
            dir = std::wstring(tmp, n) + L"ahk-mcp-artifacts";
    }
    if (dir.empty())
        return false;
    std::wstring sep = (dir.back() == L'\\' || dir.back() == L'/') ? L"" : L"\\";
    std::wstring wpath = dir + sep + enc::Utf8ToWide(id) + L".json";
    std::string raw;
    if (!ReadAllBytesW(wpath, raw))
        return false;
    json::Value doc;
    if (!json::Parse(raw, doc) || !doc.IsObject())
        return false;
    const json::Value *pv = doc.find("payload");
    if (!pv)
        return false;
    out_entry.id = id;
    out_entry.tool = doc.find("tool") ? doc.find("tool")->AsString() : std::string();
    int64_t cm = doc.find("createdMs") ? doc.find("createdMs")->AsInt64(0) : 0;
    out_entry.created_ms = (uint64_t)std::max<int64_t>(0, cm);
    out_entry.payload = *pv;
    int64_t bv = doc.find("bytes") ? doc.find("bytes")->AsInt64((int64_t)raw.size()) : (int64_t)raw.size();
    out_entry.bytes = (size_t)std::max<int64_t>(0, bv);
    out_entry.persisted_path = enc::WideToUtf8(wpath);
    return true;
}

void ArtifactStore::EvictIfNeededLocked()
{
    while (cfg_.max_total_bytes > 0 && total_bytes_ > cfg_.max_total_bytes && lru_.size() > 1)
    {
        std::string victim_id = lru_.back();
        lru_.pop_back();
        auto it = map_.find(victim_id);
        if (it != map_.end())
        {
            if (total_bytes_ >= it->second.bytes)
                total_bytes_ -= it->second.bytes;
            else
                total_bytes_ = 0;
            map_.erase(it);
            ++evictions_;
        }
    }
}

std::string ArtifactStore::PutLocked(const std::string &tool_name, json::Value payload,
                                     size_t serialized_bytes, bool persist,
                                     std::string *out_persisted_path)
{
    uint64_t seq = ++next_seq_;
    char buf[32];
    snprintf(buf, sizeof(buf), "art-%04llu", (unsigned long long)seq);
    std::string id(buf);

    size_t sz = serialized_bytes ? serialized_bytes : json::Dump(payload).size();

    Entry e;
    e.id = id;
    e.tool = tool_name;
    e.payload = std::move(payload);
    e.bytes = sz;
    e.created_ms = GetTickCount64();

    if (persist || !cfg_.persist_dir.empty())
    {
        std::wstring dir = cfg_.persist_dir;
        if (dir.empty())
        {
            wchar_t tmp[MAX_PATH];
            DWORD n = GetTempPathW(_countof(tmp), tmp);
            if (n > 0 && n < _countof(tmp))
                dir = std::wstring(tmp, n) + L"ahk-mcp-artifacts";
        }
        std::string ppath;
        if (WriteArtifactFile(dir, e, ppath))
        {
            e.persisted_path = ppath;
            if (out_persisted_path)
                *out_persisted_path = ppath;
        }
    }

    lru_.push_front(id);
    e.lru_it = lru_.begin();
    total_bytes_ += e.bytes;
    map_.emplace(id, std::move(e));
    EvictIfNeededLocked();
    return id;
}

std::string ArtifactStore::Put(const std::string &tool_name, json::Value payload,
                               size_t serialized_bytes, bool persist,
                               std::string *out_persisted_path)
{
    std::lock_guard<std::mutex> lock(mu_);
    return PutLocked(tool_name, std::move(payload), serialized_bytes, persist, out_persisted_path);
}

bool ArtifactStore::MaybeSpill(const std::string &tool_name, const json::Value &payload,
                               const std::string &serialized_json, bool force_inline,
                               json::Value &out_envelope)
{
    if (force_inline || tool_name == "artifact_query" || tool_name == "tool_search")
        return false;

    std::string id;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (cfg_.max_inline_bytes == 0 || serialized_json.size() <= cfg_.max_inline_bytes)
            return false;
        id = PutLocked(tool_name, payload, serialized_json.size(), false, nullptr);
    }

    json::Value env = json::Value::Object();
    env.Set("ok", json::Value::Bool(true));
    env.Set("spilled", json::Value::Bool(true));
    env.Set("artifactId", json::Value::String(id));
    env.Set("tool", json::Value::String(tool_name));
    env.Set("totalBytes", json::Value::Int((int64_t)serialized_json.size()));
    if (const json::Value *ie = payload.find("isError"))
        if (ie->AsBool(false))
            env.Set("isError", json::Value::Bool(true));
    env.Set("stats", ComputeStats(payload, serialized_json.size()));
    env.Set("summary", ComputeSummary(payload));
    env.Set("hint", json::Value::String("Use artifact_query(id='" + id + "', mode='search'|'slice'|'path') to inspect details."));
    out_envelope = std::move(env);
    return true;
}

bool ArtifactStore::Get(const std::string &id, json::Value &out_payload, std::string *out_tool)
{
    std::lock_guard<std::mutex> lock(mu_);
    auto it = map_.find(id);
    if (it != map_.end())
    {
        lru_.splice(lru_.begin(), lru_, it->second.lru_it);
        out_payload = it->second.payload;
        if (out_tool)
            *out_tool = it->second.tool;
        return true;
    }

    Entry disk_entry;
    if (TryLoadFromDiskLocked(id, disk_entry))
    {
        lru_.push_front(id);
        disk_entry.lru_it = lru_.begin();
        total_bytes_ += disk_entry.bytes;
        out_payload = disk_entry.payload;
        if (out_tool)
            *out_tool = disk_entry.tool;
        map_.emplace(id, std::move(disk_entry));
        EvictIfNeededLocked();
        return true;
    }
    return false;
}

bool ArtifactStore::Remove(const std::string &id)
{
    std::lock_guard<std::mutex> lock(mu_);
    auto it = map_.find(id);
    if (it == map_.end())
        return false;
    lru_.erase(it->second.lru_it);
    if (total_bytes_ >= it->second.bytes)
        total_bytes_ -= it->second.bytes;
    else
        total_bytes_ = 0;
    map_.erase(it);
    return true;
}

json::Value ArtifactStore::Query(const json::Value &args)
{
    auto err_json = [](const std::string &msg) {
        json::Value o = json::Value::Object();
        o.Set("ok", json::Value::Bool(false));
        o.Set("error", json::Value::String(msg));
        return o;
    };

    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : std::string();
    std::string id = args.find("id") ? args.find("id")->AsString() : std::string();
    bool want_list = (args.find("list") && args.find("list")->AsBool(false)) ||
                     action == "list" || id == "list" || (id.empty() && action.empty());

    if (want_list)
    {
        std::lock_guard<std::mutex> lock(mu_);
        json::Value arr = json::Value::Array();
        for (const auto &aid : lru_)
        {
            auto it = map_.find(aid);
            if (it == map_.end())
                continue;
            const Entry &e = it->second;
            json::Value item = json::Value::Object();
            item.Set("id", json::Value::String(e.id));
            item.Set("tool", json::Value::String(e.tool));
            item.Set("bytes", json::Value::Int((int64_t)e.bytes));
            item.Set("createdMs", json::Value::Int((int64_t)e.created_ms));
            if (!e.persisted_path.empty())
                item.Set("persistedPath", json::Value::String(e.persisted_path));
            arr.Push(std::move(item));
        }
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("count", json::Value::Int((int64_t)map_.size()));
        out.Set("totalBytes", json::Value::Int((int64_t)total_bytes_));
        out.Set("maxTotalBytes", json::Value::Int((int64_t)cfg_.max_total_bytes));
        out.Set("maxInlineBytes", json::Value::Int((int64_t)cfg_.max_inline_bytes));
        out.Set("evictions", json::Value::Int((int64_t)evictions_));
        out.Set("artifacts", std::move(arr));
        return out;
    }

    if (id.empty())
        return err_json("'id' is required");

    if (action == "delete" || action == "remove")
    {
        if (!Remove(id))
            return err_json("unknown artifact '" + id + "'");
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("deleted", json::Value::String(id));
        return out;
    }

    json::Value payload;
    std::string tool_name;
    size_t entry_bytes = 0;
    std::string persisted_path;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = map_.find(id);
        if (it == map_.end())
        {
            Entry disk_entry;
            if (!TryLoadFromDiskLocked(id, disk_entry))
                return err_json("artifact not found (expired or invalid id): " + id);
            lru_.push_front(id);
            disk_entry.lru_it = lru_.begin();
            total_bytes_ += disk_entry.bytes;
            it = map_.emplace(id, std::move(disk_entry)).first;
            EvictIfNeededLocked();
            it = map_.find(id);
            if (it == map_.end())
                return err_json("artifact evicted immediately due to memory cap: " + id);
        }
        else
        {
            lru_.splice(lru_.begin(), lru_, it->second.lru_it);
        }

        if (args.find("persist") && args.find("persist")->AsBool(false) && it->second.persisted_path.empty())
        {
            std::wstring dir = cfg_.persist_dir;
            if (dir.empty())
            {
                wchar_t tmp[MAX_PATH];
                DWORD n = GetTempPathW(_countof(tmp), tmp);
                if (n > 0 && n < _countof(tmp))
                    dir = std::wstring(tmp, n) + L"ahk-mcp-artifacts";
            }
            std::string ppath;
            if (WriteArtifactFile(dir, it->second, ppath))
                it->second.persisted_path = std::move(ppath);
        }

        payload = it->second.payload;
        tool_name = it->second.tool;
        entry_bytes = it->second.bytes;
        persisted_path = it->second.persisted_path;
    }

    std::string mode = args.find("mode") ? enc::ToLowerAscii(args.find("mode")->AsString()) : std::string();
    std::string path = args.find("path") ? args.find("path")->AsString() : std::string();
    std::string query = args.find("query") ? args.find("query")->AsString() : std::string();
    if (mode.empty())
    {
        if (!query.empty())
            mode = "search";
        else if (args.find("offset") || args.find("limit"))
            mode = "slice";
        else if (!path.empty())
            mode = "path";
        else
            mode = "stats";
    }

    if (mode == "stats")
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("id", json::Value::String(id));
        out.Set("mode", json::Value::String("stats"));
        out.Set("tool", json::Value::String(tool_name));
        out.Set("bytes", json::Value::Int((int64_t)entry_bytes));
        if (!persisted_path.empty())
            out.Set("persistedPath", json::Value::String(persisted_path));
        out.Set("stats", ComputeStats(payload, entry_bytes));
        return out;
    }

    if (mode == "path")
    {
        json::Value resolved;
        std::string rerr;
        if (!ResolveJsonPath(payload, path, resolved, rerr))
        {
            json::Value out = err_json(rerr);
            out.Set("id", json::Value::String(id));
            out.Set("mode", json::Value::String("path"));
            out.Set("path", json::Value::String(path));
            out.Set("found", json::Value::Bool(false));
            return out;
        }
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("id", json::Value::String(id));
        out.Set("mode", json::Value::String("path"));
        out.Set("path", json::Value::String(path));
        out.Set("found", json::Value::Bool(true));
        out.Set("value", std::move(resolved));
        return out;
    }

    if (mode == "slice")
    {
        json::Value target = payload;
        std::string effective_path = path;
        if (!path.empty())
        {
            std::string rerr;
            if (!ResolveJsonPath(payload, path, target, rerr))
                return err_json(rerr);
        }
        else
        {
            std::string arr_p, txt_p;
            const json::Value *pa = FindPrimaryArray(payload, arr_p);
            const json::Value *pt = FindPrimaryText(payload, txt_p);
            if (pa && (!pt || pa->items.size() > 1 || CountLines(pt->AsString()) <= 1))
            {
                effective_path = arr_p;
                target = *pa;
            }
            else if (pt)
            {
                effective_path = txt_p;
                target = *pt;
            }
        }

        int64_t offset = args.find("offset") ? std::max<int64_t>(0, args.find("offset")->AsInt64(0)) : 0;
        int64_t limit = args.find("limit") ? std::clamp<int64_t>(args.find("limit")->AsInt64(50), 1, 500) : 50;

        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("id", json::Value::String(id));
        out.Set("mode", json::Value::String("slice"));
        if (!effective_path.empty())
            out.Set("path", json::Value::String(effective_path));
        out.Set("offset", json::Value::Int(offset));
        out.Set("limit", json::Value::Int(limit));

        if (target.IsArray())
        {
            int64_t total = (int64_t)target.items.size();
            int64_t start = std::min(offset, total);
            int64_t end = std::min(start + limit, total);
            json::Value items = json::Value::Array();
            for (int64_t i = start; i < end; ++i)
                items.Push(target.items[(size_t)i]);
            out.Set("kind", json::Value::String("array"));
            out.Set("total", json::Value::Int(total));
            out.Set("returned", json::Value::Int(end - start));
            out.Set("hasMore", json::Value::Bool(end < total));
            out.Set("items", std::move(items));
            return out;
        }
        if (target.IsString())
        {
            std::vector<std::string> lines = SplitLines(target.AsString());
            int64_t total = (int64_t)lines.size();
            int64_t start = std::min(offset, total);
            int64_t end = std::min(start + limit, total);
            json::Value larr = json::Value::Array();
            for (int64_t i = start; i < end; ++i)
                larr.Push(json::Value::String(lines[(size_t)i]));
            out.Set("kind", json::Value::String("text"));
            out.Set("total", json::Value::Int(total));
            out.Set("returned", json::Value::Int(end - start));
            out.Set("hasMore", json::Value::Bool(end < total));
            out.Set("lines", std::move(larr));
            return out;
        }
        if (target.IsObject())
        {
            int64_t total = (int64_t)target.members.size();
            int64_t start = std::min(offset, total);
            int64_t end = std::min(start + limit, total);
            json::Value entries = json::Value::Array();
            for (int64_t i = start; i < end; ++i)
            {
                json::Value e = json::Value::Object();
                e.Set("key", json::Value::String(target.members[(size_t)i].first));
                e.Set("value", target.members[(size_t)i].second);
                entries.Push(std::move(e));
            }
            out.Set("kind", json::Value::String("object"));
            out.Set("total", json::Value::Int(total));
            out.Set("returned", json::Value::Int(end - start));
            out.Set("hasMore", json::Value::Bool(end < total));
            out.Set("entries", std::move(entries));
            return out;
        }
        out.Set("kind", json::Value::String(JsonTypeName(target)));
        out.Set("total", json::Value::Int(1));
        out.Set("returned", json::Value::Int(1));
        out.Set("hasMore", json::Value::Bool(false));
        out.Set("value", std::move(target));
        return out;
    }

    if (mode == "search")
    {
        if (query.empty())
            return err_json("'query' is required for mode='search'");
        bool use_regex = args.find("regex") && args.find("regex")->AsBool(false);
        int limit = args.find("limit") ? (int)std::clamp<int64_t>(args.find("limit")->AsInt64(20), 1, 200) : 20;
        int ctx = args.find("context") ? (int)std::clamp<int64_t>(args.find("context")->AsInt64(1), 0, 5) : 1;

        std::regex re;
        if (use_regex)
        {
            if (query.size() > 512)
                return err_json("regex pattern exceeds 512 chars");
            try
            {
                re.assign(query, std::regex::ECMAScript | std::regex::icase);
            }
            catch (const std::regex_error &e)
            {
                return err_json(std::string("invalid regex: ") + e.what());
            }
        }

        json::Value scope = payload;
        std::string scope_prefix;
        if (!path.empty())
        {
            std::string rerr;
            if (!ResolveJsonPath(payload, path, scope, rerr))
                return err_json(rerr);
            scope_prefix = path;
        }

        struct SearchUnit {
            size_t index = 0;
            std::string unit_path;
            std::string text;
            json::Value value;
            std::unordered_map<std::string, double> tf;
            double len = 1.0;
        };
        std::vector<SearchUnit> units;

        auto push_array_units = [&](const json::Value &arr, const std::string &base_p) {
            for (size_t i = 0; i < arr.items.size(); ++i)
            {
                SearchUnit u;
                u.index = units.size();
                u.unit_path = base_p + "[" + std::to_string(i) + "]";
                u.text = ValueToSearchString(arr.items[i]);
                u.value = arr.items[i];
                units.push_back(std::move(u));
            }
        };
        auto push_line_units = [&](const std::string &s, const std::string &base_p) {
            auto lines = SplitLines(s);
            for (size_t i = 0; i < lines.size(); ++i)
            {
                SearchUnit u;
                u.index = units.size();
                u.unit_path = base_p + ":line:" + std::to_string(i + 1);
                u.text = lines[i];
                u.value = json::Value::String(lines[i]);
                units.push_back(std::move(u));
            }
        };

        if (scope.IsArray())
        {
            push_array_units(scope, scope_prefix);
        }
        else if (scope.IsString())
        {
            push_line_units(scope.AsString(), scope_prefix.empty() ? "text" : scope_prefix);
        }
        else if (scope.IsObject())
        {
            std::string arr_p;
            const json::Value *pa = FindPrimaryArray(scope, arr_p);
            if (pa && !pa->items.empty())
            {
                std::string full_arr_p = scope_prefix.empty() ? arr_p : (scope_prefix + "." + arr_p);
                push_array_units(*pa, full_arr_p);
            }
            for (const auto &m : scope.members)
            {
                std::string full_k = scope_prefix.empty() ? m.first : (scope_prefix + "." + m.first);
                if (pa && (m.first == arr_p || arr_p.rfind(m.first + ".", 0) == 0))
                    continue;
                if (m.second.IsString() && m.second.AsString().find('\n') != std::string::npos)
                {
                    push_line_units(m.second.AsString(), full_k);
                }
                else
                {
                    SearchUnit u;
                    u.index = units.size();
                    u.unit_path = full_k;
                    u.text = m.first + " " + ValueToSearchString(m.second);
                    u.value = m.second;
                    units.push_back(std::move(u));
                }
            }
        }
        else
        {
            SearchUnit u;
            u.index = 0;
            u.unit_path = scope_prefix;
            u.text = ValueToSearchString(scope);
            u.value = scope;
            units.push_back(std::move(u));
        }

        struct Hit {
            size_t unit_idx = 0;
            double score = 0.0;
        };
        std::vector<Hit> hits;

        if (use_regex)
        {
            static const size_t kMaxRegexUnitBytes = 65536;
            try
            {
                for (size_t i = 0; i < units.size(); ++i)
                {
                    const char *begin = units[i].text.data();
                    size_t scan_len = std::min<size_t>(units[i].text.size(), kMaxRegexUnitBytes);
                    if (std::regex_search(begin, begin + scan_len, re))
                        hits.push_back({i, 1.0});
                }
            }
            catch (const std::regex_error &e)
            {
                return err_json(std::string("regex search error: ") + e.what());
            }
        }
        else
        {
            std::string q_low = enc::ToLowerAscii(query);
            std::vector<std::string> q_tokens = TokenizeForSearch(query);
            std::unordered_map<std::string, size_t> df;
            double sum_len = 0.0;
            for (auto &u : units)
            {
                auto toks = TokenizeForSearch(u.text);
                for (const auto &tk : toks)
                    u.tf[tk] += 1.0;
                u.len = std::max(1.0, (double)toks.size());
                sum_len += u.len;
                for (const auto &kv : u.tf)
                    df[kv.first] += 1;
            }
            const double n_units = (double)std::max<size_t>(1, units.size());
            const double avg_len = units.empty() ? 1.0 : (sum_len / n_units);
            const double k1 = 1.5;
            const double b = 0.75;

            for (size_t i = 0; i < units.size(); ++i)
            {
                const auto &u = units[i];
                double sc = 0.0;
                if (ContainsCaseInsensitive(u.text, q_low))
                    sc += 5.0;
                for (const auto &qt : q_tokens)
                {
                    auto it_tf = u.tf.find(qt);
                    if (it_tf != u.tf.end())
                    {
                        double f_df = (double)df[qt];
                        double idf = std::log((n_units - f_df + 0.5) / (f_df + 0.5) + 1.0);
                        double f = it_tf->second;
                        sc += idf * ((f * (k1 + 1.0)) / (f + k1 * (1.0 - b + b * (u.len / avg_len))));
                    }
                    else if (qt.size() >= 3)
                    {
                        double best_pfx = 0.0;
                        for (const auto &kv : u.tf)
                        {
                            if (kv.first.rfind(qt, 0) == 0)
                            {
                                double f_df = (double)df[kv.first];
                                double idf = std::log((n_units - f_df + 0.5) / (f_df + 0.5) + 1.0);
                                double f = kv.second * 0.7;
                                double cand = idf * ((f * (k1 + 1.0)) / (f + k1 * (1.0 - b + b * (u.len / avg_len))));
                                if (cand > best_pfx)
                                    best_pfx = cand;
                            }
                        }
                        sc += best_pfx;
                    }
                }
                if (sc > 0.0)
                    hits.push_back({i, sc});
            }

            std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) {
                if (a.score != b.score)
                    return a.score > b.score;
                return a.unit_idx < b.unit_idx;
            });
        }

        size_t total_matches = hits.size();
        if (hits.size() > (size_t)limit)
            hits.resize((size_t)limit);

        json::Value matches = json::Value::Array();
        for (const auto &h : hits)
        {
            const SearchUnit &u = units[h.unit_idx];
            json::Value item = json::Value::Object();
            item.Set("index", json::Value::Int((int64_t)u.index));
            item.Set("path", json::Value::String(u.unit_path));
            item.Set("score", json::Value::Double(std::round(h.score * 10000.0) / 10000.0));
            item.Set("value", u.value);
            if (ctx > 0 && units.size() > 1)
            {
                json::Value ctx_arr = json::Value::Array();
                size_t lo = (u.index > (size_t)ctx) ? (u.index - (size_t)ctx) : 0;
                size_t hi = std::min(units.size() - 1, u.index + (size_t)ctx);
                for (size_t ci = lo; ci <= hi; ++ci)
                    ctx_arr.Push(json::Value::Int((int64_t)ci));
                item.Set("contextIndices", std::move(ctx_arr));
            }
            matches.Push(std::move(item));
        }

        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("id", json::Value::String(id));
        out.Set("mode", json::Value::String("search"));
        out.Set("regex", json::Value::Bool(use_regex));
        out.Set("totalUnits", json::Value::Int((int64_t)units.size()));
        out.Set("totalMatches", json::Value::Int((int64_t)total_matches));
        out.Set("matches", std::move(matches));
        return out;
    }

    return err_json("invalid mode '" + mode + "': expected stats | slice | path | search");
}

} // namespace hub
