// SPDX-License-Identifier: Apache-2.0
// Streamable HTTP MCP transport implementation. See http_mcp.h.

#include "http_mcp.h"
#include "tools.h"
#include "artifact_store.h"
#include "protocol_ext.h"
#include "upstream.h"
#include "../common/encoding.h"

#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <sstream>

namespace hub {
namespace {

std::string RandomHex()
{
    unsigned char raw[16];
    if (BCryptGenRandom(nullptr, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    {
        for (auto &b : raw) b = (unsigned char)(rand() & 0xFF);
    }
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    for (unsigned char b : raw) { out += kHex[b >> 4]; out += kHex[b & 0xF]; }
    return out;
}

bool SendAll(SOCKET s, const std::string &data)
{
    size_t sent = 0;
    while (sent < data.size())
    {
        int n = send(s, data.data() + sent, (int)std::min<size_t>(data.size() - sent, 0x100000u), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

void SendHttp(SOCKET s, int code, const char *reason, const char *ctype,
              const std::string &body, const std::string &extra = std::string())
{
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << reason << "\r\n"
        << "Content-Type: " << ctype << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "Connection: close\r\n";
    if (!extra.empty()) oss << extra;
    oss << "\r\n";
    std::string hdr = oss.str();
    if (body.size() <= 65536) { hdr += body; SendAll(s, hdr); }
    else if (SendAll(s, hdr) && !body.empty()) SendAll(s, body);
}

struct Req {
    std::string method, path, query, token, body;
};

bool ReadReq(SOCKET s, Req &out)
{
    std::string buf;
    char tmp[4096];
    size_t hdr_end = std::string::npos;
    for (;;)
    {
        int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        buf.append(tmp, (size_t)n);
        hdr_end = buf.find("\r\n\r\n");
        if (hdr_end != std::string::npos) break;
        if (buf.size() > 65536) return false;
    }
    std::string hdrs = buf.substr(0, hdr_end);
    std::string leftover = buf.substr(hdr_end + 4);
    std::istringstream iss(hdrs);
    std::string rl;
    if (!std::getline(iss, rl)) return false;
    if (!rl.empty() && rl.back() == '\r') rl.pop_back();
    size_t sp1 = rl.find(' ');
    size_t sp2 = (sp1 != std::string::npos) ? rl.find(' ', sp1 + 1) : std::string::npos;
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    out.method = enc::ToLowerAscii(rl.substr(0, sp1));
    std::string target = rl.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qm = target.find('?');
    if (qm != std::string::npos) { out.path = target.substr(0, qm); out.query = target.substr(qm + 1); }
    else out.path = target;

    size_t clen = 0;
    std::string line;
    while (std::getline(iss, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t col = line.find(':');
        if (col == std::string::npos) continue;
        std::string k = enc::ToLowerAscii(enc::TrimAscii(line.substr(0, col)));
        std::string v = enc::TrimAscii(line.substr(col + 1));
        if (k == "x-ahk-token") out.token = v;
        else if (k == "authorization")
        {
            if (v.rfind("Bearer ", 0) == 0) out.token = v.substr(7);
        }
        else if (k == "content-length") clen = (size_t)_atoi64(v.c_str());
    }
    // query token fallback (?token=...)
    if (out.token.empty())
    {
        size_t tp = out.query.find("token=");
        if (tp != std::string::npos)
        {
            std::string t = out.query.substr(tp + 6);
            size_t amp = t.find('&');
            out.token = (amp == std::string::npos) ? t : t.substr(0, amp);
        }
    }
    if (clen > 16 * 1024 * 1024) return false;
    out.body = std::move(leftover);
    while (out.body.size() < clen)
    {
        int want = (int)std::min<size_t>(clen - out.body.size(), sizeof(tmp));
        int n = recv(s, tmp, want, 0);
        if (n <= 0) return false;
        out.body.append(tmp, (size_t)n);
    }
    if (out.body.size() > clen) out.body.resize(clen);
    return true;
}

std::string RpcError(const std::string &raw_id, int code, const std::string &msg)
{
    json::Value e = json::Value::Object();
    e.Set("code", json::Value::Int(code));
    e.Set("message", json::Value::String(msg));
    json::Value o = json::Value::Object();
    o.Set("jsonrpc", json::Value::String("2.0"));
    o.Set("id", json::Value::Null());
    if (!raw_id.empty()) o.Set("id", json::Value::String(raw_id));
    o.Set("error", std::move(e));
    return json::Dump(o);
}

// Graceful close: send FIN, drain the peer, then close. Avoids Windows RST
// (WinError 10054) that an abrupt closesocket() can cause mid-response.
void CloseGracefully(SOCKET s)
{
    if (s == INVALID_SOCKET) return;
    shutdown(s, SD_SEND);
    char drain[512];
    for (int i = 0; i < 8; ++i)
    {
        int n = recv(s, drain, sizeof(drain), 0);
        if (n <= 0) break;
    }
    closesocket(s);
}

} // namespace

HttpMcpServer::HttpMcpServer(ToolRegistry &registry, ArtifactStore &artifacts,
                             TaskManager &tasks, UpstreamManager &upstreams)
    : registry_(registry), artifacts_(artifacts), tasks_(tasks), upstreams_(upstreams) {}

HttpMcpServer::~HttpMcpServer() { Stop(); }

std::string HttpMcpServer::Token() const
{
    std::lock_guard<std::mutex> lk(meta_mu_);
    return token_;
}

std::string HttpMcpServer::Url() const
{
    std::lock_guard<std::mutex> lk(meta_mu_);
    return "http://" + host_ + ":" + std::to_string((unsigned)bound_port_.load()) + "/mcp";
}

bool HttpMcpServer::Start(const std::string &host, uint16_t port, std::string &out_err)
{
    if (running_.load()) { out_err = "already running"; return false; }
    listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock_ == INVALID_SOCKET) { out_err = "socket failed"; return false; }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
    if (bind(listen_sock_, (sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
    {
        out_err = "bind failed (WinSock " + std::to_string(WSAGetLastError()) + ")";
        closesocket(listen_sock_); listen_sock_ = INVALID_SOCKET; return false;
    }
    if (listen(listen_sock_, 16) == SOCKET_ERROR)
    {
        out_err = "listen failed"; closesocket(listen_sock_); listen_sock_ = INVALID_SOCKET; return false;
    }
    sockaddr_in bound{};
    int blen = sizeof(bound);
    getsockname(listen_sock_, (sockaddr *)&bound, &blen);
    bound_port_ = ntohs(bound.sin_port);
    {
        std::lock_guard<std::mutex> lk(meta_mu_);
        token_ = RandomHex();
        host_ = host;
    }
    stop_ = false;
    running_ = true;
    accept_thread_ = std::thread([this]() { AcceptLoop(); });
    return true;
}

void HttpMcpServer::Stop()
{
    if (!running_.load()) return;
    stop_ = true;
    running_ = false;
    if (listen_sock_ != INVALID_SOCKET) { closesocket(listen_sock_); listen_sock_ = INVALID_SOCKET; }
    if (accept_thread_.joinable()) accept_thread_.join();
    std::vector<std::shared_ptr<Client>> cs;
    { std::lock_guard<std::mutex> lk(clients_mu_); cs.swap(clients_); }
    for (auto &c : cs)
    {
        SOCKET s = c->sock.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET) closesocket(s);
        if (c->th.joinable()) c->th.join();
    }
}

void HttpMcpServer::AcceptLoop()
{
    while (!stop_.load())
    {
        SOCKET s = accept(listen_sock_, nullptr, nullptr);
        if (s == INVALID_SOCKET)
        {
            if (stop_.load()) break;
            continue;
        }
        auto c = std::make_shared<Client>();
        c->sock = s;
        c->th = std::thread([this, c]() { HandleClient(c); });
        std::lock_guard<std::mutex> lk(clients_mu_);
        clients_.push_back(c);
    }
}

void HttpMcpServer::HandleClient(const std::shared_ptr<Client> &c)
{
    SOCKET s = c->sock.load();
    if (s == INVALID_SOCKET) return;
    Req req;
    if (!ReadReq(s, req)) { CloseGracefully(s); c->sock = INVALID_SOCKET; return; }

    // Prometheus scrape endpoint (no token; loopback by default).
    if (req.method == "get" && req.path == "/metrics")
    {
        SendHttp(s, 200, "OK", "text/plain; version=0.0.4; charset=utf-8", registry_.PrometheusMetrics());
        CloseGracefully(s); c->sock = INVALID_SOCKET; return;
    }

    std::string token;
    { std::lock_guard<std::mutex> lk(meta_mu_); token = token_; }
    if (req.token != token)
    {
        SendHttp(s, 401, "Unauthorized", "application/json", "{\"error\":\"invalid token\"}");
        CloseGracefully(s); c->sock = INVALID_SOCKET; return;
    }

    if (req.method == "post" && (req.path == "/mcp" || req.path == "/"))
    {
        std::string resp;
        try
        {
            resp = Dispatch(req.body);
        }
        catch (const std::exception &e)
        {
            std::string msg = std::string("[ahk-mcp] HTTP dispatch error: ") + e.what() + "\n";
            HANDLE he = GetStdHandle(STD_ERROR_HANDLE);
            if (he && he != INVALID_HANDLE_VALUE) { DWORD wr = 0; WriteFile(he, msg.data(), (DWORD)msg.size(), &wr, nullptr); }
            resp = RpcError("", -32603, std::string("internal error: ") + e.what());
        }
        std::string extra;
        {
            std::lock_guard<std::mutex> lk(meta_mu_);
            if (!session_id_.empty()) extra = "Mcp-Session-Id: " + session_id_ + "\r\n";
        }
        if (resp.empty())
            SendHttp(s, 202, "Accepted", "application/json", "", extra);
        else
            SendHttp(s, 200, "OK", "application/json; charset=utf-8", resp, extra);
    }
    else if (req.method == "delete" && (req.path == "/mcp" || req.path == "/"))
    {
        SendHttp(s, 200, "OK", "application/json", "{}");
    }
    else if (req.method == "get" && (req.path == "/mcp" || req.path == "/"))
    {
        // v1: server-initiated SSE push not implemented; clients poll tasks/get.
        SendHttp(s, 405, "Method Not Allowed", "application/json",
                 "{\"error\":\"SSE push not supported in v1; use POST /mcp and poll tasks/get\"}");
    }
    else
    {
        SendHttp(s, 404, "Not Found", "application/json", "{\"error\":\"not found\"}");
    }
    CloseGracefully(s);
    c->sock = INVALID_SOCKET;
}

std::string HttpMcpServer::Dispatch(const std::string &body)
{
    json::Value req;
    if (!json::Parse(body, req) || !req.IsObject())
        return RpcError("", -32700, "parse error");
    bool has_id = false;
    std::string raw_id;
    json::ExtractRawId(body, has_id, raw_id);
    const json::Value *mv = req.find("method");
    std::string method = (mv && mv->IsString()) ? mv->AsString() : std::string();
    if (!has_id)
        return std::string(); // notification: no response
    const json::Value *params = req.find("params");
    auto ok = [&](const json::Value &result) {
        json::Value o = json::Value::Object();
        o.Set("jsonrpc", json::Value::String("2.0"));
        o.Set("id", json::Value::String(raw_id));
        o.Set("result", result);
        return json::Dump(o);
    };

    if (method == "initialize")
    {
        std::string requested;
        if (params && params->IsObject())
        {
            const json::Value *pv = params->find("protocolVersion");
            if (pv && pv->IsString()) requested = pv->AsString();
        }
        std::string negotiated = (requested == "2025-03-26" || requested == "2025-06-18" ||
                                  requested == "2025-11-25") ? requested : "2025-11-25";
        {
            std::lock_guard<std::mutex> lk(meta_mu_);
            session_id_ = RandomHex();
        }
        json::Value caps = json::Value::Object();
        json::Value tc = json::Value::Object(); tc.Set("listChanged", json::Value::Bool(true));
        caps.Set("tools", std::move(tc));
        json::Value rc = json::Value::Object(); rc.Set("subscribe", json::Value::Bool(true)); rc.Set("listChanged", json::Value::Bool(true));
        caps.Set("resources", std::move(rc));
        json::Value pc = json::Value::Object(); pc.Set("listChanged", json::Value::Bool(true));
        caps.Set("prompts", std::move(pc));
        caps.Set("completions", json::Value::Object());
        json::Value tk = json::Value::Object(); tk.Set("list", json::Value::Object()); tk.Set("cancel", json::Value::Object());
        json::Value treq = json::Value::Object(); json::Value tt = json::Value::Object(); tt.Set("call", json::Value::Object());
        treq.Set("tools", std::move(tt)); tk.Set("requests", std::move(treq));
        caps.Set("tasks", std::move(tk));
        json::Value init = json::Value::Object();
        init.Set("protocolVersion", json::Value::String(negotiated));
        init.Set("capabilities", std::move(caps));
        json::Value si = json::Value::Object(); si.Set("name", json::Value::String("ahk-mcp")); si.Set("version", json::Value::String("2.0.3"));
        init.Set("serverInfo", std::move(si));
        return ok(std::move(init));
    }
    if (method == "ping")
        return ok(json::Value::Object());
    if (method == "tools/list")
    {
        json::Value tl = registry_.ToolsList();
        if (json::Value *arr = tl.find_mut("tools"))
            upstreams_.AppendTools(*arr);
        return ok(std::move(tl));
    }
    if (method == "tools/call")
    {
        const json::Value *tname = params ? params->find("name") : nullptr;
        const json::Value *targs = params ? params->find("arguments") : nullptr;
        std::string name = (tname && tname->IsString()) ? tname->AsString() : std::string();
        json::Value empty = json::Value::Object();
        const json::Value &args = (targs && targs->IsObject()) ? *targs : empty;
        const json::Value *taskv = params ? params->find("task") : nullptr;
        if (taskv && taskv->IsObject())
        {
            if (ToolTaskSupport(name) == "forbidden")
                return RpcError(raw_id, -32601, "tool does not support task augmentation: " + name);
            int64_t ttl = 0;
            const json::Value *tt = taskv->find("ttl");
            if (tt && tt->IsNumber()) ttl = tt->AsInt64(0);
            std::string tn = name;
            json::Value ta = args;
            auto exec = [this, tn, ta]() -> json::Value {
                json::Value tr = registry_.DispatchAnyTool(tn, ta);
                json::Value ci = json::Value::Object();
                ci.Set("type", json::Value::String("text"));
                ci.Set("text", json::Value::String(json::Dump(tr)));
                json::Value content = json::Value::Array(); content.Push(std::move(ci));
                json::Value w = json::Value::Object(); w.Set("content", std::move(content));
                if (tr.find("isError") && tr.find("isError")->AsBool(false)) w.Set("isError", json::Value::Bool(true));
                if (ToolHasOutputSchema(tn) && tr.IsObject()) w.Set("structuredContent", tr);
                return w;
            };
            json::Value created = tasks_.Create(tn, ttl, exec);
            if (const json::Value *e = created.find("error"))
                return RpcError(raw_id, (int)e->find("code")->AsInt64(-32600), e->find("message")->AsString());
            return ok(std::move(created));
        }
        json::Value res = registry_.DispatchAnyTool(name, args);
        std::string dump = json::Dump(res);
        json::Value spill_env;
        bool force_inline = args.find("inline") && args.find("inline")->AsBool(false);
        bool spilled = artifacts_.MaybeSpill(name, res, dump, force_inline, spill_env);
        if (spilled) { res = std::move(spill_env); dump = json::Dump(res); }
        json::Value ci = json::Value::Object();
        ci.Set("type", json::Value::String("text"));
        ci.Set("text", json::Value::String(std::move(dump)));
        json::Value content = json::Value::Array(); content.Push(std::move(ci));
        json::Value wrapper = json::Value::Object(); wrapper.Set("content", std::move(content));
        if (res.find("isError") && res.find("isError")->AsBool(false)) wrapper.Set("isError", json::Value::Bool(true));
        if (!spilled && ToolHasOutputSchema(name) && res.IsObject()) wrapper.Set("structuredContent", res);
        return ok(std::move(wrapper));
    }
    if (method == "prompts/list")
        return ok(PromptsList());
    if (method == "prompts/get")
    {
        std::string name;
        json::Value args = json::Value::Object();
        if (params && params->IsObject())
        {
            const json::Value *n = params->find("name");
            if (n && n->IsString()) name = n->AsString();
            const json::Value *a = params->find("arguments");
            if (a && a->IsObject()) args = *a;
        }
        json::Value r = PromptGet(name, args);
        if (const json::Value *e = r.find("error"))
            return RpcError(raw_id, -32602, e->find("message")->AsString());
        return ok(std::move(r));
    }
    if (method == "completion/complete")
    {
        json::Value ref = json::Value::Object(), arg = json::Value::Object();
        if (params && params->IsObject())
        {
            const json::Value *r = params->find("ref"); if (r && r->IsObject()) ref = *r;
            const json::Value *a = params->find("argument"); if (a && a->IsObject()) arg = *a;
        }
        return ok(Complete(ref, arg, registry_));
    }
    if (method == "resources/list")
        return ok(ResourcesList(registry_));
    if (method == "resources/templates/list")
        return ok(ResourceTemplates());
    if (method == "resources/read")
    {
        std::string uri;
        if (params && params->IsObject())
        {
            const json::Value *u = params->find("uri");
            if (u && u->IsString()) uri = u->AsString();
        }
        json::Value r = ResourceRead(uri, registry_);
        if (const json::Value *e = r.find("error"))
            return RpcError(raw_id, -32602, e->find("message")->AsString());
        return ok(std::move(r));
    }
    if (method == "resources/subscribe" || method == "resources/unsubscribe")
        return ok(json::Value::Object());
    if (method == "tasks/get" || method == "tasks/cancel" || method == "tasks/result")
    {
        std::string id;
        if (params && params->IsObject())
        {
            const json::Value *t = params->find("taskId");
            if (t && t->IsString()) id = t->AsString();
        }
        json::Value r = method == "tasks/get" ? tasks_.Get(id)
                      : method == "tasks/cancel" ? tasks_.Cancel(id)
                                                 : tasks_.Result(id);
        if (const json::Value *e = r.find("error"))
            return RpcError(raw_id, (int)e->find("code")->AsInt64(-32602), e->find("message")->AsString());
        return ok(std::move(r));
    }
    if (method == "tasks/list")
    {
        std::string cursor;
        if (params && params->IsObject())
        {
            const json::Value *c = params->find("cursor");
            if (c && c->IsString()) cursor = c->AsString();
        }
        return ok(tasks_.List(cursor));
    }
    return RpcError(raw_id, -32601, "method not found");
}

} // namespace hub
