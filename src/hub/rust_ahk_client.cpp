// SPDX-License-Identifier: AGPL-3.0-only
// Clean-room MCP client bridge for communicating with sibling Rust `ahk`
// (`ahk --mcp` over stdio or `ahk --serve` over token-authenticated TCP).

#include "rust_ahk_client.h"
#include "../common/encoding.h"
#include "../common/pe_info.h"

#include <ws2tcpip.h>
#include <cstdlib>
#include <cstring>

namespace hub {

namespace {

using enc::EnvW;
using enc::FileExistsW;

std::wstring NormalizeFull(const std::wstring &p)
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(p.c_str(), (DWORD)_countof(buf), buf, nullptr);
    return n ? std::wstring(buf, (size_t)n) : p;
}

} // namespace

RustAhkClient::~RustAhkClient()
{
    std::lock_guard<std::mutex> lock(mu_);
    DisconnectLocked();
}

void RustAhkClient::ConfigureStdio(const std::wstring &exe_path)
{
    std::lock_guard<std::mutex> lock(mu_);
    DisconnectLocked();
    if (exe_path.empty())
    {
        mode_ = Mode::None;
        exe_path_.clear();
        return;
    }
    mode_ = Mode::Stdio;
    exe_path_ = NormalizeFull(exe_path);
}

void RustAhkClient::ConfigureTcp(const std::string &host_port, const std::string &token)
{
    std::lock_guard<std::mutex> lock(mu_);
    DisconnectLocked();
    if (host_port.empty())
    {
        mode_ = Mode::None;
        return;
    }
    std::string hp = host_port;
    if (hp.front() == '[')
    {
        size_t rb = hp.find("]:");
        if (rb != std::string::npos && rb > 1)
        {
            tcp_host_ = hp.substr(1, rb - 1);
            unsigned long p = strtoul(hp.substr(rb + 2).c_str(), nullptr, 10);
            tcp_port_ = (p > 0 && p <= 65535) ? (uint16_t)p : 7739;
        }
        else if (hp.back() == ']' && hp.size() > 2)
        {
            tcp_host_ = hp.substr(1, hp.size() - 2);
            tcp_port_ = 7739;
        }
        else
        {
            tcp_host_ = hp;
            tcp_port_ = 7739;
        }
    }
    else
    {
        size_t colon = hp.rfind(':');
        if (colon != std::string::npos && colon > 0)
        {
            tcp_host_ = hp.substr(0, colon);
            unsigned long p = strtoul(hp.substr(colon + 1).c_str(), nullptr, 10);
            tcp_port_ = (p > 0 && p <= 65535) ? (uint16_t)p : 7739;
        }
        else
        {
            tcp_host_ = hp;
            tcp_port_ = 7739;
        }
    }
    if (!token.empty())
        tcp_token_ = token;
    else if (tcp_token_.empty())
        tcp_token_ = enc::WideToUtf8(EnvW(L"AHK_MCP_TOKEN"));
    mode_ = Mode::Tcp;
}

void RustAhkClient::AutoDiscover(const std::wstring &hub_dir)
{
    std::wstring env_tcp = EnvW(L"AHK_MCP_RUST_TCP");
    if (!env_tcp.empty())
    {
        ConfigureTcp(enc::WideToUtf8(env_tcp), enc::WideToUtf8(EnvW(L"AHK_MCP_TOKEN")));
        return;
    }

    std::wstring env_exe = EnvW(L"AHK_MCP_RUST_AHK");
    if (!env_exe.empty())
    {
        ConfigureStdio(env_exe);
        return;
    }

    std::wstring sibling = NormalizeFull(hub_dir + L"\\..\\..\\ahk\\target\\release\\ahk.exe");
    if (FileExistsW(sibling))
        ConfigureStdio(sibling);
}

void RustAhkClient::SetSecurityPolicy(const SecurityPolicy &policy)
{
    std::lock_guard<std::mutex> lock(mu_);
    DisconnectLocked();
    policy_ = policy;
}

SecurityPolicy RustAhkClient::GetSecurityPolicy() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return policy_;
}

bool RustAhkClient::IsConfigured() const
{
    std::lock_guard<std::mutex> lock(mu_);
    if (mode_ == Mode::Stdio)
        return FileExistsW(exe_path_);
    if (mode_ == Mode::Tcp)
        return !tcp_host_.empty() && !tcp_token_.empty();
    return false;
}

std::wstring RustAhkClient::ExePath() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return (mode_ == Mode::Stdio && FileExistsW(exe_path_)) ? exe_path_ : std::wstring();
}

bool RustAhkClient::ParseRustOracleName(const std::string &name, std::string &out_dialect)
{
    std::string low = enc::ToLowerAscii(name);
    if (low == "rust" || low == "rust-v2")
    {
        out_dialect = "v2";
        return true;
    }
    if (low == "rust-v1")
    {
        out_dialect = "v1";
        return true;
    }
    if (low == "rust-v2.1" || low == "rust-v21")
    {
        out_dialect = "v2.1";
        return true;
    }
    if (low == "rust-ks")
    {
        out_dialect = "ks";
        return true;
    }
    if (low == "rust-ks20")
    {
        out_dialect = "ks20";
        return true;
    }
    if (low == "rust-h1")
    {
        out_dialect = "h1";
        return true;
    }
    if (low == "rust-h2")
    {
        out_dialect = "h2";
        return true;
    }
    if (low == "rust-au3" || low == "rust-autoit")
    {
        out_dialect = "au3";
        return true;
    }
    return false;
}

void RustAhkClient::DisconnectLocked()
{
    connected_ = false;
    protocol_version_.clear();
    recv_buf_.clear();
    if (pipe_stdin_w_)
    {
        CloseHandle(pipe_stdin_w_);
        pipe_stdin_w_ = nullptr;
    }
    if (pipe_stdout_r_)
    {
        CloseHandle(pipe_stdout_r_);
        pipe_stdout_r_ = nullptr;
    }
    if (child_proc_)
    {
        TerminateProcess(child_proc_, 0);
        WaitForSingleObject(child_proc_, 500);
        CloseHandle(child_proc_);
        child_proc_ = nullptr;
    }
    job_.Close();
    desk_.Close();
    if (sock_ != INVALID_SOCKET)
    {
        shutdown(sock_, SD_BOTH);
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
}

bool RustAhkClient::SendLineLocked(const std::string &line, std::string &out_err)
{
    std::string wire = line + "\n";
    const char *p = wire.data();
    size_t rem = wire.size();
    while (rem > 0)
    {
        if (mode_ == Mode::Stdio)
        {
            if (!pipe_stdin_w_)
            {
                out_err = "Rust ahk stdio pipe closed";
                return false;
            }
            DWORD wrote = 0;
            if (!WriteFile(pipe_stdin_w_, p, (DWORD)rem, &wrote, nullptr) || wrote == 0)
            {
                out_err = "WriteFile to Rust ahk stdin failed";
                return false;
            }
            p += wrote;
            rem -= wrote;
        }
        else if (mode_ == Mode::Tcp)
        {
            if (sock_ == INVALID_SOCKET)
            {
                out_err = "Rust ahk TCP socket closed";
                return false;
            }
            int sent = send(sock_, p, (int)rem, 0);
            if (sent <= 0)
            {
                out_err = "send to Rust ahk TCP failed";
                return false;
            }
            p += sent;
            rem -= (size_t)sent;
        }
        else
        {
            out_err = "Rust ahk client not configured";
            return false;
        }
    }
    return true;
}

bool RustAhkClient::ReadLineLocked(std::string &out_line, std::string &out_err)
{
    out_line.clear();
    char tmp[8192];
    for (;;)
    {
        size_t nl = recv_buf_.find('\n');
        if (nl != std::string::npos)
        {
            out_line = recv_buf_.substr(0, nl);
            if (!out_line.empty() && out_line.back() == '\r')
                out_line.pop_back();
            recv_buf_.erase(0, nl + 1);
            return true;
        }

        if (mode_ == Mode::Stdio)
        {
            if (!pipe_stdout_r_)
            {
                out_err = "Rust ahk stdout pipe closed";
                return false;
            }
            DWORD rd = 0;
            if (!ReadFile(pipe_stdout_r_, tmp, sizeof(tmp), &rd, nullptr) || rd == 0)
            {
                out_err = "Rust ahk process closed stdout";
                return false;
            }
            recv_buf_.append(tmp, (size_t)rd);
            if (policy_.max_frame_bytes > 0 && recv_buf_.size() > policy_.max_frame_bytes)
            {
                out_err = "Rust ahk MCP reply exceeded max frame size";
                return false;
            }
        }
        else if (mode_ == Mode::Tcp)
        {
            if (sock_ == INVALID_SOCKET)
            {
                out_err = "Rust ahk TCP socket closed";
                return false;
            }
            int rd = recv(sock_, tmp, sizeof(tmp), 0);
            if (rd <= 0)
            {
                out_err = "Rust ahk TCP connection closed";
                return false;
            }
            recv_buf_.append(tmp, (size_t)rd);
            if (policy_.max_frame_bytes > 0 && recv_buf_.size() > policy_.max_frame_bytes)
            {
                out_err = "Rust ahk MCP reply exceeded max frame size";
                return false;
            }
        }
        else
        {
            out_err = "Rust ahk client not configured";
            return false;
        }
    }
}

bool RustAhkClient::RpcCallLocked(const std::string &method, const json::Value &params,
                                  json::Value &out_result, std::string &out_err)
{
    int64_t rid = next_id_++;
    json::Value req = json::Value::Object();
    req.Set("jsonrpc", json::Value::String("2.0"));
    req.Set("id", json::Value::Int(rid));
    req.Set("method", json::Value::String(method));
    req.Set("params", params);

    if (!SendLineLocked(json::Dump(req), out_err))
        return false;

    json::Value doc;
    for (int skips = 0; skips < 64; ++skips)
    {
        std::string resp_line;
        if (!ReadLineLocked(resp_line, out_err))
            return false;

        if (!json::Parse(resp_line, doc) || !doc.IsObject())
        {
            out_err = "invalid JSON reply from Rust ahk MCP";
            return false;
        }
        const json::Value *idv = doc.find("id");
        if (!idv || idv->IsNull())
        {
            if (doc.find("method"))
                continue; // skip async JSON-RPC notifications
        }
        if (!idv || !idv->IsNumber() || idv->AsInt64(-1) != rid)
        {
            if (doc.find("method"))
                continue;
            out_err = "mismatched JSON-RPC id in Rust ahk MCP reply";
            return false;
        }
        break;
    }
    if (const json::Value *ev = doc.find("error"))
    {
        const json::Value *msg = ev->find("message");
        out_err = msg ? msg->AsString() : json::Dump(*ev);
        return false;
    }
    if (const json::Value *rv = doc.find("result"))
    {
        out_result = *rv;
        return true;
    }
    out_err = "missing result in Rust ahk MCP reply";
    return false;
}

bool RustAhkClient::EnsureConnectedLocked(std::string &out_err)
{
    if (connected_)
    {
        if (mode_ == Mode::Stdio && child_proc_ &&
            WaitForSingleObject(child_proc_, 0) != WAIT_TIMEOUT)
        {
            DisconnectLocked();
        }
        else
        {
            return true;
        }
    }

    if (mode_ == Mode::None)
    {
        out_err = "Rust ahk executable or TCP endpoint not configured";
        return false;
    }

    if (mode_ == Mode::Stdio)
    {
        if (!FileExistsW(exe_path_))
        {
            out_err = "Rust ahk executable not found: " + enc::WideToUtf8(exe_path_);
            return false;
        }
        if (!policy_.rust_ahk_sha256.empty())
        {
            pe::Info info;
            if (!pe::InspectFile(exe_path_, info))
            {
                out_err = "failed inspecting Rust ahk binary for SHA-256 verification";
                return false;
            }
            std::string norm_expected;
            if (!OracleRouter::NormalizeSha256(policy_.rust_ahk_sha256, norm_expected) ||
                enc::ToLowerAscii(info.sha256) != norm_expected)
            {
                out_err = "Rust ahk SHA-256 mismatch (expected " + policy_.rust_ahk_sha256 +
                          ", actual " + info.sha256 + ")";
                return false;
            }
        }
        if (policy_.isolate_rust_desktop)
        {
            if (!desk_.Create(L"ahk-mcp-rust", policy_.low_integrity))
            {
                out_err = "could not create isolated desktop for Rust ahk";
                return false;
            }
        }
        if (!job_.Create(policy_.job))
        {
            desk_.Close();
            out_err = "could not create Job Object for Rust ahk";
            return false;
        }

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE in_r = nullptr, in_w = nullptr;
        HANDLE out_r = nullptr, out_w = nullptr;
        if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0))
        {
            if (in_r) CloseHandle(in_r);
            if (in_w) CloseHandle(in_w);
            if (out_r) CloseHandle(out_r);
            if (out_w) CloseHandle(out_w);
            job_.Close();
            desk_.Close();
            out_err = "CreatePipe failed for Rust ahk";
            return false;
        }
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);

        HANDLE nul_err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     &sa, OPEN_EXISTING, 0, nullptr);
        std::wstring cmd = L"\"" + exe_path_ + L"\" --mcp";
        std::vector<std::pair<std::wstring, std::wstring>> env_ov = {
            {L"AHK_MCP_DIALOGS", L"auto"},
            {L"AHK_MCP_MEM_LIMIT", enc::Utf8ToWide(policy_.job.memory_spec)},
            {L"AHK_MCP_NO_SPILL", L"1"},
        };
        std::wstring env_block = isolation::BuildSanitizedEnvBlock(policy_.sanitize_env, env_ov);

        PROCESS_INFORMATION pi{};
        bool ok = isolation::SpawnProcessWithHandles(
            exe_path_, cmd, L"", desk_.name(), CREATE_SUSPENDED | CREATE_NO_WINDOW,
            in_r, out_w, nul_err, {}, &env_block, policy_.low_integrity, pi);

        if (nul_err && nul_err != INVALID_HANDLE_VALUE) CloseHandle(nul_err);
        CloseHandle(in_r);
        CloseHandle(out_w);

        if (!ok)
        {
            CloseHandle(in_w);
            CloseHandle(out_r);
            job_.Close();
            desk_.Close();
            out_err = "failed to spawn Rust ahk --mcp";
            return false;
        }

        job_.Assign(pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        child_proc_ = pi.hProcess;
        pipe_stdin_w_ = in_w;
        pipe_stdout_r_ = out_r;
    }
    else if (mode_ == Mode::Tcp)
    {
        if (tcp_token_.empty())
        {
            out_err = "Rust ahk TCP requires token (--rust-ahk-token or AHK_MCP_TOKEN)";
            return false;
        }
        struct addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        std::string port_str = std::to_string((unsigned)tcp_port_);
        if (getaddrinfo(tcp_host_.c_str(), port_str.c_str(), &hints, &res) != 0 || !res)
        {
            out_err = "could not resolve Rust ahk host: " + tcp_host_;
            return false;
        }
        SOCKET s = INVALID_SOCKET;
        for (struct addrinfo *it = res; it; it = it->ai_next)
        {
            s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            if (connect(s, it->ai_addr, (int)it->ai_addrlen) == 0)
                break;
            closesocket(s);
            s = INVALID_SOCKET;
        }
        freeaddrinfo(res);
        if (s == INVALID_SOCKET)
        {
            out_err = "could not connect to Rust ahk --serve at " + tcp_host_ + ":" + port_str;
            return false;
        }
        DWORD to = 15000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));
        sock_ = s;

        json::Value tok_obj = json::Value::Object();
        tok_obj.Set("token", json::Value::String(tcp_token_));
        if (!SendLineLocked(json::Dump(tok_obj), out_err))
        {
            DisconnectLocked();
            return false;
        }
        std::string auth_line;
        if (!ReadLineLocked(auth_line, out_err))
        {
            DisconnectLocked();
            return false;
        }
        json::Value auth_doc;
        if (!json::Parse(auth_line, auth_doc) || !auth_doc.find("ok") ||
            !auth_doc.find("ok")->AsBool(false))
        {
            const json::Value *ev = auth_doc.find("error");
            out_err = ev ? ev->AsString() : "Rust ahk TCP token handshake rejected";
            DisconnectLocked();
            return false;
        }
    }

    json::Value init_params = json::Value::Object();
    init_params.Set("protocolVersion", json::Value::String("2025-03-26"));
    json::Value init_res;
    if (!RpcCallLocked("initialize", init_params, init_res, out_err))
    {
        DisconnectLocked();
        return false;
    }
    if (const json::Value *pv = init_res.find("protocolVersion"))
        protocol_version_ = pv->AsString();
    {
        json::Value notif = json::Value::Object();
        notif.Set("jsonrpc", json::Value::String("2.0"));
        notif.Set("method", json::Value::String("notifications/initialized"));
        std::string nerr;
        SendLineLocked(json::Dump(notif), nerr);
    }
    connected_ = true;
    return true;
}

json::Value RustAhkClient::CallTool(const std::string &tool_name, const json::Value &args)
{
    std::lock_guard<std::mutex> lock(mu_);
    std::string err;
    if (!EnsureConnectedLocked(err))
    {
        json::Value o = json::Value::Object();
        o.Set("ok", json::Value::Bool(false));
        o.Set("error", json::Value::String(err));
        return o;
    }

    json::Value params = json::Value::Object();
    params.Set("name", json::Value::String(tool_name));
    params.Set("arguments", args);

    json::Value res;
    if (!RpcCallLocked("tools/call", params, res, err))
    {
        DisconnectLocked();
        json::Value o = json::Value::Object();
        o.Set("ok", json::Value::Bool(false));
        o.Set("error", json::Value::String(err));
        return o;
    }

    if (const json::Value *sc = res.find("structuredContent"))
    {
        if (sc->IsObject())
            return *sc;
    }
    if (const json::Value *cnt = res.find("content"))
    {
        if (cnt->IsArray() && !cnt->items.empty())
        {
            if (const json::Value *tv = cnt->items[0].find("text"))
            {
                json::Value parsed;
                if (json::Parse(tv->AsString(), parsed) && parsed.IsObject())
                    return parsed;
                json::Value o = json::Value::Object();
                o.Set("ok", json::Value::Bool(false));
                o.Set("raw", json::Value::String(tv->AsString()));
                return o;
            }
        }
    }
    json::Value o = json::Value::Object();
    o.Set("ok", json::Value::Bool(false));
    o.Set("error", json::Value::String("unexpected tools/call response from Rust ahk"));
    return o;
}

json::Value RustAhkClient::Status()
{
    std::lock_guard<std::mutex> lock(mu_);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    if (mode_ == Mode::None)
    {
        out.Set("available", json::Value::Bool(false));
        out.Set("transport", json::Value::String("none"));
        return out;
    }
    if (mode_ == Mode::Stdio)
    {
        out.Set("transport", json::Value::String("stdio"));
        out.Set("path", json::Value::String(enc::WideToUtf8(exe_path_)));
        out.Set("available", json::Value::Bool(FileExistsW(exe_path_)));
    }
    else
    {
        out.Set("transport", json::Value::String("tcp"));
        out.Set("endpoint", json::Value::String(tcp_host_ + ":" + std::to_string((unsigned)tcp_port_)));
        out.Set("available", json::Value::Bool(!tcp_host_.empty() && !tcp_token_.empty()));
    }
    out.Set("connected", json::Value::Bool(connected_));
    out.Set("isolatedDesktop", json::Value::Bool(policy_.isolate_rust_desktop));
    out.Set("lowIntegrity", json::Value::Bool(policy_.low_integrity));
    out.Set("sha256Pinned", json::Value::Bool(!policy_.rust_ahk_sha256.empty()));
    if (!protocol_version_.empty())
        out.Set("protocolVersion", json::Value::String(protocol_version_));
    return out;
}

json::Value RustAhkClient::Check(const std::string &source, const std::string &dialect,
                                 const std::string &path)
{
    json::Value args = json::Value::Object();
    args.Set("source", json::Value::String(source));
    args.Set("inline", json::Value::Bool(true));
    if (!path.empty())
        args.Set("path", json::Value::String(path));
    if (!dialect.empty())
        args.Set("dialect", json::Value::String(dialect));
    return CallTool("check", args);
}

json::Value RustAhkClient::Symbols(const std::string &source, const std::string &dialect)
{
    json::Value args = json::Value::Object();
    args.Set("source", json::Value::String(source));
    if (!dialect.empty())
        args.Set("dialect", json::Value::String(dialect));
    return CallTool("symbols", args);
}

json::Value RustAhkClient::Run(const std::string &source, const std::string &dialect,
                               const std::vector<std::string> &script_args,
                               bool trace, uint32_t trace_capacity, DWORD timeout_ms,
                               const std::string &path)
{
    json::Value args = json::Value::Object();
    args.Set("source", json::Value::String(source));
    args.Set("inline", json::Value::Bool(true));
    if (!path.empty())
        args.Set("path", json::Value::String(path));
    if (!dialect.empty())
        args.Set("dialect", json::Value::String(dialect));
    if (timeout_ms > 0)
        args.Set("timeout_ms", json::Value::Int((int64_t)timeout_ms));
    if (!script_args.empty())
    {
        json::Value arr = json::Value::Array();
        for (const auto &a : script_args)
            arr.Push(json::Value::String(a));
        args.Set("args", std::move(arr));
    }
    if (trace)
    {
        args.Set("trace", json::Value::Bool(true));
        if (trace_capacity > 0)
            args.Set("trace_capacity", json::Value::Int((int64_t)trace_capacity));
    }
    json::Value r = CallTool("run", args);
    if (r.IsObject() && !r.find("ok"))
    {
        const json::Value *ev = r.find("error");
        bool has_err = (ev && ev->IsString() && !ev->AsString().empty());
        r.Set("ok", json::Value::Bool(!has_err));
    }
    return r;
}

json::Value RustAhkClient::Surface(const std::string &dialect, const std::string &name)
{
    json::Value args = json::Value::Object();
    if (!dialect.empty())
        args.Set("dialect", json::Value::String(dialect));
    if (!name.empty())
        args.Set("name", json::Value::String(name));
    return CallTool("surface", args);
}

} // namespace hub
