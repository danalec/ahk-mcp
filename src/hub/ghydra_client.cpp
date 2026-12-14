// Optional GhydraMCP HATEOAS REST bridge via WinHTTP.

#include "ghydra_client.h"
#include "../common/encoding.h"

#include <windows.h>
#include <winhttp.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace hub {

namespace {

bool ParseHexOrDec(const std::string &s, uint64_t &out)
{
    if (s.empty())
        return false;
    char *endp = nullptr;
    unsigned long long v = strtoull(s.c_str(), &endp, 0);
    if (endp == s.c_str())
        return false;
    while (*endp && isspace((unsigned char)*endp))
        ++endp;
    if (*endp != '\0')
        return false;
    out = (uint64_t)v;
    return true;
}

std::string HexAddr(uint64_t v)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)v);
    return buf;
}

std::string UrlEncodeComponent(const std::string &s)
{
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s)
    {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out.push_back((char)c);
        else
        {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

bool CrackHttpUrl(const std::string &base_url, std::wstring &out_host, INTERNET_PORT &out_port,
                  std::string &out_prefix, bool &out_https)
{
    std::wstring wurl = enc::Utf8ToWide(base_url);
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[1024]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = _countof(path);
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc))
        return false;
    out_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    out_host = host;
    out_port = uc.nPort;
    out_prefix = enc::WideToUtf8(path);
    while (!out_prefix.empty() && out_prefix.back() == '/')
        out_prefix.pop_back();
    return !out_host.empty();
}

bool HttpRequestRaw(const std::string &base_url, const std::string &method,
                    const std::string &rel_path, const std::string &body,
                    DWORD timeout_ms, int &out_status, std::string &out_resp, std::string &out_err)
{
    out_status = 0;
    out_resp.clear();

    std::wstring host;
    INTERNET_PORT port = 0;
    std::string prefix;
    bool is_https = false;
    std::string full_path;
    if (rel_path.rfind("http://", 0) == 0 || rel_path.rfind("https://", 0) == 0)
    {
        std::string abs_pq;
        if (!CrackHttpUrl(rel_path, host, port, abs_pq, is_https))
        {
            out_err = "invalid absolute GhydraMCP URL: " + rel_path;
            return false;
        }
        full_path = abs_pq.empty() ? "/" : abs_pq;
    }
    else
    {
        if (!CrackHttpUrl(base_url, host, port, prefix, is_https))
        {
            out_err = "invalid GhydraMCP URL: " + base_url;
            return false;
        }
        std::string full_rel = rel_path;
        if (!full_rel.empty() && full_rel[0] != '/')
            full_rel.insert(full_rel.begin(), '/');
        full_path = prefix + full_rel;
    }
    std::wstring wpath = enc::Utf8ToWide(full_path);
    std::wstring wmethod = enc::Utf8ToWide(method);

    HINTERNET hSess = WinHttpOpen(L"ahk-mcp/2.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess)
    {
        out_err = "WinHttpOpen failed";
        return false;
    }
    WinHttpSetTimeouts(hSess, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    DWORD retries = 0;
    WinHttpSetOption(hSess, WINHTTP_OPTION_CONNECT_RETRIES, &retries, sizeof(retries));

    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), port, 0);
    if (!hConn)
    {
        WinHttpCloseHandle(hSess);
        out_err = "WinHttpConnect failed";
        return false;
    }

    DWORD flags = is_https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConn, wmethod.c_str(), wpath.c_str(),
                                        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq)
    {
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        out_err = "WinHttpOpenRequest failed";
        return false;
    }

    const wchar_t *hdrs = body.empty()
                              ? L"Accept: application/json\r\nConnection: close\r\n"
                              : L"Accept: application/json\r\nContent-Type: application/json\r\nConnection: close\r\n";
    BOOL sent = FALSE;
    BOOL recvd = FALSE;
    DWORD last_err = 0;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        sent = WinHttpSendRequest(hReq, hdrs, (DWORD)-1L,
                                  body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(),
                                  (DWORD)body.size(), (DWORD)body.size(), 0);
        if (sent && WinHttpReceiveResponse(hReq, nullptr))
        {
            recvd = TRUE;
            break;
        }
        last_err = GetLastError();
        if (last_err != ERROR_WINHTTP_CONNECTION_ERROR && last_err != ERROR_WINHTTP_INVALID_SERVER_RESPONSE)
            break;
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        hConn = WinHttpConnect(hSess, host.c_str(), port, 0);
        hReq = hConn ? WinHttpOpenRequest(hConn, wmethod.c_str(), wpath.c_str(),
                                          nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags)
                     : nullptr;
        if (!hReq)
            break;
    }
    bool ok = false;
    if (recvd)
    {
        DWORD status_code = 0;
        DWORD sz = sizeof(status_code);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sz, WINHTTP_NO_HEADER_INDEX);
        out_status = (int)status_code;

        static const size_t kMaxGhydraBodyBytes = 16ULL * 1024 * 1024;
        for (;;)
        {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0)
                break;
            if (out_resp.size() + avail > kMaxGhydraBodyBytes)
            {
                out_err = "GhydraMCP HTTP response exceeded 16 MiB cap";
                ok = false;
                goto done_req;
            }
            std::string chunk(avail, '\0');
            DWORD got = 0;
            if (!WinHttpReadData(hReq, &chunk[0], avail, &got) || got == 0)
                break;
            out_resp.append(chunk.data(), (size_t)got);
        }
        ok = true;
    done_req:;
    }
    else
    {
        out_err = "WinHTTP request failed (err=" + std::to_string((unsigned long)(last_err ? last_err : GetLastError())) + ")";
    }

    if (hReq) WinHttpCloseHandle(hReq);
    if (hConn) WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

std::string ExtractLinkHref(const json::Value &obj, const char *rel)
{
    const json::Value *links = obj.find("_links");
    if (!links || !links->IsObject())
        return std::string();
    const json::Value *entry = links->find(rel);
    if (!entry)
        return std::string();
    if (entry->IsString())
        return entry->AsString();
    if (entry->IsObject())
    {
        if (const json::Value *href = entry->find("href"))
            return href->AsString();
    }
    return std::string();
}

} // namespace

void GhydraClient::SetConfiguredUrl(const std::string &url)
{
    std::lock_guard<std::mutex> lock(mu_);
    configured_url_ = url;
    while (!configured_url_.empty() && configured_url_.back() == '/')
        configured_url_.pop_back();
    active_url_.clear();
    connected_ = false;
}

bool GhydraClient::ProbeUrl(const std::string &candidate_url, uint32_t timeout_ms, json::Value &out_ver) const
{
    int status = 0;
    std::string body, err;
    if (!HttpRequestRaw(candidate_url, "GET", "/plugin-version", "", timeout_ms, status, body, err))
        return false;
    if (status < 200 || status >= 300)
        return false;
    if (!json::Parse(body, out_ver))
        out_ver = json::Value::Object();
    return true;
}

bool GhydraClient::EnsureConnected(bool force_rescan, std::string &out_err)
{
    std::string explicit_url;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (connected_ && !force_rescan && !active_url_.empty())
            return true;
        explicit_url = configured_url_;
    }

    if (explicit_url.empty())
    {
        wchar_t env_buf[512]{};
        DWORD en = GetEnvironmentVariableW(L"GHYDRA_MCP_URL", env_buf, _countof(env_buf));
        if (en > 0 && en < _countof(env_buf))
        {
            explicit_url = enc::WideToUtf8(std::wstring(env_buf, (size_t)en));
            while (!explicit_url.empty() && explicit_url.back() == '/')
                explicit_url.pop_back();
        }
    }

    std::vector<std::string> candidates;
    if (!explicit_url.empty())
    {
        candidates.push_back(explicit_url);
    }
    else
    {
        for (int port = 8192; port <= 8207; ++port)
            candidates.push_back("http://127.0.0.1:" + std::to_string(port));
    }

    std::string matched;
    json::Value ver_doc;
    DWORD probe_timeout = explicit_url.empty() ? 200 : 2500;
    for (const std::string &cand : candidates)
    {
        json::Value doc;
        if (ProbeUrl(cand, probe_timeout, doc))
        {
            matched = cand;
            ver_doc = std::move(doc);
            break;
        }
    }

    if (matched.empty())
    {
        std::lock_guard<std::mutex> lock(mu_);
        connected_ = false;
        active_url_.clear();
        out_err = explicit_url.empty()
                      ? "no GhydraMCP server found on 127.0.0.1:8192..8207"
                      : ("could not connect to GhydraMCP at " + explicit_url);
        return false;
    }

    // Query /program for imageBase & program name
    int pstatus = 0;
    std::string pbody, perr;
    json::Value prog_doc;
    uint64_t img_base = 0x140000000ULL;
    std::string prog_name;
    if (HttpRequestRaw(matched, "GET", "/program", "", 3000, pstatus, pbody, perr) &&
        pstatus >= 200 && pstatus < 300 && json::Parse(pbody, prog_doc))
    {
        if (const json::Value *ib = prog_doc.find("imageBase"))
        {
            if (ib->IsNumber()) img_base = (uint64_t)ib->AsInt64(0);
            else if (ib->IsString()) ParseHexOrDec(ib->AsString(), img_base);
        }
        if (const json::Value *nm = prog_doc.find("name"))
            prog_name = nm->AsString();
    }

    std::string pv;
    if (const json::Value *v = ver_doc.find("pluginVersion")) pv = v->AsString();
    else if (const json::Value *v2 = ver_doc.find("version")) pv = v2->AsString();

    std::lock_guard<std::mutex> lock(mu_);
    active_url_ = matched;
    connected_ = true;
    ghidra_image_base_ = img_base;
    program_name_ = prog_name;
    plugin_version_ = pv;
    return true;
}

bool GhydraClient::HttpJson(const std::string &method, const std::string &path_and_query,
                            const std::string &body, uint32_t timeout_ms,
                            int &out_status, json::Value &out_json, std::string &out_err) const
{
    std::string base;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!connected_ || active_url_.empty())
        {
            out_err = "not connected to GhydraMCP";
            return false;
        }
        base = active_url_;
    }

    std::string resp;
    if (!HttpRequestRaw(base, method, path_and_query, body, timeout_ms, out_status, resp, out_err))
    {
        std::lock_guard<std::mutex> lock(mu_);
        connected_ = false;
        return false;
    }
    if (!resp.empty())
    {
        if (!json::Parse(resp, out_json))
        {
            out_json = json::Value::Object();
            out_json.Set("raw", json::Value::String(resp));
        }
    }
    else
    {
        out_json = json::Value::Object();
    }
    return true;
}

uint64_t GhydraClient::RebaseAddress(uint64_t runtime_va, uint64_t runtime_base) const
{
    std::lock_guard<std::mutex> lock(mu_);
    if (runtime_base == 0 && runtime_va >= ghidra_image_base_)
        return runtime_va;
    uint64_t rva = (runtime_base > 0 && runtime_va >= runtime_base)
                       ? (runtime_va - runtime_base)
                       : runtime_va;
    return ghidra_image_base_ + rva;
}

json::Value GhydraClient::Status(bool rescan)
{
    std::string err;
    bool ok = EnsureConnected(rescan, err);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("connected", json::Value::Bool(ok));

    std::lock_guard<std::mutex> lock(mu_);
    if (ok)
    {
        out.Set("url", json::Value::String(active_url_));
        if (!plugin_version_.empty())
            out.Set("pluginVersion", json::Value::String(plugin_version_));
        if (!program_name_.empty())
            out.Set("programName", json::Value::String(program_name_));
        out.Set("ghidraImageBase", json::Value::String(HexAddr(ghidra_image_base_)));
    }
    else
    {
        out.Set("reason", json::Value::String(err));
    }
    return out;
}

json::Value GhydraClient::Decompile(const std::string &target, uint64_t runtime_base)
{
    std::string err;
    if (!EnsureConnected(false, err))
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(false));
        out.Set("connected", json::Value::Bool(false));
        out.Set("error", json::Value::String(err));
        return out;
    }

    uint64_t raw_addr = 0;
    std::string ghidra_addr;
    std::string decompile_path;

    if (ParseHexOrDec(target, raw_addr))
    {
        uint64_t gva = RebaseAddress(raw_addr, runtime_base);
        ghidra_addr = HexAddr(gva);
        decompile_path = "/functions/" + ghidra_addr + "/decompile";
    }
    else
    {
        int st = 0;
        json::Value fdoc;
        if (HttpJson("GET", "/functions/by-name/" + UrlEncodeComponent(target), "", 5000, st, fdoc, err) &&
            st >= 200 && st < 300)
        {
            std::string link = ExtractLinkHref(fdoc, "decompile");
            if (!link.empty())
                decompile_path = link;
            else if (const json::Value *av = fdoc.find("address"))
                decompile_path = "/functions/" + av->AsString() + "/decompile";
            else if (const json::Value *ea = fdoc.find("entry"))
                decompile_path = "/functions/" + ea->AsString() + "/decompile";
        }
        if (decompile_path.empty())
            decompile_path = "/functions/by-name/" + UrlEncodeComponent(target) + "/decompile";
    }

    int status = 0;
    json::Value body;
    if (!HttpJson("GET", decompile_path, "", 8000, status, body, err))
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String(err));
        return out;
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(status >= 200 && status < 300));
    out.Set("httpStatus", json::Value::Int(status));
    if (!ghidra_addr.empty())
        out.Set("ghidraAddress", json::Value::String(ghidra_addr));
    out.Set("endpoint", json::Value::String(decompile_path));
    out.Set("result", std::move(body));
    return out;
}

json::Value GhydraClient::Xrefs(const std::string &target, uint64_t runtime_base, const std::string &direction)
{
    std::string err;
    if (!EnsureConnected(false, err))
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(false));
        out.Set("connected", json::Value::Bool(false));
        out.Set("error", json::Value::String(err));
        return out;
    }

    uint64_t raw_addr = 0;
    std::string path;
    std::string ghidra_addr;
    if (ParseHexOrDec(target, raw_addr))
    {
        uint64_t gva = RebaseAddress(raw_addr, runtime_base);
        ghidra_addr = HexAddr(gva);
        std::string param = (direction == "from") ? "from" : "to";
        path = "/xrefs?" + param + "=" + UrlEncodeComponent(ghidra_addr);
    }
    else
    {
        path = "/strings?query=" + UrlEncodeComponent(target);
    }

    int status = 0;
    json::Value body;
    if (!HttpJson("GET", path, "", 5000, status, body, err))
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String(err));
        return out;
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(status >= 200 && status < 300));
    out.Set("httpStatus", json::Value::Int(status));
    if (!ghidra_addr.empty())
        out.Set("ghidraAddress", json::Value::String(ghidra_addr));
    out.Set("result", std::move(body));
    return out;
}

json::Value GhydraClient::SyncCrash(const json::Value &crash_report)
{
    std::string err;
    if (!EnsureConnected(false, err))
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(false));
        out.Set("connected", json::Value::Bool(false));
        out.Set("error", json::Value::String(err));
        return out;
    }

    uint64_t mod_base = 0;
    if (const json::Value *ib = crash_report.find("imageBase"))
        ParseHexOrDec(ib->AsString(), mod_base);

    std::string code = crash_report.find("code") ? crash_report.find("code")->AsString() : "CRASH";
    std::string cname = crash_report.find("name") ? crash_report.find("name")->AsString() : "";
    std::string ahk_file;
    int64_t ahk_line = 0;
    if (const json::Value *al = crash_report.find("ahkLocation"))
    {
        if (const json::Value *fv = al->find("file")) ahk_file = fv->AsString();
        if (const json::Value *lv = al->find("line")) ahk_line = lv->AsInt64(0);
    }
    std::string summary = "[ahk-mcp] " + code + " (" + cname + ")";
    if (!ahk_file.empty() || ahk_line > 0)
        summary += " at " + ahk_file + ":" + std::to_string(ahk_line);

    json::Value synced = json::Value::Array();
    auto push_comment = [&](const json::Value &loc, const std::string &tag) {
        const json::Value *rva_v = loc.find("rvaInt");
        const json::Value *va_v = loc.find("va");
        uint64_t gva = 0;
        if (rva_v && rva_v->IsNumber())
        {
            gva = RebaseAddress((uint64_t)rva_v->AsInt64(0), 0);
        }
        else if (va_v && va_v->IsString())
        {
            uint64_t rva = 0;
            if (ParseHexOrDec(va_v->AsString(), rva))
            {
                uint64_t lbase = mod_base;
                if (const json::Value *mb = loc.find("moduleBase"))
                    ParseHexOrDec(mb->AsString(), lbase);
                gva = RebaseAddress(rva, lbase);
            }
        }
        if (!gva)
            return;

        json::Value req = json::Value::Object();
        req.Set("address", json::Value::String(HexAddr(gva)));
        req.Set("type", json::Value::String("EOL"));
        req.Set("comment", json::Value::String(tag + " " + summary));
        int st = 0;
        json::Value rep;
        std::string cerr;
        bool ok = HttpJson("POST", "/comments", json::Dump(req), 4000, st, rep, cerr) &&
                  st >= 200 && st < 300;
        json::Value item = json::Value::Object();
        item.Set("ghidraAddress", json::Value::String(HexAddr(gva)));
        item.Set("synced", json::Value::Bool(ok));
        item.Set("httpStatus", json::Value::Int(st));
        synced.Push(std::move(item));
    };

    if (const json::Value *fl = crash_report.find("faultLocation"))
        push_comment(*fl, "FAULT");

    if (const json::Value *bt = crash_report.find("nativeBacktrace"))
    {
        if (bt->IsArray())
        {
            for (size_t i = 0; i < bt->items.size() && i < 6; ++i)
            {
                const json::Value &fr = bt->items[i];
                const json::Value *mod = fr.find("module");
                if (mod && mod->AsString().find("AutoHotkey") != std::string::npos)
                    push_comment(fr, "FRAME#" + std::to_string(i));
            }
        }
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("summary", json::Value::String(summary));
    out.Set("annotations", std::move(synced));
    return out;
}

json::Value GhydraClient::DiscoverProfile(const std::string &oracle_name, uint64_t)
{
    std::string err;
    if (!EnsureConnected(false, err))
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(false));
        out.Set("connected", json::Value::Bool(false));
        out.Set("error", json::Value::String(err));
        return out;
    }

    uint64_t img_base = 0x140000000ULL;
    {
        std::lock_guard<std::mutex> lock(mu_);
        img_base = ghidra_image_base_;
    }

    auto to_rva = [&](const json::Value &v) -> int64_t {
        uint64_t va = 0;
        if (v.IsNumber()) va = (uint64_t)v.AsInt64(0);
        else if (v.IsString()) ParseHexOrDec(v.AsString(), va);
        if (va >= img_base) return (int64_t)(va - img_base);
        return (int64_t)va;
    };

    int st_f = 0;
    json::Value funcs_doc;
    json::Value rvas = json::Value::Object();
    json::Value dbgp_cmds = json::Value::Object();
    if (HttpJson("GET", "/functions?limit=500", "", 5000, st_f, funcs_doc, err) &&
        st_f >= 200 && st_f < 300)
    {
        const json::Value *items = funcs_doc.find("functions");
        if (!items) items = funcs_doc.find("items");
        if (items && items->IsArray())
        {
            for (const auto &fn : items->items)
            {
                std::string nm = fn.find("name") ? fn.find("name")->AsString() : std::string();
                const json::Value *av = fn.find("address") ? fn.find("address") : fn.find("entry");
                if (!av || nm.empty())
                    continue;
                int64_t rva = to_rva(*av);
                if (nm.find("PreExecLine") != std::string::npos)
                    rvas.Set("preExecLine", json::Value::Int(rva));
                else if (nm.find("Debugger::Connect") != std::string::npos)
                    rvas.Set("connect", json::Value::Int(rva));
                else if (nm.find("Debugger::status") != std::string::npos)
                    dbgp_cmds.Set("status", json::Value::Int(rva));
                else if (nm.find("Debugger::stop") != std::string::npos)
                    dbgp_cmds.Set("stop", json::Value::Int(rva));
            }
        }
    }
    if (!dbgp_cmds.members.empty())
        rvas.Set("dbgpCommands", std::move(dbgp_cmds));

    int st_d = 0;
    json::Value data_doc;
    if (HttpJson("GET", "/data?limit=500", "", 5000, st_d, data_doc, err) &&
        st_d >= 200 && st_d < 300)
    {
        const json::Value *items = data_doc.find("data");
        if (!items) items = data_doc.find("items");
        if (items && items->IsArray())
        {
            for (const auto &d : items->items)
            {
                std::string nm = d.find("name") ? d.find("name")->AsString() : std::string();
                const json::Value *av = d.find("address");
                if (!av || nm.empty()) continue;
                int64_t rva = to_rva(*av);
                if (nm == "g_script") rvas.Set("g_script", json::Value::Int(rva));
                else if (nm.find("sSourceFile") != std::string::npos) rvas.Set("sSourceFile", json::Value::Int(rva));
            }
        }
    }

    json::Value prof = json::Value::Object();
    {
        std::lock_guard<std::mutex> lock(mu_);
        prof.Set("name", json::Value::String(!oracle_name.empty() ? oracle_name : program_name_));
        prof.Set("imageBase", json::Value::Int((int64_t)ghidra_image_base_));
    }
    prof.Set("rvas", std::move(rvas));

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("profile", std::move(prof));
    return out;
}

} // namespace hub
