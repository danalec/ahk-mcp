// Embedded loopback HTTP/1.1 + SSE Live Inspector Web UI server implementation.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>

#include "web_ui.h"
#include "web_ui_html.h"
#include "dap_server.h"
#include "trace_export.h"
#include "../common/encoding.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <sstream>

namespace hub {

namespace {

static const size_t kMaxHttpBodyBytes = 4ULL * 1024 * 1024;

bool IsLoopbackBindHost(const std::string &host)
{
    std::string low = enc::ToLowerAscii(enc::TrimAscii(host));
    return low.empty() || low == "127.0.0.1" || low == "localhost" || low == "::1";
}

bool IsAllowedHostHeader(const std::string &host_hdr)
{
    std::string low = enc::ToLowerAscii(enc::TrimAscii(host_hdr));
    if (low.empty())
        return false;
    std::string name = low;
    if (!low.empty() && low[0] == '[')
    {
        size_t rb = low.find(']');
        if (rb == std::string::npos)
            return false;
        name = low.substr(0, rb + 1);
    }
    else
    {
        size_t col = low.find(':');
        if (col != std::string::npos)
            name = low.substr(0, col);
    }
    return name == "127.0.0.1" || name == "localhost" || name == "[::1]";
}

std::string GenerateHexToken()
{
    unsigned char raw[16]{};
    if (BCryptGenRandom(nullptr, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    {
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        uint64_t a = (uint64_t)GetCurrentProcessId() ^ (uint64_t)GetTickCount64();
        uint64_t b = (uint64_t)qpc.QuadPart;
        memcpy(raw, &a, 8);
        memcpy(raw + 8, &b, 8);
    }
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (unsigned char b : raw)
    {
        out.push_back(kHex[(b >> 4) & 0xF]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

bool SendAllSocket(SOCKET s, const std::string &data)
{
    size_t sent = 0;
    while (sent < data.size())
    {
        int n = send(s, data.data() + sent, (int)std::min<size_t>(data.size() - sent, 0x100000u), 0);
        if (n <= 0)
            return false;
        sent += (size_t)n;
    }
    return true;
}

void SendHttpResponse(SOCKET s, int code, const char *reason, const char *content_type,
                      const std::string &body, const std::string &extra_hdrs = std::string())
{
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << reason << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "Connection: close\r\n";
    if (!extra_hdrs.empty())
        oss << extra_hdrs;
    oss << "\r\n";
    std::string hdr = oss.str();
    if (body.size() <= 65536)
    {
        hdr.reserve(hdr.size() + body.size());
        hdr.append(body);
        SendAllSocket(s, hdr);
    }
    else if (SendAllSocket(s, hdr) && !body.empty())
    {
        SendAllSocket(s, body);
    }
}

void SendJsonResponse(SOCKET s, int code, const char *reason, const json::Value &obj)
{
    SendHttpResponse(s, code, reason, "application/json; charset=utf-8", json::Dump(obj));
}

struct ParsedHttpRequest {
    std::string method;
    std::string path;
    std::string query;
    std::string host;
    std::string token;
    std::string body;
};

bool ReadHttpRequest(SOCKET s, ParsedHttpRequest &out)
{
    std::string buf;
    char tmp[4096];
    size_t hdr_end = std::string::npos;
    for (;;)
    {
        int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0)
            return false;
        buf.append(tmp, (size_t)n);
        hdr_end = buf.find("\r\n\r\n");
        if (hdr_end != std::string::npos)
            break;
        if (buf.size() > 65536)
            return false;
    }

    std::string hdrs = buf.substr(0, hdr_end);
    std::string leftover = buf.substr(hdr_end + 4);
    std::istringstream iss(hdrs);
    std::string req_line;
    if (!std::getline(iss, req_line))
        return false;
    if (!req_line.empty() && req_line.back() == '\r')
        req_line.pop_back();

    size_t sp1 = req_line.find(' ');
    size_t sp2 = (sp1 != std::string::npos) ? req_line.find(' ', sp1 + 1) : std::string::npos;
    if (sp1 == std::string::npos || sp2 == std::string::npos)
        return false;
    out.method = enc::ToLowerAscii(req_line.substr(0, sp1));
    std::string target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qm = target.find('?');
    if (qm != std::string::npos)
    {
        out.path = target.substr(0, qm);
        out.query = target.substr(qm + 1);
    }
    else
    {
        out.path = target;
    }

    size_t content_len = 0;
    std::string line;
    while (std::getline(iss, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        size_t col = line.find(':');
        if (col == std::string::npos)
            continue;
        std::string k = enc::ToLowerAscii(enc::TrimAscii(line.substr(0, col)));
        std::string v = enc::TrimAscii(line.substr(col + 1));
        if (k == "host") out.host = v;
        else if (k == "x-ahk-token") out.token = v;
        else if (k == "content-length") content_len = (size_t)_atoi64(v.c_str());
    }

    if (content_len > kMaxHttpBodyBytes)
        return false;
    out.body = std::move(leftover);
    while (out.body.size() < content_len)
    {
        int want = (int)std::min<size_t>(content_len - out.body.size(), sizeof(tmp));
        int n = recv(s, tmp, want, 0);
        if (n <= 0)
            return false;
        out.body.append(tmp, (size_t)n);
    }
    if (out.body.size() > content_len)
        out.body.resize(content_len);
    return true;
}

std::string UrlDecodeSegment(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i)
    {
        if (in[i] == '%' && i + 2 < in.size() &&
            std::isxdigit((unsigned char)in[i + 1]) && std::isxdigit((unsigned char)in[i + 2]))
        {
            char hex[3] = {in[i + 1], in[i + 2], 0};
            out.push_back((char)strtol(hex, nullptr, 16));
            i += 2;
        }
        else if (in[i] == '+')
        {
            out.push_back(' ');
        }
        else
        {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::wstring GetLiveHubFilePathW()
{
    std::wstring base = enc::EnvW(L"LOCALAPPDATA");
    if (base.empty())
    {
        wchar_t tdir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tdir);
        base = tdir;
    }
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/'))
        base.pop_back();
    std::wstring dir = base + L"\\ahk-mcp";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\live-hub.json";
}

} // namespace

WebUiServer::WebUiServer(SessionManager &sessions, ToolRegistry &registry, DapServer *dap)
    : sessions_(sessions), registry_(registry), dap_(dap)
{
}

WebUiServer::~WebUiServer()
{
    Stop();
}

std::string WebUiServer::Url() const
{
    std::lock_guard<std::mutex> lock(meta_mu_);
    return ui_url_;
}

std::string WebUiServer::Token() const
{
    std::lock_guard<std::mutex> lock(meta_mu_);
    return auth_token_;
}

bool WebUiServer::WriteLiveHubDiscoveryFile(const std::string &ui_url, uint16_t ui_port,
                                            const std::string &ui_token, uint16_t dap_port)
{
    std::wstring path = GetLiveHubFilePathW();
    json::Value doc = json::Value::Object();
    doc.Set("pid", json::Value::Int((int64_t)GetCurrentProcessId()));
    doc.Set("uiRunning", json::Value::Bool(ui_port != 0));
    if (!ui_url.empty()) doc.Set("uiUrl", json::Value::String(ui_url));
    if (ui_port != 0) doc.Set("uiPort", json::Value::Int((int64_t)ui_port));
    if (!ui_token.empty()) doc.Set("uiToken", json::Value::String(ui_token));
    doc.Set("dapRunning", json::Value::Bool(dap_port != 0));
    if (dap_port != 0) doc.Set("dapPort", json::Value::Int((int64_t)dap_port));
    doc.Set("startedTickMs", json::Value::Int((int64_t)GetTickCount64()));

    std::string payload = json::DumpPretty(doc);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, payload.data(), (DWORD)payload.size(), &written, nullptr);
    CloseHandle(h);
    return ok != FALSE && written == payload.size();
}

void WebUiServer::RemoveLiveHubDiscoveryFile()
{
    std::wstring path = GetLiveHubFilePathW();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    LARGE_INTEGER sz{};
    std::string txt;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 65536)
    {
        txt.resize((size_t)sz.QuadPart);
        DWORD rd = 0;
        if (ReadFile(h, &txt[0], (DWORD)txt.size(), &rd, nullptr))
            txt.resize((size_t)rd);
        else
            txt.clear();
    }
    CloseHandle(h);
    json::Value doc;
    if (json::Parse(txt, doc) && doc.IsObject())
    {
        if (const json::Value *pv = doc.find("pid"))
        {
            if ((DWORD)pv->AsInt64(0) == GetCurrentProcessId())
                DeleteFileW(path.c_str());
        }
    }
}

bool WebUiServer::Start(const std::string &host, uint16_t port, std::string &out_err)
{
    if (running_.load())
    {
        out_err = "Web UI server is already running";
        return false;
    }
    if (!IsLoopbackBindHost(host))
    {
        out_err = "Web UI only permits loopback bind addresses (127.0.0.1 / localhost)";
        return false;
    }

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET)
    {
        out_err = "socket() failed for Web UI";
        return false;
    }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(ls, (const sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(ls, 16) == SOCKET_ERROR)
    {
        closesocket(ls);
        out_err = "could not bind Web UI HTTP server on 127.0.0.1:" + std::to_string((unsigned)port);
        return false;
    }
    int len = sizeof(addr);
    if (getsockname(ls, (sockaddr *)&addr, &len) == SOCKET_ERROR)
    {
        closesocket(ls);
        out_err = "getsockname() failed for Web UI";
        return false;
    }

    uint16_t bound = ntohs(addr.sin_port);
    {
        std::lock_guard<std::mutex> lock(meta_mu_);
        auth_token_ = GenerateHexToken();
        ui_url_ = "http://127.0.0.1:" + std::to_string((unsigned)bound);
    }

    listen_sock_ = ls;
    bound_port_.store(bound);
    stop_.store(false);
    running_.store(true);
    accept_thread_ = std::thread(&WebUiServer::AcceptLoop, this);
    return true;
}

void WebUiServer::AcceptLoop()
{
    for (;;)
    {
        if (stop_.load() || listen_sock_ == INVALID_SOCKET)
            break;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_sock_, &rfds);
        timeval tv{};
        tv.tv_usec = 50000;
        int ready = select(0, &rfds, nullptr, nullptr, &tv);
        if (ready <= 0)
            continue;
        SOCKET cs = accept(listen_sock_, nullptr, nullptr);
        if (cs == INVALID_SOCKET)
            continue;

        int one = 1;
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
        DWORD io_timeout_ms = 15000;
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char *)&io_timeout_ms, sizeof(io_timeout_ms));
        setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char *)&io_timeout_ms, sizeof(io_timeout_ms));

        auto hc = std::make_shared<HttpClient>();
        hc->sock.store(cs);
        {
            std::lock_guard<std::mutex> lock(clients_mu_);
            for (auto it = clients_.begin(); it != clients_.end();)
            {
                if ((*it)->done.load() && (*it)->th.joinable())
                {
                    (*it)->th.join();
                    it = clients_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            clients_.push_back(hc);
            hc->th = std::thread([this, hc]() {
                HandleClient(hc);
                SOCKET s = hc->sock.exchange(INVALID_SOCKET);
                if (s != INVALID_SOCKET)
                {
                    shutdown(s, SD_SEND);
                    if (!stop_.load())
                    {
                        fd_set rfds;
                        FD_ZERO(&rfds);
                        FD_SET(s, &rfds);
                        timeval tv{};
                        tv.tv_usec = 100000;
                        if (select(0, &rfds, nullptr, nullptr, &tv) > 0)
                        {
                            char drain[256];
                            recv(s, drain, sizeof(drain), 0);
                        }
                    }
                    closesocket(s);
                }
                hc->done.store(true);
            });
        }
    }
}

void WebUiServer::Stop()
{
    if (!running_.exchange(false))
        return;
    stop_.store(true);
    if (listen_sock_ != INVALID_SOCKET)
    {
        closesocket(listen_sock_);
        listen_sock_ = INVALID_SOCKET;
    }
    if (accept_thread_.joinable())
        accept_thread_.join();

    std::vector<std::shared_ptr<HttpClient>> cs;
    {
        std::lock_guard<std::mutex> lock(clients_mu_);
        cs.swap(clients_);
    }
    for (auto &hc : cs)
    {
        SOCKET s = hc->sock.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET)
        {
            shutdown(s, SD_BOTH);
            closesocket(s);
        }
        if (hc->th.joinable())
            hc->th.join();
    }
    bound_port_.store(0);
}

json::Value WebUiServer::BuildSessionSnapshot(const std::string &sid)
{
    auto s = sessions_.GetSession(sid);
    if (!s)
    {
        json::Value err = json::Value::Object();
        err.Set("ok", json::Value::Bool(false));
        err.Set("error", json::Value::String("unknown debug session: " + sid));
        return err;
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("summary", s->SnapshotSummary());

    bool paused_dbgp = false;
    std::vector<json::Value> dialogs;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        paused_dbgp = (s->state == "paused") && s->dbgp && s->dbgp->IsConnected();
        dialogs = s->dialogs;
    }

    json::Value stack_arr = json::Value::Array();
    json::Value vars_arr = json::Value::Array();
    if (paused_dbgp)
    {
        json::Value sa = json::Value::Object();
        sa.Set("session_id", json::Value::String(sid));
        json::Value sr = registry_.CallTool("stack_get", sa);
        if (sr.find("ok") && sr.find("ok")->AsBool(false) && sr.find("frames"))
            stack_arr = *sr.find("frames");

        json::Value va = json::Value::Object();
        va.Set("session_id", json::Value::String(sid));
        va.Set("context", json::Value::String("all"));
        json::Value vr = registry_.CallTool("vars_get", va);
        if (vr.find("ok") && vr.find("ok")->AsBool(false))
        {
            if (const json::Value *l = vr.find("locals"))
                for (const auto &v : l->items) vars_arr.Push(v);
            if (const json::Value *g = vr.find("globals"))
                for (const auto &v : g->items)
                {
                    std::string nm = v.find("name") ? v.find("name")->AsString() : std::string();
                    if (nm.rfind("A_", 0) != 0)
                        vars_arr.Push(v);
                }
        }
    }
    out.Set("stack", std::move(stack_arr));
    out.Set("vars", std::move(vars_arr));

    json::Value kh_a = json::Value::Object();
    kh_a.Set("session_id", json::Value::String(sid));
    kh_a.Set("action", json::Value::String("hotkeys"));
    json::Value hk_res = registry_.CallTool("key_history", kh_a);
    if (hk_res.find("conflicts"))
        out.Set("conflicts", *hk_res.find("conflicts"));
    else
        out.Set("conflicts", json::Value::Array());
    out.Set("hotkeys", std::move(hk_res));

    json::Value dlg_arr = json::Value::Array();
    dlg_arr.items = std::move(dialogs);
    out.Set("dialogs", std::move(dlg_arr));

    json::Value gr_a = json::Value::Object();
    gr_a.Set("session_id", json::Value::String(sid));
    gr_a.Set("action", json::Value::String("list"));
    out.Set("guis", registry_.CallTool("gui_render", gr_a));

    json::Value tl = BuildUnifiedTimeline(s, 0, 800, true);
    if (const json::Value *kh = tl.find("keyHistory"))
        out.Set("keyHistory", *kh);
    else
        out.Set("keyHistory", json::Value::Object());
    if (const json::Value *prof = tl.find("profile"))
        out.Set("profile", *prof);
    else
        out.Set("profile", json::Value::Object());
    out.Set("timeline", std::move(tl));
    return out;
}

void WebUiServer::HandleClient(const std::shared_ptr<HttpClient> &client)
{
    SOCKET s = client->sock.load();
    if (s == INVALID_SOCKET)
        return;

    ParsedHttpRequest req;
    if (!ReadHttpRequest(s, req))
        return;

    if (!IsAllowedHostHeader(req.host))
    {
        json::Value err = json::Value::Object();
        err.Set("ok", json::Value::Bool(false));
        err.Set("error", json::Value::String("forbidden Host header (loopback only)"));
        SendJsonResponse(s, 403, "Forbidden", err);
        return;
    }

    if (req.method == "get" && (req.path == "/" || req.path == "/index.html"))
    {
        std::string mon_theme = ui_themes::ReadMonitorThemeSlug();
        std::string html = web_ui_detail::BuildWebUiHtml(Token(), mon_theme);
        SendHttpResponse(s, 200, "OK", "text/html; charset=utf-8", html);
        return;
    }

    if (req.method == "get" && req.path == "/api/info")
    {
        json::Value info = json::Value::Object();
        info.Set("ok", json::Value::Bool(true));
        info.Set("uiRunning", json::Value::Bool(IsRunning()));
        info.Set("uiUrl", json::Value::String(Url()));
        info.Set("uiPort", json::Value::Int((int64_t)Port()));
        bool dap_run = dap_ && dap_->IsTcpRunning();
        info.Set("dapRunning", json::Value::Bool(dap_run));
        info.Set("dapPort", json::Value::Int(dap_run ? (int64_t)dap_->TcpPort() : 0));
        info.Set("pid", json::Value::Int((int64_t)GetCurrentProcessId()));
        info.Set("sessionsCount", json::Value::Int((int64_t)sessions_.ListSessions().size()));
        info.Set("monitorTheme", json::Value::String(ui_themes::ReadMonitorThemeSlug()));
        SendJsonResponse(s, 200, "OK", info);
        return;
    }

    if (req.method == "get" && req.path == "/api/sessions")
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        json::Value sess_res = registry_.CallTool("debug_sessions", json::Value::Object());
        if (sess_res.find("sessions"))
            out.Set("sessions", *sess_res.find("sessions"));
        else
            out.Set("sessions", json::Value::Array());
        json::Value proc_res = registry_.CallTool("debug_processes", json::Value::Object());
        if (proc_res.find("processes"))
            out.Set("processes", *proc_res.find("processes"));
        else
            out.Set("processes", json::Value::Array());
        SendJsonResponse(s, 200, "OK", out);
        return;
    }

    if (req.method == "get" && req.path == "/api/events")
    {
        uint64_t since_seq = 0;
        size_t spos = req.query.find("since=");
        if (spos != std::string::npos)
            since_seq = (uint64_t)_atoi64(req.query.substr(spos + 6).c_str());

        std::string hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream; charset=utf-8\r\n"
            "Cache-Control: no-cache\r\n"
            "Connection: keep-alive\r\n\r\n"
            ": connected\n\n";
        if (!SendAllSocket(s, hdr))
            return;

        auto format_sse = [](const SessionEvent &ev) -> std::string {
            json::Value payload = ev.data.IsObject() ? ev.data : json::Value::Object();
            if (!ev.session_id.empty() && !payload.find("sessionId"))
                payload.Set("sessionId", json::Value::String(ev.session_id));
            payload.Set("seq", json::Value::Int((int64_t)ev.seq));
            payload.Set("tsMs", json::Value::Int((int64_t)ev.ts_ms));
            return "id: " + std::to_string(ev.seq) + "\n" +
                   "event: " + ev.type + "\n" +
                   "data: " + json::Dump(payload) + "\n\n";
        };

        std::atomic<uint64_t> last_sent_seq{since_seq};
        for (const auto &ev : sessions_.RecentEvents(since_seq, 100))
        {
            if (!SendAllSocket(s, format_sse(ev)))
                return;
            uint64_t prev = last_sent_seq.load();
            if (ev.seq > prev)
                last_sent_seq.store(ev.seq);
        }

        std::mutex qmu;
        std::condition_variable qcv;
        std::deque<SessionEvent> queue;
        uint64_t lid = sessions_.AddEventListener([&](const SessionEvent &ev) {
            if (ev.seq <= last_sent_seq.load())
                return;
            {
                std::lock_guard<std::mutex> lock(qmu);
                if (queue.size() >= 256)
                    queue.pop_front();
                queue.push_back(ev);
            }
            qcv.notify_one();
        });

        std::wstring mon_path = ui_themes::GetMonitorStatePathW();
        uint64_t last_mon_mtime = ui_themes::GetFileWriteTime64(mon_path);
        std::string last_mon_theme = ui_themes::ReadMonitorThemeSlug();
        ULONGLONG last_mon_poll_ms = GetTickCount64();

        int idle_ticks = 0;
        while (!stop_.load() && client->sock.load() != INVALID_SOCKET)
        {
            std::deque<SessionEvent> batch;
            {
                std::unique_lock<std::mutex> lock(qmu);
                qcv.wait_for(lock, std::chrono::milliseconds(250), [&] {
                    return stop_.load() || client->sock.load() == INVALID_SOCKET || !queue.empty();
                });
                batch.swap(queue);
            }
            if (stop_.load() || client->sock.load() == INVALID_SOCKET)
                break;

            ULONGLONG now_ms = GetTickCount64();
            if (now_ms - last_mon_poll_ms >= 500)
            {
                last_mon_poll_ms = now_ms;
                uint64_t mtime = ui_themes::GetFileWriteTime64(mon_path);
                if (mtime != 0 && mtime != last_mon_mtime)
                {
                    last_mon_mtime = mtime;
                    std::string cur_theme = ui_themes::ReadMonitorThemeSlug();
                    if (!cur_theme.empty() && cur_theme != last_mon_theme)
                    {
                        last_mon_theme = cur_theme;
                        json::Value td = json::Value::Object();
                        td.Set("theme", json::Value::String(cur_theme));
                        std::string frame = "event: theme\ndata: " + json::Dump(td) + "\n\n";
                        if (!SendAllSocket(s, frame))
                            break;
                    }
                }
            }

            if (batch.empty())
            {
                if (++idle_ticks >= 40)
                {
                    idle_ticks = 0;
                    if (!SendAllSocket(s, ": ping\n\n"))
                        break;
                }
                continue;
            }
            idle_ticks = 0;
            bool ok = true;
            for (const auto &ev : batch)
            {
                uint64_t prev = last_sent_seq.load();
                if (ev.seq > prev)
                    last_sent_seq.store(ev.seq);
                if (!SendAllSocket(s, format_sse(ev)))
                {
                    ok = false;
                    break;
                }
            }
            if (!ok)
                break;
        }
        sessions_.RemoveEventListener(lid);
        return;
    }

    if (req.method == "get" && req.path.rfind("/api/session/", 0) == 0)
    {
        std::string tail = req.path.substr(13);
        size_t sl = tail.find('/');
        if (sl == std::string::npos)
        {
            json::Value err = json::Value::Object();
            err.Set("ok", json::Value::Bool(false));
            err.Set("error", json::Value::String("missing session action"));
            SendJsonResponse(s, 400, "Bad Request", err);
            return;
        }
        std::string sid = UrlDecodeSegment(tail.substr(0, sl));
        std::string act = tail.substr(sl + 1);
        auto sess = sessions_.GetSession(sid);
        if (!sess)
        {
            json::Value err = json::Value::Object();
            err.Set("ok", json::Value::Bool(false));
            err.Set("error", json::Value::String("unknown session: " + sid));
            SendJsonResponse(s, 404, "Not Found", err);
            return;
        }
        if (act == "snapshot")
        {
            SendJsonResponse(s, 200, "OK", BuildSessionSnapshot(sid));
            return;
        }
        if (act == "export.html")
        {
            json::Value bundle = BuildUnifiedTimeline(sess, 0, 4000, true);
            std::string html, err;
            if (!ExportTraceHtml(bundle, "", html, err))
            {
                json::Value eo = json::Value::Object();
                eo.Set("ok", json::Value::Bool(false));
                eo.Set("error", json::Value::String(err));
                SendJsonResponse(s, 500, "Internal Server Error", eo);
                return;
            }
            SendHttpResponse(s, 200, "OK", "text/html; charset=utf-8", html);
            return;
        }
        if (act == "export.speedscope.json")
        {
            json::Value bundle = BuildUnifiedTimeline(sess, 0, 4000, false);
            std::string sp_json, err;
            if (!ExportTraceSpeedscope(bundle, "", sp_json, err))
            {
                json::Value eo = json::Value::Object();
                eo.Set("ok", json::Value::Bool(false));
                eo.Set("error", json::Value::String(err));
                SendJsonResponse(s, 500, "Internal Server Error", eo);
                return;
            }
            SendHttpResponse(s, 200, "OK", "application/json; charset=utf-8", sp_json,
                             "Content-Disposition: attachment; filename=\"ahk-trace-" + sid + ".speedscope.json\"\r\n");
            return;
        }
    }

    if (req.method == "post" && req.path == "/api/tool")
    {
        if (req.token.empty() || req.token != Token())
        {
            json::Value err = json::Value::Object();
            err.Set("ok", json::Value::Bool(false));
            err.Set("error", json::Value::String("unauthorized: missing or invalid X-AHK-Token"));
            SendJsonResponse(s, 401, "Unauthorized", err);
            return;
        }
        json::Value body_doc;
        if (!json::Parse(req.body, body_doc) || !body_doc.IsObject())
        {
            json::Value err = json::Value::Object();
            err.Set("ok", json::Value::Bool(false));
            err.Set("error", json::Value::String("invalid JSON request body"));
            SendJsonResponse(s, 400, "Bad Request", err);
            return;
        }
        std::string tool = body_doc.find("tool") ? body_doc.find("tool")->AsString() : std::string();
        json::Value empty_args = json::Value::Object();
        const json::Value &targs = (body_doc.find("arguments") && body_doc.find("arguments")->IsObject())
                                       ? *body_doc.find("arguments")
                                       : empty_args;
        json::Value res = registry_.CallTool(tool, targs);
        SendJsonResponse(s, 200, "OK", res);
        return;
    }

    if (req.method == "post" && req.path == "/api/theme")
    {
        if (req.token.empty() || req.token != Token())
        {
            json::Value err = json::Value::Object();
            err.Set("ok", json::Value::Bool(false));
            err.Set("error", json::Value::String("unauthorized: missing or invalid X-AHK-Token"));
            SendJsonResponse(s, 401, "Unauthorized", err);
            return;
        }
        json::Value body_doc;
        if (!json::Parse(req.body, body_doc) || !body_doc.IsObject())
        {
            json::Value err = json::Value::Object();
            err.Set("ok", json::Value::Bool(false));
            err.Set("error", json::Value::String("invalid JSON request body"));
            SendJsonResponse(s, 400, "Bad Request", err);
            return;
        }
        std::string raw_theme = body_doc.find("theme") ? body_doc.find("theme")->AsString() : std::string();
        std::string slug = ui_themes::NormalizeKnownTheme(raw_theme);
        if (slug.empty())
        {
            json::Value err = json::Value::Object();
            err.Set("ok", json::Value::Bool(false));
            err.Set("error", json::Value::String("unknown theme id"));
            SendJsonResponse(s, 400, "Bad Request", err);
            return;
        }
        bool saved = ui_themes::WriteMonitorThemeSlug(slug);
        json::Value ok = json::Value::Object();
        ok.Set("ok", json::Value::Bool(true));
        ok.Set("theme", json::Value::String(slug));
        ok.Set("persisted", json::Value::Bool(saved));
        SendJsonResponse(s, 200, "OK", ok);
        return;
    }

    json::Value nf = json::Value::Object();
    nf.Set("ok", json::Value::Bool(false));
    nf.Set("error", json::Value::String("not found: " + req.path));
    SendJsonResponse(s, 404, "Not Found", nf);
}

} // namespace hub
