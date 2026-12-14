// SPDX-License-Identifier: Apache-2.0
// Generic upstream MCP client + aggregator for ahk-mcp.exe.

#include "upstream.h"
#include "../common/encoding.h"

#include <ws2tcpip.h>
#include <winhttp.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <set>

namespace hub {

namespace {

const char *kClientProtocolVersion = "2025-03-26";
const size_t kStderrTailMax = 8192;

using enc::TrimAscii;

bool IsValidIdent(const std::string &s, size_t max_len)
{
    if (s.empty() || s.size() > max_len)
        return false;
    for (char c : s)
    {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

std::string StrField(const json::Value &spec, const char *a, const char *b = nullptr)
{
    if (const json::Value *v = spec.find(a))
        if (v->IsString()) return v->AsString();
    if (b)
        if (const json::Value *v = spec.find(b))
            if (v->IsString()) return v->AsString();
    return std::string();
}

int64_t IntField(const json::Value &spec, const char *a, const char *b, int64_t def)
{
    if (const json::Value *v = spec.find(a))
        if (v->IsNumber()) return v->AsInt64(def);
    if (b)
        if (const json::Value *v = spec.find(b))
            if (v->IsNumber()) return v->AsInt64(def);
    return def;
}

std::vector<std::string> StrArray(const json::Value &spec, const char *key)
{
    std::vector<std::string> out;
    if (const json::Value *v = spec.find(key))
        if (v->IsArray())
            for (const auto &it : v->items)
                if (it.IsString()) out.push_back(it.AsString());
    return out;
}

bool SearchExe(const std::wstring &name, const wchar_t *ext, std::wstring &out)
{
    wchar_t buf[MAX_PATH * 2];
    DWORD n = SearchPathW(nullptr, name.c_str(), ext, (DWORD)_countof(buf), buf, nullptr);
    if (n == 0 || n >= _countof(buf))
        return false;
    out.assign(buf, n);
    return true;
}

bool EndsWithI(const std::wstring &s, const wchar_t *suffix)
{
    size_t n = wcslen(suffix);
    if (s.size() < n) return false;
    return _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

bool HasControlCrLfOrNul(const std::string &s)
{
    for (unsigned char c : s)
        if (c == '\r' || c == '\n' || c == '\0')
            return true;
    return false;
}

bool HasCrLfW(const std::wstring &s)
{
    for (wchar_t c : s)
        if (c == L'\r' || c == L'\n' || c == L'\0')
            return true;
    return false;
}

// Mitigates BatBadBut (CVE-2024-24576) for .cmd/.bat spawned via cmd.exe /d /s /c.
bool QuoteCmdBatArg(const std::wstring &arg, std::wstring &out, std::string &err)
{
    if (HasCrLfW(arg))
    {
        err = "CR/LF/NUL not allowed in .cmd/.bat argument";
        return false;
    }
    if (arg.find(L'"') != std::wstring::npos ||
        arg.find(L'%') != std::wstring::npos ||
        arg.find(L'!') != std::wstring::npos)
    {
        err = "unsafe quote/expansion metacharacter in .cmd/.bat argument";
        return false;
    }
    // Wrap if empty, contains whitespace, or contains cmd.exe metacharacters, escaping trailing backslashes.
    bool need_quote = arg.empty();
    for (wchar_t c : arg)
    {
        if (c == L' ' || c == L'\t' || c == L'&' || c == L'|' || c == L'<' ||
            c == L'>' || c == L'(' || c == L')' || c == L'^')
        {
            need_quote = true;
            break;
        }
    }
    if (!need_quote)
    {
        out = arg;
        return true;
    }
    out = enc::QuoteWin32Arg(arg);
    return true;
}

json::Value TextResult(const std::string &text, bool is_error)
{
    json::Value item = json::Value::Object();
    item.Set("type", json::Value::String("text"));
    item.Set("text", json::Value::String(text));
    json::Value content = json::Value::Array();
    content.Push(std::move(item));
    json::Value r = json::Value::Object();
    r.Set("content", std::move(content));
    if (is_error)
        r.Set("isError", json::Value::Bool(true));
    return r;
}

std::string ErrorMessageOf(const json::Value &msg)
{
    const json::Value *ev = msg.find("error");
    if (!ev) return std::string();
    std::string m;
    if (const json::Value *mv = ev->find("message")) m = mv->AsString();
    if (const json::Value *cv = ev->find("code"))
        m = "MCP error " + std::to_string((long long)cv->AsInt64(0)) + ": " + m;
    return m.empty() ? json::Dump(*ev) : m;
}

} // namespace

// ---------------------------------------------------------------------------
// UpstreamClient
// ---------------------------------------------------------------------------

std::unique_ptr<UpstreamClient> UpstreamClient::Create(const std::string &name, const json::Value &spec,
                                                       int hub_depth, std::string &err,
                                                       const UpstreamSecurityConfig &sec)
{
    if (!IsValidIdent(name, 32))
    {
        err = "invalid upstream name '" + name + "': use 1-32 chars of [A-Za-z0-9_-]";
        return nullptr;
    }
    if (!spec.IsObject())
    {
        err = "upstream '" + name + "' spec must be an object";
        return nullptr;
    }

    std::unique_ptr<UpstreamClient> c(new UpstreamClient());
    c->name_ = name;
    c->spec_ = spec;
    c->hub_depth_ = hub_depth;
    c->sec_ = sec;
    c->prefix_ = StrField(spec, "prefix");
    if (c->prefix_.empty())
        c->prefix_ = name;
    if (!IsValidIdent(c->prefix_, 32) || c->prefix_.find("__") != std::string::npos)
    {
        err = "invalid prefix '" + c->prefix_ + "' for upstream '" + name + "' (cannot contain '__')";
        return nullptr;
    }
    if (const json::Value *v = spec.find("disabled")) c->enabled_ = !v->AsBool(false);
    if (const json::Value *v = spec.find("enabled")) c->enabled_ = v->AsBool(true);
    {
        std::string exp = enc::ToLowerAscii(TrimAscii(StrField(spec, "exposure")));
        if (!exp.empty() && exp != "direct" && exp != "deferred" && exp != "auto")
        {
            err = "upstream '" + name + "': invalid exposure '" + exp + "' (expected direct | deferred)";
            return nullptr;
        }
        if (exp != "auto")
            c->exposure_ = exp;
    }
    c->include_ = StrArray(spec, "include");
    c->exclude_ = StrArray(spec, "exclude");
    c->timeout_ms_ = (DWORD)std::max<int64_t>(1000, IntField(spec, "timeoutMs", "timeout_ms", 120000));
    c->startup_timeout_ms_ = (DWORD)std::max<int64_t>(1000, IntField(spec, "startupTimeoutMs", "startup_timeout_ms", 20000));

    std::string type = enc::ToLowerAscii(StrField(spec, "type", "transport"));
    std::string command = StrField(spec, "command");
    std::string command_line = StrField(spec, "commandLine", "command_line");
    std::string url = StrField(spec, "url");
    std::string tcp = StrField(spec, "tcp");

    if (type == "sse")
    {
        err = "upstream '" + name + "': legacy HTTP+SSE transport is not supported; use Streamable HTTP (type \"http\")";
        return nullptr;
    }
    if (type.empty())
    {
        if (!command.empty() || !command_line.empty()) type = "stdio";
        else if (!url.empty()) type = "http";
        else if (!tcp.empty()) type = "tcp";
    }

    if (type == "stdio")
    {
        c->transport_ = Transport::Stdio;
        if (!command_line.empty())
        {
            c->command_line_ = enc::Utf8ToWide(command_line);
        }
        else if (!command.empty())
        {
            std::wstring wcmd = enc::Utf8ToWide(command);
            bool has_sep = wcmd.find_first_of(L"\\/") != std::wstring::npos;
            std::wstring resolved;
            bool is_script = EndsWithI(wcmd, L".cmd") || EndsWithI(wcmd, L".bat");
            if (!is_script && !has_sep && !EndsWithI(wcmd, L".exe"))
            {
                if (SearchExe(wcmd, L".exe", resolved))
                    wcmd = resolved;
                else if (SearchExe(wcmd, L".cmd", resolved) || SearchExe(wcmd, L".bat", resolved))
                {
                    wcmd = resolved;
                    is_script = true;
                }
            }
            if (is_script)
            {
                if (HasCrLfW(wcmd))
                {
                    err = "upstream '" + name + "': CR/LF not allowed in .cmd/.bat command";
                    return nullptr;
                }
                std::wstring qcmd;
                std::string qerr;
                if (!QuoteCmdBatArg(wcmd, qcmd, qerr))
                {
                    err = "upstream '" + name + "': " + qerr;
                    return nullptr;
                }
                std::wstring args_part;
                for (const auto &a : StrArray(spec, "args"))
                {
                    std::wstring qa;
                    if (!QuoteCmdBatArg(enc::Utf8ToWide(a), qa, qerr))
                    {
                        err = "upstream '" + name + "': " + qerr;
                        return nullptr;
                    }
                    args_part += L' ';
                    args_part += qa;
                }
                c->command_line_ = L"cmd.exe /d /s /c \"" + qcmd + args_part + L"\"";
            }
            else
            {
                std::wstring args_part;
                for (const auto &a : StrArray(spec, "args"))
                {
                    args_part += L' ';
                    args_part += enc::QuoteWin32Arg(enc::Utf8ToWide(a));
                }
                c->command_line_ = enc::QuoteWin32Arg(wcmd) + args_part;
            }
        }
        else
        {
            err = "upstream '" + name + "': stdio transport requires 'command' or 'commandLine'";
            return nullptr;
        }
        c->cwd_ = enc::Utf8ToWide(StrField(spec, "cwd"));
        if (const json::Value *ev = spec.find("env"))
        {
            if (ev->IsObject())
                for (const auto &m : ev->members)
                    if (m.second.IsString())
                        c->env_.emplace_back(enc::Utf8ToWide(m.first), enc::Utf8ToWide(m.second.AsString()));
        }
        c->env_.emplace_back(L"AHK_MCP_HUB_DEPTH", std::to_wstring(hub_depth + 1));
    }
    else if (type == "tcp")
    {
        c->transport_ = Transport::Tcp;
        std::string hp = tcp;
        if (hp.rfind("tcp://", 0) == 0) hp = hp.substr(6);
        std::string host_part;
        std::string port_part;
        if (!hp.empty() && hp.front() == '[')
        {
            size_t rb = hp.find("]:");
            if (rb != std::string::npos && rb > 1)
            {
                host_part = hp.substr(1, rb - 1);
                port_part = hp.substr(rb + 2);
            }
        }
        else
        {
            size_t colon = hp.rfind(':');
            if (colon != std::string::npos && colon > 0)
            {
                host_part = hp.substr(0, colon);
                port_part = hp.substr(colon + 1);
            }
        }
        if (host_part.empty() || port_part.empty())
        {
            err = "upstream '" + name + "': tcp transport requires 'tcp': \"host:port\"";
            return nullptr;
        }
        c->tcp_host_ = std::move(host_part);
        unsigned long p = strtoul(port_part.c_str(), nullptr, 10);
        if (p == 0 || p > 65535)
        {
            err = "upstream '" + name + "': invalid tcp port";
            return nullptr;
        }
        c->tcp_port_ = (uint16_t)p;
        c->tcp_token_ = StrField(spec, "token");
    }
    else if (type == "http" || type == "streamable-http" || type == "streamablehttp")
    {
        c->transport_ = Transport::Http;
        if (url.empty())
        {
            err = "upstream '" + name + "': http transport requires 'url'";
            return nullptr;
        }
        std::wstring wurl = enc::Utf8ToWide(url);
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host[512] = {0};
        wchar_t path[4096] = {0};
        uc.lpszHostName = host;
        uc.dwHostNameLength = _countof(host);
        uc.lpszUrlPath = path;
        uc.dwUrlPathLength = _countof(path);
        wchar_t extra[2048] = {0};
        uc.lpszExtraInfo = extra;
        uc.dwExtraInfoLength = _countof(extra);
        if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc))
        {
            err = "upstream '" + name + "': invalid url " + url;
            return nullptr;
        }
        c->http_host_ = host;
        c->http_path_ = std::wstring(path) + std::wstring(extra);
        if (c->http_path_.empty()) c->http_path_ = L"/";
        c->http_port_ = uc.nPort;
        c->http_secure_ = (uc.nScheme == INTERNET_SCHEME_HTTPS);
        if (const json::Value *hv = spec.find("headers"))
        {
            if (hv->IsObject())
            {
                for (const auto &m : hv->members)
                {
                    if (!m.second.IsString())
                        continue;
                    if (HasControlCrLfOrNul(m.first) || m.first.find(':') != std::string::npos ||
                        HasControlCrLfOrNul(m.second.AsString()))
                    {
                        err = "upstream '" + name + "': invalid HTTP header (CR/LF/NUL/colon not permitted)";
                        return nullptr;
                    }
                    c->http_headers_.emplace_back(m.first, m.second.AsString());
                }
            }
        }
    }
    else
    {
        err = "upstream '" + name + "': unknown transport '" + type + "' (expected stdio | tcp | http)";
        return nullptr;
    }
    return c;
}

UpstreamClient::~UpstreamClient()
{
    Stop();
}

bool UpstreamClient::SendLine(const std::string &line, std::string &err)
{
    std::lock_guard<std::mutex> wl(write_mu_);
    std::string wire = line + "\n";
    const char *p = wire.data();
    size_t rem = wire.size();
    while (rem > 0)
    {
        if (transport_ == Transport::Stdio)
        {
            HANDLE h;
            {
                std::lock_guard<std::mutex> lock(mu_);
                h = pipe_in_w_;
            }
            DWORD wrote = 0;
            if (!h || !WriteFile(h, p, (DWORD)std::min<size_t>(rem, 1 << 20), &wrote, nullptr) || wrote == 0)
            {
                err = "write to upstream stdin failed";
                return false;
            }
            p += wrote;
            rem -= wrote;
        }
        else
        {
            SOCKET s;
            {
                std::lock_guard<std::mutex> lock(mu_);
                s = sock_;
            }
            int sent = (s == INVALID_SOCKET) ? -1 : send(s, p, (int)std::min<size_t>(rem, 1 << 20), 0);
            if (sent <= 0)
            {
                err = "send to upstream TCP socket failed";
                return false;
            }
            p += sent;
            rem -= (size_t)sent;
        }
    }
    return true;
}

void UpstreamClient::HandleServerMessage(const json::Value &msg)
{
    const json::Value *mv = msg.find("method");
    if (!mv || !mv->IsString())
        return;
    const std::string &method = mv->AsString();
    const json::Value *idv = msg.find("id");
    if (idv && !idv->IsNull())
    {
        // Server -> client request: answer the few we can.
        json::Value reply = json::Value::Object();
        reply.Set("jsonrpc", json::Value::String("2.0"));
        reply.Set("id", *idv);
        if (method == "ping")
        {
            reply.Set("result", json::Value::Object());
        }
        else if (method == "roots/list")
        {
            json::Value r = json::Value::Object();
            r.Set("roots", json::Value::Array());
            reply.Set("result", std::move(r));
        }
        else
        {
            json::Value e = json::Value::Object();
            e.Set("code", json::Value::Int(-32601));
            e.Set("message", json::Value::String("ahk-mcp does not support '" + method + "'"));
            reply.Set("error", std::move(e));
        }
        std::string err;
        if (transport_ == Transport::Http)
        {
            json::Value dummy;
            bool has = false;
            HttpPost(json::Dump(reply), -1, 5000, dummy, has, err);
        }
        else
        {
            SendLine(json::Dump(reply), err);
        }
        return;
    }
    if (method == "notifications/tools/list_changed" && on_tools_changed_)
        on_tools_changed_(name_);
}

void UpstreamClient::HandleIncoming(const std::string &line)
{
    std::string t = TrimAscii(line);
    if (t.empty() || t[0] != '{')
        return; // tolerate stray log output on stdout
    json::Value msg;
    if (!json::Parse(t, msg) || !msg.IsObject())
        return;
    if (msg.find("method"))
    {
        HandleServerMessage(msg);
        return;
    }
    const json::Value *idv = msg.find("id");
    if (!idv || !idv->IsNumber())
        return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        responses_[idv->AsInt64(0)] = std::move(msg);
    }
    cv_.notify_all();
}

void UpstreamClient::ReaderLoop(HANDLE pipe, SOCKET sock)
{
    std::string buf;
    char tmp[16384];
    size_t cap = 16ULL * 1024 * 1024;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cap = std::max<size_t>(4096, sec_.max_frame_bytes);
    }
    bool framed_err = false;
    for (;;)
    {
        int got = 0;
        if (transport_ == Transport::Stdio)
        {
            DWORD rd = 0;
            if (!ReadFile(pipe, tmp, sizeof(tmp), &rd, nullptr) || rd == 0)
                break;
            got = (int)rd;
        }
        else
        {
            got = recv(sock, tmp, sizeof(tmp), 0);
            if (got <= 0)
                break;
        }
        buf.append(tmp, (size_t)got);
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos)
        {
            if (nl > cap)
            {
                framed_err = true;
                break;
            }
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            HandleIncoming(line);
        }
        if (framed_err || buf.size() > cap)
        {
            std::lock_guard<std::mutex> lock(mu_);
            last_error_ = "upstream frame exceeds max_frame_bytes (" + std::to_string(cap) + ")";
            framed_err = true;
            break;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        dead_ = true;
        connected_ = false;
        if (!stopping_ && !framed_err)
        {
            DWORD code = 0;
            if (child_proc_ && GetExitCodeProcess(child_proc_, &code) && code != STILL_ACTIVE)
                last_error_ = "upstream process exited with code " + std::to_string((unsigned long)code);
            else
                last_error_ = "upstream connection closed";
        }
    }
    cv_.notify_all();
}

void UpstreamClient::StderrLoop(HANDLE pipe)
{
    char tmp[4096];
    for (;;)
    {
        DWORD rd = 0;
        if (!ReadFile(pipe, tmp, sizeof(tmp), &rd, nullptr) || rd == 0)
            break;
        std::lock_guard<std::mutex> lock(mu_);
        stderr_tail_.append(tmp, rd);
        if (stderr_tail_.size() > kStderrTailMax)
            stderr_tail_.erase(0, stderr_tail_.size() - kStderrTailMax);
    }
}

bool UpstreamClient::ConnectLocked(std::string &err)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_)
        {
            err = "upstream is stopping";
            return false;
        }
        dead_ = false;
        responses_.clear();
    }

    if (transport_ == Transport::Stdio)
    {
        UpstreamSecurityConfig sec_snap;
        {
            std::lock_guard<std::mutex> lock(mu_);
            sec_snap = sec_;
        }
        if (!job_.Create(sec_snap.job))
        {
            err = "could not create Job Object for upstream";
            return false;
        }
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
        if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0) || !CreatePipe(&err_r, &err_w, &sa, 0))
        {
            for (HANDLE h : {in_r, in_w, out_r, out_w, err_r, err_w})
                if (h) CloseHandle(h);
            job_.Close();
            err = "CreatePipe failed for upstream";
            return false;
        }
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

        HANDLE inherit[3] = {in_r, out_w, err_w};
        SIZE_T attr_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<BYTE> attr_buf(attr_size);
        auto attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attr_buf.data();
        bool init_ok = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) != FALSE;
        bool attrs_ok = init_ok &&
                        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                  inherit, sizeof(inherit), nullptr, nullptr) != FALSE;
        if (!attrs_ok)
        {
            if (init_ok) DeleteProcThreadAttributeList(attrs);
            for (HANDLE h : {in_r, in_w, out_r, out_w, err_r, err_w})
                CloseHandle(h);
            job_.Close();
            err = "UpdateProcThreadAttribute failed for upstream";
            return false;
        }

        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.StartupInfo.wShowWindow = SW_HIDE;
        si.StartupInfo.hStdInput = in_r;
        si.StartupInfo.hStdOutput = out_w;
        si.StartupInfo.hStdError = err_w;
        si.lpAttributeList = attrs;

        std::wstring env_block = isolation::BuildSanitizedEnvBlock(sec_snap.sanitize_env, env_);
        std::vector<wchar_t> cmd(command_line_.begin(), command_line_.end());
        cmd.push_back(L'\0');
        PROCESS_INFORMATION pi{};
        DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
        BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags,
                                 (LPVOID)env_block.data(), cwd_.empty() ? nullptr : cwd_.c_str(),
                                 &si.StartupInfo, &pi);
        DWORD spawn_err = GetLastError();
        if (attrs_ok)
            DeleteProcThreadAttributeList(attrs);
        CloseHandle(in_r);
        CloseHandle(out_w);
        CloseHandle(err_w);
        if (!ok)
        {
            CloseHandle(in_w);
            CloseHandle(out_r);
            CloseHandle(err_r);
            job_.Close();
            err = "failed to spawn upstream (Win32 error " + std::to_string((unsigned long)spawn_err) +
                  "): " + enc::WideToUtf8(command_line_);
            return false;
        }
        job_.Assign(pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        {
            std::lock_guard<std::mutex> lock(mu_);
            child_proc_ = pi.hProcess;
            child_pid_ = pi.dwProcessId;
            pipe_in_w_ = in_w;
            pipe_out_r_ = out_r;
            pipe_err_r_ = err_r;
            stderr_tail_.clear();
        }
        reader_ = std::thread([this, out_r] { ReaderLoop(out_r, INVALID_SOCKET); });
        stderr_reader_ = std::thread([this, err_r] { StderrLoop(err_r); });
        return true;
    }

    if (transport_ == Transport::Tcp)
    {
        struct addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        std::string port_str = std::to_string((unsigned)tcp_port_);
        if (getaddrinfo(tcp_host_.c_str(), port_str.c_str(), &hints, &res) != 0 || !res)
        {
            err = "could not resolve upstream host " + tcp_host_;
            return false;
        }
        SOCKET s = INVALID_SOCKET;
        for (struct addrinfo *it = res; it; it = it->ai_next)
        {
            s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            if (connect(s, it->ai_addr, (int)it->ai_addrlen) == 0) break;
            closesocket(s);
            s = INVALID_SOCKET;
        }
        freeaddrinfo(res);
        if (s == INVALID_SOCKET)
        {
            err = "could not connect to upstream " + tcp_host_ + ":" + port_str;
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            sock_ = s;
        }
        if (!tcp_token_.empty())
        {
            // Optional token handshake compatible with Rust `ahk --serve`: send {"token":...},
            // expect {"ok":true} before JSON-RPC traffic.
            json::Value tok = json::Value::Object();
            tok.Set("token", json::Value::String(tcp_token_));
            if (!SendLine(json::Dump(tok), err))
            {
                DisconnectLocked();
                return false;
            }
            std::string line;
            char ch;
            DWORD to = startup_timeout_ms_;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));
            while (line.size() < 4096 && recv(s, &ch, 1, 0) == 1 && ch != '\n')
                line.push_back(ch);
            DWORD inf = 0;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&inf, sizeof(inf));
            json::Value doc;
            if (!json::Parse(TrimAscii(line), doc) || !doc.find("ok") || !doc.find("ok")->AsBool(false))
            {
                err = "upstream TCP token handshake rejected";
                DisconnectLocked();
                return false;
            }
        }
        reader_ = std::thread([this, s] { ReaderLoop(nullptr, s); });
        return true;
    }

    // Streamable HTTP
    bool is_loopback = (_wcsicmp(http_host_.c_str(), L"127.0.0.1") == 0 ||
                        _wcsicmp(http_host_.c_str(), L"localhost") == 0 ||
                        http_host_ == L"::1");
    DWORD proxy_type = is_loopback ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    HINTERNET ses = WinHttpOpen(L"ahk-mcp/2.0", proxy_type,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses && !is_loopback)
        ses = WinHttpOpen(L"ahk-mcp/2.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses)
    {
        err = "WinHttpOpen failed";
        return false;
    }
    HINTERNET con = WinHttpConnect(ses, http_host_.c_str(), (INTERNET_PORT)http_port_, 0);
    if (!con)
    {
        WinHttpCloseHandle(ses);
        err = "WinHttpConnect failed for " + enc::WideToUtf8(http_host_);
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    http_session_ = ses;
    http_connect_ = con;
    http_session_id_.clear();
    return true;
}

void UpstreamClient::DisconnectLocked()
{
    HANDLE proc = nullptr;
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(mu_);
        connected_ = false;
        dead_ = true;
        proc = child_proc_;
        s = sock_;
        sock_ = INVALID_SOCKET;
    }
    cv_.notify_all();

    if (proc)
    {
        job_.TerminateAll(1);
        TerminateProcess(proc, 1);
        WaitForSingleObject(proc, 2000);
    }
    if (s != INVALID_SOCKET)
        shutdown(s, SD_BOTH);
    if (reader_.joinable())
    {
        if (s == INVALID_SOCKET)
            CancelSynchronousIo(reader_.native_handle());
        reader_.join();
    }
    if (s != INVALID_SOCKET)
        closesocket(s);
    if (stderr_reader_.joinable())
    {
        CancelSynchronousIo(stderr_reader_.native_handle());
        stderr_reader_.join();
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (pipe_in_w_) { CloseHandle(pipe_in_w_); pipe_in_w_ = nullptr; }
    if (pipe_out_r_) { CloseHandle(pipe_out_r_); pipe_out_r_ = nullptr; }
    if (pipe_err_r_) { CloseHandle(pipe_err_r_); pipe_err_r_ = nullptr; }
    if (child_proc_) { CloseHandle(child_proc_); child_proc_ = nullptr; }
    child_pid_ = 0;
    job_.Close();
    if (http_connect_) { WinHttpCloseHandle((HINTERNET)http_connect_); http_connect_ = nullptr; }
    if (http_session_) { WinHttpCloseHandle((HINTERNET)http_session_); http_session_ = nullptr; }
    http_session_id_.clear();
    responses_.clear();
}

bool UpstreamClient::HttpPost(const std::string &body, int64_t want_id, DWORD timeout_ms,
                              json::Value &out_msg, bool &out_has_msg, std::string &err)
{
    out_has_msg = false;
    HINTERNET con;
    std::string session_id;
    {
        std::lock_guard<std::mutex> lock(mu_);
        con = (HINTERNET)http_connect_;
        session_id = http_session_id_;
    }
    if (!con)
    {
        err = "upstream HTTP connection not open";
        return false;
    }
    std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json, text/event-stream\r\n";
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!protocol_version_.empty())
            headers += L"MCP-Protocol-Version: " + enc::Utf8ToWide(protocol_version_) + L"\r\n";
    }
    if (!session_id.empty())
        headers += L"Mcp-Session-Id: " + enc::Utf8ToWide(session_id) + L"\r\n";
    for (const auto &h : http_headers_)
        headers += enc::Utf8ToWide(h.first) + L": " + enc::Utf8ToWide(h.second) + L"\r\n";

    HINTERNET req = nullptr;
    BOOL ok = FALSE;
    DWORD send_err = 0;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        req = WinHttpOpenRequest(con, L"POST", http_path_.c_str(), nullptr, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, http_secure_ ? WINHTTP_FLAG_SECURE : 0);
        if (!req)
        {
            err = "WinHttpOpenRequest failed";
            return false;
        }
        WinHttpSetTimeouts(req, 10000, 10000, (int)timeout_ms, (int)timeout_ms);
        ok = WinHttpSendRequest(req, headers.c_str(), (DWORD)-1L, (LPVOID)body.data(), (DWORD)body.size(),
                                (DWORD)body.size(), 0) &&
             WinHttpReceiveResponse(req, nullptr);
        if (ok)
            break;
        send_err = GetLastError();
        WinHttpCloseHandle(req);
        req = nullptr;
        // A pooled keep-alive socket the server already closed fails with CONNECTION_ERROR before
        // the request is processed; retry exactly once on a fresh connection.
        if (send_err != ERROR_WINHTTP_CONNECTION_ERROR)
            break;
    }
    if (!ok)
    {
        err = (send_err == ERROR_WINHTTP_TIMEOUT) ? "upstream HTTP request timed out"
                                                  : "upstream HTTP request failed (WinHTTP error " + std::to_string((unsigned long)send_err) + ")";
        return false;
    }

    DWORD status = 0, len = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &len, WINHTTP_NO_HEADER_INDEX);
    wchar_t hbuf[1024];
    len = sizeof(hbuf);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, L"Mcp-Session-Id", hbuf, &len, WINHTTP_NO_HEADER_INDEX))
    {
        std::lock_guard<std::mutex> lock(mu_);
        http_session_id_ = enc::WideToUtf8(std::wstring(hbuf, len / sizeof(wchar_t)));
    }
    std::string ctype;
    len = sizeof(hbuf);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, hbuf, &len, WINHTTP_NO_HEADER_INDEX))
        ctype = enc::ToLowerAscii(enc::WideToUtf8(std::wstring(hbuf, len / sizeof(wchar_t))));
    bool is_sse = ctype.find("text/event-stream") != std::string::npos;

    size_t cap = 16ULL * 1024 * 1024;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cap = std::max<size_t>(4096, sec_.max_frame_bytes);
    }
    std::vector<json::Value> deferred;
    std::string acc, sse_buf;
    bool done = false;
    bool frame_overflow = false;
    auto consume_message = [&](const std::string &data) {
        json::Value m;
        if (!json::Parse(TrimAscii(data), m))
            return;
        std::vector<json::Value> msgs;
        if (m.IsArray()) msgs = m.items; else msgs.push_back(std::move(m));
        for (auto &one : msgs)
        {
            if (!one.IsObject()) continue;
            if (one.find("method")) { deferred.push_back(one); continue; }
            const json::Value *idv = one.find("id");
            if (want_id >= 0 && idv && idv->IsNumber() && idv->AsInt64(-1) == want_id)
            {
                out_msg = one;
                out_has_msg = true;
                done = true;
            }
        }
    };
    for (;;)
    {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0)
            break;
        std::string chunk(avail, '\0');
        DWORD rd = 0;
        if (!WinHttpReadData(req, &chunk[0], avail, &rd) || rd == 0)
            break;
        chunk.resize(rd);
        if (!is_sse)
        {
            acc += chunk;
            if (acc.size() > cap)
            {
                frame_overflow = true;
                break;
            }
            continue;
        }
        sse_buf += chunk;
        if (sse_buf.size() > cap)
        {
            frame_overflow = true;
            break;
        }
        for (;;)
        {
            size_t p1 = sse_buf.find("\n\n");
            size_t p2 = sse_buf.find("\r\n\r\n");
            size_t pos = std::min(p1, p2);
            if (pos == std::string::npos) break;
            size_t sep = (pos == p2 && p2 != std::string::npos && (p1 == std::string::npos || p2 <= p1)) ? 4 : 2;
            std::string ev = sse_buf.substr(0, pos);
            sse_buf.erase(0, pos + sep);
            std::string data;
            size_t start = 0;
            while (start <= ev.size())
            {
                size_t e = ev.find('\n', start);
                std::string ln = ev.substr(start, e == std::string::npos ? std::string::npos : e - start);
                if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                if (ln.rfind("data:", 0) == 0)
                {
                    std::string d = ln.substr(5);
                    if (!d.empty() && d[0] == ' ') d.erase(0, 1);
                    if (!data.empty()) data += '\n';
                    data += d;
                }
                if (e == std::string::npos) break;
                start = e + 1;
            }
            if (!data.empty())
                consume_message(data);
            if (done) break;
        }
        if (done) break;
    }
    WinHttpCloseHandle(req);

    if (frame_overflow)
    {
        err = "upstream HTTP response exceeded max_frame_bytes";
        return false;
    }
    if (!is_sse && !acc.empty() && status < 400)
        consume_message(acc);
    for (const auto &m : deferred)
        HandleServerMessage(m);

    if (status == 404 && !session_id.empty())
    {
        std::lock_guard<std::mutex> lock(mu_);
        http_session_id_.clear();
        connected_ = false;
        err = "upstream HTTP session expired (404)";
        return false;
    }
    if (status >= 400)
    {
        err = "upstream HTTP " + std::to_string((unsigned long)status);
        if (!acc.empty()) err += ": " + acc.substr(0, 300);
        return false;
    }
    if (want_id >= 0 && !out_has_msg)
    {
        err = "upstream HTTP response did not contain reply for request " + std::to_string((long long)want_id);
        return false;
    }
    return true;
}

bool UpstreamClient::RpcLocked(const std::string &method, const json::Value &params, DWORD timeout_ms,
                               json::Value &out_result, std::string &err)
{
    int64_t rid;
    {
        std::lock_guard<std::mutex> lock(mu_);
        rid = next_id_++;
    }
    json::Value req = json::Value::Object();
    req.Set("jsonrpc", json::Value::String("2.0"));
    req.Set("id", json::Value::Int(rid));
    req.Set("method", json::Value::String(method));
    req.Set("params", params);

    json::Value msg;
    if (transport_ == Transport::Http)
    {
        bool has = false;
        if (!HttpPost(json::Dump(req), rid, timeout_ms, msg, has, err))
            return false;
    }
    else
    {
        if (!SendLine(json::Dump(req), err))
            return false;
        std::unique_lock<std::mutex> lock(mu_);
        bool got = cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
            return responses_.count(rid) > 0 || dead_ || stopping_;
        });
        auto it = responses_.find(rid);
        if (it != responses_.end())
        {
            msg = std::move(it->second);
            responses_.erase(it);
        }
        else
        {
            if (!got)
            {
                lock.unlock();
                json::Value cp = json::Value::Object();
                cp.Set("requestId", json::Value::Int(rid));
                cp.Set("reason", json::Value::String("timeout"));
                std::string ignore;
                NotifyLocked("notifications/cancelled", cp, ignore);
                err = "upstream '" + method + "' timed out after " + std::to_string((unsigned long)timeout_ms) + " ms";
            }
            else
            {
                err = last_error_.empty() ? "upstream disconnected" : last_error_;
            }
            return false;
        }
    }

    if (msg.find("error"))
    {
        err = ErrorMessageOf(msg);
        return false;
    }
    if (const json::Value *rv = msg.find("result"))
    {
        out_result = *rv;
        return true;
    }
    err = "upstream reply missing result";
    return false;
}

bool UpstreamClient::NotifyLocked(const std::string &method, const json::Value &params, std::string &err)
{
    json::Value n = json::Value::Object();
    n.Set("jsonrpc", json::Value::String("2.0"));
    n.Set("method", json::Value::String(method));
    if (!params.IsNull())
        n.Set("params", params);
    if (transport_ == Transport::Http)
    {
        json::Value dummy;
        bool has = false;
        return HttpPost(json::Dump(n), -1, 10000, dummy, has, err);
    }
    return SendLine(json::Dump(n), err);
}

bool UpstreamClient::ListToolsLocked(std::string &err)
{
    std::vector<UpstreamTool> tools;
    std::set<std::string> seen;
    std::set<std::string> inc(include_.begin(), include_.end());
    std::set<std::string> exc(exclude_.begin(), exclude_.end());
    std::string cursor;
    for (int page = 0; page < 64; ++page)
    {
        json::Value params = json::Value::Object();
        if (!cursor.empty())
            params.Set("cursor", json::Value::String(cursor));
        json::Value res;
        if (!RpcLocked("tools/list", params, startup_timeout_ms_, res, err))
            return false;
        if (const json::Value *tl = res.find("tools"))
        {
            if (tl->IsArray())
            {
                for (const auto &t : tl->items)
                {
                    const json::Value *nv = t.find("name");
                    if (!nv || !nv->IsString()) continue;
                    std::string orig = nv->AsString();
                    if (!inc.empty() && !inc.count(orig)) continue;
                    if (exc.count(orig)) continue;
                    std::string safe = orig;
                    for (auto &ch : safe)
                    {
                        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
                        if (!ok) ch = '_';
                    }
                    std::string exposed = prefix_ + "__" + safe;
                    if (!IsValidIdent(exposed, 64) || seen.count(exposed))
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        last_error_ = "skipped tool '" + orig + "': exposed name '" + exposed + "' exceeds 64 chars or collides";
                        continue;
                    }
                    seen.insert(exposed);
                    UpstreamTool ut;
                    ut.exposed = exposed;
                    ut.original = orig;
                    ut.definition = t;
                    ut.definition.Set("name", json::Value::String(exposed));
                    std::string desc = t.find("description") ? t.find("description")->AsString() : std::string();
                    ut.definition.Set("description", json::Value::String("[" + name_ + "] " + desc));
                    if (!t.find("inputSchema") || !t.find("inputSchema")->IsObject())
                    {
                        json::Value schema = json::Value::Object();
                        schema.Set("type", json::Value::String("object"));
                        ut.definition.Set("inputSchema", std::move(schema));
                    }
                    tools.push_back(std::move(ut));
                }
            }
        }
        const json::Value *nc = res.find("nextCursor");
        cursor = (nc && nc->IsString()) ? nc->AsString() : std::string();
        if (cursor.empty())
            break;
    }
    std::lock_guard<std::mutex> lock(mu_);
    tools_ = std::move(tools);
    return true;
}

bool UpstreamClient::StartLocked(std::string &err)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (connected_ && !dead_)
            return true;
    }
    DisconnectLocked();
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_)
        {
            err = "upstream is stopping";
            return false;
        }
        protocol_version_.clear();
        server_info_ = json::Value();
    }
    if (!ConnectLocked(err))
    {
        std::lock_guard<std::mutex> lock(mu_);
        last_error_ = err;
        return false;
    }

    json::Value init = json::Value::Object();
    init.Set("protocolVersion", json::Value::String(kClientProtocolVersion));
    init.Set("capabilities", json::Value::Object());
    json::Value ci = json::Value::Object();
    ci.Set("name", json::Value::String("ahk-mcp"));
    ci.Set("version", json::Value::String("2.0.0"));
    init.Set("clientInfo", std::move(ci));
    json::Value init_res;
    if (!RpcLocked("initialize", init, startup_timeout_ms_, init_res, err))
    {
        std::string tail;
        {
            std::lock_guard<std::mutex> lock(mu_);
            tail = stderr_tail_;
        }
        err = "initialize failed: " + err;
        if (!tail.empty())
            err += " | stderr: " + TrimAscii(tail.size() > 400 ? tail.substr(tail.size() - 400) : tail);
        DisconnectLocked();
        std::lock_guard<std::mutex> lock(mu_);
        last_error_ = err;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (const json::Value *pv = init_res.find("protocolVersion"))
            protocol_version_ = pv->AsString();
        if (const json::Value *si = init_res.find("serverInfo"))
            server_info_ = *si;
    }
    std::string nerr;
    NotifyLocked("notifications/initialized", json::Value(), nerr);

    if (!ListToolsLocked(err))
    {
        err = "tools/list failed: " + err;
        DisconnectLocked();
        std::lock_guard<std::mutex> lock(mu_);
        last_error_ = err;
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    connected_ = true;
    dead_ = false;
    last_error_.clear();
    return true;
}

bool UpstreamClient::Start(std::string &err)
{
    std::lock_guard<std::mutex> cl(call_mu_);
    return StartLocked(err);
}

void UpstreamClient::Revive()
{
    std::lock_guard<std::mutex> lock(mu_);
    stopping_ = false;
}

void UpstreamClient::Stop()
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopping_ = true;
    }
    cv_.notify_all();
    // Kill transport first so any in-flight RPC holding call_mu_ wakes up.
    HANDLE proc = nullptr;
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(mu_);
        proc = child_proc_;
        s = sock_;
    }
    if (proc)
        TerminateProcess(proc, 1);
    if (s != INVALID_SOCKET)
        shutdown(s, SD_BOTH);
    std::lock_guard<std::mutex> cl(call_mu_);
    DisconnectLocked();
    std::lock_guard<std::mutex> lock(mu_);
    tools_.clear();
}

bool UpstreamClient::RefreshTools(std::string &err)
{
    std::lock_guard<std::mutex> cl(call_mu_);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!connected_ || dead_)
        {
            err = "upstream not connected";
            return false;
        }
    }
    return ListToolsLocked(err);
}

bool UpstreamClient::CallTool(const std::string &tool, const json::Value &args, DWORD timeout_ms,
                              json::Value &out_result, std::string &err)
{
    std::lock_guard<std::mutex> cl(call_mu_);
    bool need_start;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_)
        {
            err = "upstream is stopped";
            return false;
        }
        need_start = !connected_ || dead_;
    }
    if (need_start)
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++restarts_;
        }
        if (!StartLocked(err))
            return false;
    }
    json::Value params = json::Value::Object();
    params.Set("name", json::Value::String(tool));
    params.Set("arguments", args.IsObject() ? args : json::Value::Object());
    return RpcLocked("tools/call", params, timeout_ms ? timeout_ms : timeout_ms_, out_result, err);
}

std::vector<UpstreamTool> UpstreamClient::Tools() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return tools_;
}

json::Value UpstreamClient::Status() const
{
    std::lock_guard<std::mutex> lock(mu_);
    json::Value o = json::Value::Object();
    o.Set("name", json::Value::String(name_));
    o.Set("prefix", json::Value::String(prefix_));
    const char *tname = transport_ == Transport::Stdio ? "stdio" : transport_ == Transport::Tcp ? "tcp" : "http";
    o.Set("transport", json::Value::String(tname));
    if (transport_ == Transport::Stdio)
        o.Set("commandLine", json::Value::String(enc::WideToUtf8(command_line_)));
    else if (transport_ == Transport::Tcp)
        o.Set("endpoint", json::Value::String(tcp_host_ + ":" + std::to_string((unsigned)tcp_port_)));
    else
        o.Set("url", json::Value::String(StrField(spec_, "url")));
    o.Set("enabled", json::Value::Bool(enabled_));
    o.Set("exposure", json::Value::String(exposure_.empty() ? "auto" : exposure_));
    o.Set("connected", json::Value::Bool(connected_ && !dead_));
    if (child_pid_)
        o.Set("pid", json::Value::Int((int64_t)child_pid_));
    if (!protocol_version_.empty())
        o.Set("protocolVersion", json::Value::String(protocol_version_));
    if (server_info_.IsObject())
        o.Set("serverInfo", server_info_);
    o.Set("toolCount", json::Value::Int((int64_t)tools_.size()));
    o.Set("restarts", json::Value::Int(restarts_));
    o.Set("timeoutMs", json::Value::Int((int64_t)timeout_ms_));
    if (!last_error_.empty())
        o.Set("lastError", json::Value::String(last_error_));
    if (!stderr_tail_.empty())
    {
        std::string tail = stderr_tail_.size() > 2048 ? stderr_tail_.substr(stderr_tail_.size() - 2048) : stderr_tail_;
        o.Set("stderrTail", json::Value::String(tail));
    }
    return o;
}

std::string UpstreamClient::EffectiveExposure(bool compact_profile) const
{
    if (!exposure_.empty())
        return exposure_;
    return compact_profile ? "deferred" : "direct";
}

// ---------------------------------------------------------------------------
// UpstreamManager
// ---------------------------------------------------------------------------

UpstreamManager::~UpstreamManager()
{
    StopAll();
}

std::shared_ptr<UpstreamClient> UpstreamManager::FindLocked(const std::string &name) const
{
    for (const auto &c : clients_)
        if (c->Name() == name)
            return c;
    return nullptr;
}

void UpstreamManager::AddWarning(const std::string &w)
{
    std::lock_guard<std::mutex> lock(mu_);
    warnings_.push_back(w);
}

void UpstreamManager::PruneStartersLocked()
{
    for (auto it = starters_.begin(); it != starters_.end();)
    {
        if (it->done && it->done->load())
        {
            if (it->thread.joinable() && it->thread.get_id() != std::this_thread::get_id())
            {
                it->thread.join();
                it = starters_.erase(it);
                continue;
            }
        }
        ++it;
    }
}

void UpstreamManager::SpawnStarterLocked(std::function<void()> fn)
{
    PruneStartersLocked();
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread th([fn = std::move(fn), done]() mutable {
        fn();
        done->store(true);
    });
    starters_.push_back(StarterTask{std::move(th), std::move(done)});
}

void UpstreamManager::LaunchRefresh(const std::string &name)
{
    std::lock_guard<std::mutex> lock(mu_);
    SpawnStarterLocked([this, name] {
        std::string err;
        Refresh(name, err);
    });
}

bool UpstreamManager::Add(const std::string &name, const json::Value &spec, bool start_now, std::string &err)
{
    UpstreamSecurityConfig sec_snap;
    {
        std::lock_guard<std::mutex> lock(mu_);
        sec_snap = sec_;
    }
    std::unique_ptr<UpstreamClient> made = UpstreamClient::Create(name, spec, hub_depth_, err, sec_snap);
    if (!made)
        return false;
    std::shared_ptr<UpstreamClient> client(made.release());
    for (const auto &r : reserved_)
    {
        if (client->Prefix() + "__" == r.substr(0, client->Prefix().size() + 2))
        {
            err = "prefix '" + client->Prefix() + "' collides with built-in tool '" + r + "'";
            return false;
        }
    }
    client->SetToolsChangedCallback([this](const std::string &n) { LaunchRefresh(n); });

    std::shared_ptr<UpstreamClient> old;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto &c : clients_)
        {
            if (c->Name() != name && c->Prefix() == client->Prefix())
            {
                err = "prefix '" + client->Prefix() + "' already used by upstream '" + c->Name() + "'";
                return false;
            }
        }
        for (auto &c : clients_)
        {
            if (c->Name() == name)
            {
                old = c;
                c = client;
                break;
            }
        }
        if (!old)
            clients_.push_back(client);
    }
    if (old)
        old->Stop();

    if (start_now && client->Enabled())
    {
        std::string serr;
        if (!client->Start(serr))
            err = serr; // keep registered; status exposes lastError
        NotifyIfToolsChanged();
    }
    return true;
}

bool UpstreamManager::Remove(const std::string &name)
{
    std::shared_ptr<UpstreamClient> victim;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = clients_.begin(); it != clients_.end(); ++it)
        {
            if ((*it)->Name() == name)
            {
                victim = *it;
                clients_.erase(it);
                break;
            }
        }
    }
    if (!victim)
        return false;
    victim->Stop();
    NotifyIfToolsChanged();
    return true;
}

bool UpstreamManager::Restart(const std::string &name, std::string &err)
{
    std::shared_ptr<UpstreamClient> c;
    {
        std::lock_guard<std::mutex> lock(mu_);
        c = FindLocked(name);
    }
    if (!c)
    {
        err = "unknown upstream '" + name + "'";
        return false;
    }
    c->Stop();
    c->Revive();
    bool ok = c->Start(err);
    NotifyIfToolsChanged();
    return ok;
}

bool UpstreamManager::Refresh(const std::string &name, std::string &err)
{
    std::shared_ptr<UpstreamClient> c;
    {
        std::lock_guard<std::mutex> lock(mu_);
        c = FindLocked(name);
    }
    if (!c)
    {
        err = "unknown upstream '" + name + "'";
        return false;
    }
    bool ok = c->RefreshTools(err);
    NotifyIfToolsChanged();
    return ok;
}

void UpstreamManager::LoadFromJson(const json::Value &obj, std::vector<std::string> &warnings)
{
    if (!obj.IsObject())
    {
        warnings.push_back("'upstreams' must be an object of {name: spec}");
        return;
    }
    for (const auto &m : obj.members)
    {
        std::string err;
        if (!Add(m.first, m.second, false, err))
            warnings.push_back("upstream '" + m.first + "': " + err);
    }
}

void UpstreamManager::StartAllAsync()
{
    std::vector<std::shared_ptr<UpstreamClient>> todo;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto &c : clients_)
            if (c->Enabled())
                todo.push_back(c);
        pending_starts_ += (int)todo.size();
    }
    for (auto &c : todo)
    {
        std::lock_guard<std::mutex> lock(mu_);
        SpawnStarterLocked([this, c] {
            std::string err;
            c->Start(err);
            {
                std::lock_guard<std::mutex> l2(mu_);
                --pending_starts_;
            }
            start_cv_.notify_all();
            NotifyIfToolsChanged();
        });
    }
}

void UpstreamManager::WaitInitial(DWORD max_ms)
{
    std::unique_lock<std::mutex> lock(mu_);
    start_cv_.wait_for(lock, std::chrono::milliseconds(max_ms), [&] { return pending_starts_ <= 0; });
}

void UpstreamManager::SetCompactProfile(bool compact)
{
    std::lock_guard<std::mutex> lock(mu_);
    compact_profile_ = compact;
}

bool UpstreamManager::CompactProfile() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return compact_profile_;
}

void UpstreamManager::SetSecurityConfig(const UpstreamSecurityConfig &sec)
{
    std::lock_guard<std::mutex> lock(mu_);
    sec_ = sec;
    for (auto &c : clients_)
        c->SetSecurityConfig(sec_);
}

std::string UpstreamManager::ToolSignatureLocked() const
{
    std::vector<std::string> names;
    for (const auto &c : clients_)
    {
        if (c->EffectiveExposure(compact_profile_) != "direct")
            continue;
        for (const auto &t : c->Tools())
            names.push_back(t.exposed);
    }
    std::sort(names.begin(), names.end());
    std::string sig;
    for (const auto &n : names)
    {
        sig += n;
        sig += '\n';
    }
    return sig;
}

void UpstreamManager::NotifyIfToolsChanged()
{
    std::function<void()> fn;
    std::function<void()> cat_cb;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cat_cb = catalog_cb_;
        std::string sig = ToolSignatureLocked();
        if (sig != last_signature_)
        {
            last_signature_ = sig;
            fn = notifier_;
        }
    }
    if (cat_cb)
        cat_cb();
    if (fn)
        fn();
}

bool UpstreamManager::IsUpstreamTool(const std::string &exposed) const
{
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto &c : clients_)
    {
        if (exposed.size() <= c->Prefix().size() + 2 || exposed.compare(0, c->Prefix().size() + 2, c->Prefix() + "__") != 0)
            continue;
        return true;
    }
    return false;
}

void UpstreamManager::AppendTools(json::Value &tools_array) const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::set<std::string> reserved(reserved_.begin(), reserved_.end());
    for (const auto &c : clients_)
    {
        if (c->EffectiveExposure(compact_profile_) != "direct")
            continue;
        for (const auto &t : c->Tools())
        {
            if (reserved.count(t.exposed))
                continue;
            tools_array.Push(t.definition);
        }
    }
    const_cast<UpstreamManager *>(this)->last_signature_ = ToolSignatureLocked();
}

std::vector<UpstreamToolMeta> UpstreamManager::AllToolsMeta() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::set<std::string> reserved(reserved_.begin(), reserved_.end());
    std::vector<UpstreamToolMeta> out;
    for (const auto &c : clients_)
    {
        if (!c->Enabled())
            continue;
        std::string eff = c->EffectiveExposure(compact_profile_);
        for (const auto &t : c->Tools())
        {
            if (reserved.count(t.exposed))
                continue;
            UpstreamToolMeta meta;
            meta.exposed = t.exposed;
            meta.original = t.original;
            meta.upstream = c->Name();
            meta.exposure = eff;
            meta.definition = t.definition;
            out.push_back(std::move(meta));
        }
    }
    return out;
}

json::Value UpstreamManager::CallExposed(const std::string &exposed, const json::Value &args, DWORD timeout_ms)
{
    std::shared_ptr<UpstreamClient> client;
    std::string original;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto &c : clients_)
        {
            std::string pfx = c->Prefix() + "__";
            if (exposed.size() <= pfx.size() || exposed.compare(0, pfx.size(), pfx) != 0)
                continue;
            client = c;
            original = exposed.substr(pfx.size());
            for (const auto &t : c->Tools())
            {
                if (t.exposed == exposed)
                {
                    original = t.original;
                    break;
                }
            }
            break;
        }
    }
    if (!client)
        return TextResult("unknown upstream tool: " + exposed, true);
    if (!client->Enabled())
        return TextResult("upstream '" + client->Name() + "' is disabled", true);
    json::Value res;
    std::string err;
    if (!client->CallTool(original, args, timeout_ms, res, err))
        return TextResult("upstream '" + client->Name() + "' error: " + err, true);
    if (!res.IsObject())
        return TextResult(json::Dump(res), false);
    if (!res.find("content"))
        res.Set("content", json::Value::Array());
    return res;
}

bool UpstreamManager::CallDirect(const std::string &name, const std::string &tool, const json::Value &args,
                                 DWORD timeout_ms, json::Value &out_result, std::string &err)
{
    std::shared_ptr<UpstreamClient> c;
    {
        std::lock_guard<std::mutex> lock(mu_);
        c = FindLocked(name);
    }
    if (!c)
    {
        err = "unknown upstream '" + name + "'";
        return false;
    }
    if (!c->Enabled())
    {
        err = "upstream '" + name + "' is disabled";
        return false;
    }
    bool ok = c->CallTool(tool, args, timeout_ms, out_result, err);
    NotifyIfToolsChanged();
    return ok;
}

json::Value UpstreamManager::StatusJson(bool include_tools) const
{
    std::vector<std::shared_ptr<UpstreamClient>> snap;
    json::Value out = json::Value::Object();
    {
        std::lock_guard<std::mutex> lock(mu_);
        snap = clients_;
        out.Set("hubDepth", json::Value::Int(hub_depth_));
        if (!warnings_.empty())
        {
            json::Value w = json::Value::Array();
            for (const auto &s : warnings_)
                w.Push(json::Value::String(s));
            out.Set("warnings", std::move(w));
        }
    }
    json::Value arr = json::Value::Array();
    for (const auto &c : snap)
    {
        json::Value st = c->Status();
        if (include_tools)
        {
            json::Value tl = json::Value::Array();
            for (const auto &t : c->Tools())
            {
                json::Value te = json::Value::Object();
                te.Set("name", json::Value::String(t.exposed));
                te.Set("upstreamName", json::Value::String(t.original));
                if (const json::Value *d = t.definition.find("description"))
                    te.Set("description", *d);
                tl.Push(std::move(te));
            }
            st.Set("tools", std::move(tl));
        }
        arr.Push(std::move(st));
    }
    out.Set("upstreams", std::move(arr));
    return out;
}

json::Value UpstreamManager::SpecsJson() const
{
    std::lock_guard<std::mutex> lock(mu_);
    json::Value o = json::Value::Object();
    for (const auto &c : clients_)
        o.Set(c->Name(), c->Spec());
    return o;
}

std::vector<std::string> UpstreamManager::Names() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> n;
    for (const auto &c : clients_)
        n.push_back(c->Name());
    return n;
}

bool UpstreamManager::SaveToConfig(const std::wstring &path, std::string &err) const
{
    if (path.empty())
    {
        err = "config path cannot be empty";
        return false;
    }
    json::Value root = json::Value::Object();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 4 * 1024 * 1024)
        {
            std::string raw((size_t)sz.QuadPart, '\0');
            DWORD rd = 0;
            if (ReadFile(h, &raw[0], (DWORD)raw.size(), &rd, nullptr))
            {
                raw.resize(rd);
                json::Value doc;
                if (json::Parse(raw, doc) && doc.IsObject())
                    root = std::move(doc);
            }
        }
        CloseHandle(h);
    }
    // Normalize: the hub always writes `upstreams` (drop the `mcpServers` alias to avoid duplicates).
    for (auto it = root.members.begin(); it != root.members.end(); ++it)
    {
        if (it->first == "mcpServers")
        {
            root.members.erase(it);
            break;
        }
    }
    root.Set("upstreams", SpecsJson());
    std::string text = json::DumpPretty(root, 2);
    h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        err = "cannot open config file for writing: " + enc::WideToUtf8(path);
        return false;
    }
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, text.data(), (DWORD)text.size(), &wrote, nullptr);
    CloseHandle(h);
    if (!ok || wrote != text.size())
    {
        err = "failed writing config file: " + enc::WideToUtf8(path);
        return false;
    }
    return true;
}

void UpstreamManager::StopAll()
{
    std::vector<std::shared_ptr<UpstreamClient>> snap;
    {
        std::lock_guard<std::mutex> lock(mu_);
        snap = clients_;
        notifier_ = nullptr;
        catalog_cb_ = nullptr;
    }
    for (auto &c : snap)
        c->Stop();
    for (;;)
    {
        std::vector<StarterTask> tasks;
        {
            std::lock_guard<std::mutex> lock(mu_);
            tasks.swap(starters_);
        }
        if (tasks.empty())
            break;
        for (auto &tk : tasks)
            if (tk.thread.joinable())
                tk.thread.join();
    }
}

} // namespace hub
