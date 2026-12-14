// Debug Adapter Protocol (DAP) server implementation for ahk-mcp.exe.

#include <winsock2.h>
#include <ws2tcpip.h>

#include "dap_server.h"
#include "../common/encoding.h"
#include "../common/json.h"
#include "trace_export.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <io.h>
#include <map>
#include <set>
#include <sstream>

namespace hub {

namespace {

static const size_t kMaxDapFrameBytes = 16ULL * 1024 * 1024;

std::string NormalizePathKey(const std::string &p)
{
    std::string out = enc::ToLowerAscii(p);
    for (char &c : out)
        if (c == '/') c = '\\';
    return out;
}

std::string BaseNameOf(const std::string &p)
{
    size_t pos = p.find_last_of("\\/");
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

bool ParseHitConditionExpr(const std::string &raw_in, std::string &out_op, int64_t &out_val)
{
    std::string s = enc::TrimAscii(raw_in);
    if (s.empty())
        return false;
    if (s.rfind(">=", 0) == 0)
    {
        out_op = ">=";
        out_val = _atoi64(enc::TrimAscii(s.substr(2)).c_str());
        return true;
    }
    if (s.rfind("==", 0) == 0)
    {
        out_op = "==";
        out_val = _atoi64(enc::TrimAscii(s.substr(2)).c_str());
        return true;
    }
    if (s[0] == '=')
    {
        out_op = "==";
        out_val = _atoi64(enc::TrimAscii(s.substr(1)).c_str());
        return true;
    }
    if (s[0] == '%')
    {
        out_op = "%";
        out_val = _atoi64(enc::TrimAscii(s.substr(1)).c_str());
        return out_val > 0;
    }
    if (std::isdigit((unsigned char)s[0]))
    {
        out_op = "==";
        out_val = _atoi64(s.c_str());
        return true;
    }
    return false;
}

std::string MapStopReason(const std::string &rsn, const std::string &pending_action, const std::string &state)
{
    std::string low = enc::ToLowerAscii(rsn);
    if (state == "crashed" || low == "exception" || low == "error")
        return "exception";
    if (low == "data breakpoint" || low == "watchpoint")
        return "data breakpoint";
    if (low == "entry")
        return "entry";
    if (low == "attach")
        return "attach";
    if (pending_action == "pause")
        return "pause";
    if (pending_action == "step")
        return "step";
    if (low == "breakpoint")
        return "breakpoint";
    return "breakpoint";
}

struct DapTransport {
    bool is_socket = false;
    SOCKET sock = INVALID_SOCKET;
    HANDLE h_in = INVALID_HANDLE_VALUE;
    HANDLE h_out = INVALID_HANDLE_VALUE;
    std::mutex write_mu;
    std::string rx_buf;

    bool ReadByte(char &ch)
    {
        char buf[4096];
        while (rx_buf.empty())
        {
            if (is_socket)
            {
                int n = recv(sock, buf, sizeof(buf), 0);
                if (n <= 0)
                    return false;
                rx_buf.append(buf, (size_t)n);
            }
            else
            {
                DWORD got = 0;
                if (!ReadFile(h_in, buf, 1, &got, nullptr) || got == 0)
                    return false;
                rx_buf.push_back(buf[0]);
            }
        }
        ch = rx_buf[0];
        rx_buf.erase(0, 1);
        return true;
    }

    bool ReadExact(size_t n, std::string &out)
    {
        out.clear();
        out.reserve(n);
        if (!rx_buf.empty())
        {
            size_t take = std::min(n, rx_buf.size());
            out.append(rx_buf, 0, take);
            rx_buf.erase(0, take);
        }
        char buf[8192];
        while (out.size() < n)
        {
            size_t need = n - out.size();
            if (is_socket)
            {
                int chunk = (int)std::min<size_t>(need, sizeof(buf));
                int got = recv(sock, buf, chunk, 0);
                if (got <= 0)
                    return false;
                out.append(buf, (size_t)got);
            }
            else
            {
                DWORD want = (DWORD)std::min<size_t>(need, sizeof(buf));
                DWORD got = 0;
                if (!ReadFile(h_in, buf, want, &got, nullptr) || got == 0)
                    return false;
                out.append(buf, (size_t)got);
            }
        }
        return true;
    }

    bool ReadFrame(std::string &out_body)
    {
        std::string hdrs;
        for (;;)
        {
            char c = 0;
            if (!ReadByte(c))
                return false;
            hdrs.push_back(c);
            if (hdrs.size() > 16384)
                return false;
            if (hdrs.size() >= 4 &&
                hdrs.compare(hdrs.size() - 4, 4, "\r\n\r\n") == 0)
                break;
            if (hdrs.size() >= 2 &&
                hdrs.compare(hdrs.size() - 2, 2, "\n\n") == 0)
                break;
        }

        size_t content_len = 0;
        bool has_len = false;
        std::istringstream iss(hdrs);
        std::string line;
        while (std::getline(iss, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            std::string low = enc::ToLowerAscii(line);
            if (low.rfind("content-length:", 0) == 0)
            {
                content_len = (size_t)_atoi64(enc::TrimAscii(line.substr(15)).c_str());
                has_len = true;
            }
        }
        if (!has_len || content_len == 0 || content_len > kMaxDapFrameBytes)
            return false;
        return ReadExact(content_len, out_body);
    }

    bool WriteFrame(const std::string &body)
    {
        std::string pkt = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        std::lock_guard<std::mutex> lock(write_mu);
        size_t sent = 0;
        while (sent < pkt.size())
        {
            if (is_socket)
            {
                int n = send(sock, pkt.data() + sent, (int)(pkt.size() - sent), 0);
                if (n <= 0)
                    return false;
                sent += (size_t)n;
            }
            else
            {
                DWORD chunk = (DWORD)std::min<size_t>(pkt.size() - sent, 0x100000u);
                DWORD written = 0;
                if (!WriteFile(h_out, pkt.data() + sent, chunk, &written, nullptr) || written == 0)
                    return false;
                sent += (size_t)written;
            }
        }
        if (!is_socket && h_out != INVALID_HANDLE_VALUE)
            FlushFileBuffers(h_out);
        return true;
    }
};

struct VarRefEntry {
    enum Kind { ScopeLocals, ScopeGlobals, ScopeRuntime, DbProperty, StaticChildren };
    Kind kind = ScopeLocals;
    int frame_level = 0;
    int context_id = 0;
    std::string fullname;
    json::Value static_vars;
};

struct WatchpointEntry {
    int slot = -1;
    std::string var_name;
    std::string mode;
};

class DapConnHandler {
public:
    DapConnHandler(SessionManager &sessions, ToolRegistry &registry, DapTransport &transport)
        : sessions_(sessions), registry_(registry), transport_(transport) {}

    ~DapConnHandler()
    {
        StopEventThread();
    }

    void Run()
    {
        StartEventThread();
        listener_id_ = sessions_.AddEventListener([this](const SessionEvent &ev) {
            {
                std::lock_guard<std::mutex> lock(ev_mu_);
                if (ev_stop_)
                    return;
                ev_queue_.push_back(ev);
            }
            ev_cv_.notify_one();
        });

        std::string body;
        while (!disconnect_requested_ && transport_.ReadFrame(body))
        {
            json::Value msg;
            if (!json::Parse(body, msg) || !msg.IsObject())
                continue;
            std::string type = msg.find("type") ? msg.find("type")->AsString() : std::string();
            if (type == "request")
                HandleRequest(msg);
        }

        if (listener_id_ != 0)
        {
            sessions_.RemoveEventListener(listener_id_);
            listener_id_ = 0;
        }
        StopEventThread();
        CleanupOnTransportEnd();
    }

private:
    int64_t NextSeq()
    {
        return seq_.fetch_add(1, std::memory_order_relaxed);
    }

    void SendEvent(const std::string &event_name, json::Value body = json::Value::Null())
    {
        json::Value ev = json::Value::Object();
        ev.Set("seq", json::Value::Int(NextSeq()));
        ev.Set("type", json::Value::String("event"));
        ev.Set("event", json::Value::String(event_name));
        if (!body.IsNull())
            ev.Set("body", std::move(body));
        transport_.WriteFrame(json::Dump(ev));
    }

    void SendResponse(int64_t req_seq, const std::string &cmd, bool success,
                      const std::string &err_msg = std::string(),
                      json::Value body = json::Value::Null())
    {
        json::Value rep = json::Value::Object();
        rep.Set("seq", json::Value::Int(NextSeq()));
        rep.Set("type", json::Value::String("response"));
        rep.Set("request_seq", json::Value::Int(req_seq));
        rep.Set("command", json::Value::String(cmd));
        rep.Set("success", json::Value::Bool(success));
        if (!success && !err_msg.empty())
            rep.Set("message", json::Value::String(err_msg));
        if (!body.IsNull())
            rep.Set("body", std::move(body));
        transport_.WriteFrame(json::Dump(rep));
    }

    void SendConsole(const std::string &category, const std::string &text)
    {
        if (text.empty())
            return;
        json::Value b = json::Value::Object();
        b.Set("category", json::Value::String(category));
        b.Set("output", json::Value::String(text));
        SendEvent("output", std::move(b));
    }

    void StartEventThread()
    {
        ev_stop_ = false;
        ev_thread_ = std::thread([this]() {
            for (;;)
            {
                SessionEvent ev;
                {
                    std::unique_lock<std::mutex> lock(ev_mu_);
                    ev_cv_.wait(lock, [&] { return ev_stop_ || !ev_queue_.empty(); });
                    if (ev_stop_ && ev_queue_.empty())
                        break;
                    ev = std::move(ev_queue_.front());
                    ev_queue_.pop_front();
                }
                ProcessSessionEvent(ev);
            }
        });
    }

    void StopEventThread()
    {
        {
            std::lock_guard<std::mutex> lock(ev_mu_);
            ev_stop_ = true;
        }
        ev_cv_.notify_all();
        if (ev_thread_.joinable() && ev_thread_.get_id() != std::this_thread::get_id())
            ev_thread_.join();
    }

    void FlushNewLogpoints(const std::string &sid)
    {
        if (sid.empty())
            return;
        json::Value args = json::Value::Object();
        args.Set("session_id", json::Value::String(sid));
        args.Set("since_seq", json::Value::Int(last_logpoint_seq_));
        args.Set("kind_filter", json::Value::Int(2)); // EventKind::Logpoint
        args.Set("max_events", json::Value::Int(200));
        json::Value tr = registry_.CallTool("trace_read", args);
        if (!tr.find("ok") || !tr.find("ok")->AsBool(false))
            return;
        const json::Value *evs = tr.find("events");
        if (!evs || !evs->IsArray())
            return;
        for (const auto &e : evs->items)
        {
            int64_t sq = e.find("seq") ? e.find("seq")->AsInt64(0) : 0;
            if (sq > last_logpoint_seq_)
                last_logpoint_seq_ = sq;
            std::string file = e.find("file") ? BaseNameOf(e.find("file")->AsString()) : std::string();
            int64_t line = e.find("line") ? e.find("line")->AsInt64(0) : 0;
            std::string msg = e.find("message") ? e.find("message")->AsString() : std::string();
            SendConsole("console", "[Logpoint " + file + ":" + std::to_string(line) + "] " + msg + "\n");
        }
    }

    void ProcessSessionEvent(const SessionEvent &ev)
    {
        std::string cur_sid;
        bool cfg_done = false;
        std::string pending;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            cur_sid = active_session_id_;
            cfg_done = config_done_;
            pending = pending_stop_action_;
        }
        if (cur_sid.empty() || ev.session_id != cur_sid)
            return;

        if (ev.type == "output")
        {
            std::string cat = ev.data.find("category") ? ev.data.find("category")->AsString() : "stdout";
            std::string txt = ev.data.find("text") ? ev.data.find("text")->AsString() : std::string();
            SendConsole(cat, txt);
        }
        else if (ev.type == "dialog")
        {
            if (const json::Value *dlg = ev.data.find("dialog"))
            {
                std::string formatted = dlg->find("formatted") ? dlg->find("formatted")->AsString() : std::string();
                std::string title = dlg->find("title") ? dlg->find("title")->AsString() : "Dialog";
                std::string raw = dlg->find("raw") ? dlg->find("raw")->AsString() : std::string();
                SendConsole("console", "[AHK Dialog Suppressed] " +
                            (formatted.empty() ? (title + ": " + raw) : formatted) + "\n");
            }
        }
        else if (ev.type == "logpoint")
        {
            std::string msg = ev.data.find("message") ? ev.data.find("message")->AsString() : json::Dump(ev.data);
            SendConsole("console", "[Logpoint] " + msg + "\n");
        }
        else if (ev.type == "watchpoint")
        {
            std::string msg = ev.data.find("message") ? ev.data.find("message")->AsString() : json::Dump(ev.data);
            SendConsole("console", "[Watchpoint DR" +
                        std::to_string(ev.data.find("slot") ? ev.data.find("slot")->AsInt64(0) : 0) +
                        "] " + msg + "\n");
            if (ev.data.find("pause") && ev.data.find("pause")->AsBool(false))
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                pending_stop_action_ = "data breakpoint";
            }
        }
        else if (ev.type == "crash")
        {
            std::string code = ev.data.find("code") ? ev.data.find("code")->AsString() : "0x?";
            std::string nm = ev.data.find("name") ? ev.data.find("name")->AsString() : "Crash";
            SendConsole("stderr", "[AHK Crash] " + code + " (" + nm + ")\n");
            json::Value sb = json::Value::Object();
            sb.Set("reason", json::Value::String("exception"));
            sb.Set("description", json::Value::String(code + " " + nm));
            sb.Set("threadId", json::Value::Int(1));
            sb.Set("allThreadsStopped", json::Value::Bool(true));
            SendEvent("stopped", std::move(sb));
        }
        else if (ev.type == "continued")
        {
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                var_refs_.clear();
                next_var_ref_ = 100;
            }
            if (cfg_done)
            {
                json::Value cb = json::Value::Object();
                cb.Set("threadId", json::Value::Int(1));
                cb.Set("allThreadsContinued", json::Value::Bool(true));
                SendEvent("continued", std::move(cb));
            }
        }
        else if (ev.type == "stopped")
        {
            if (!cfg_done)
                return;
            FlushNewLogpoints(cur_sid);
            std::string raw_rsn = ev.data.find("reason") ? ev.data.find("reason")->AsString() : std::string();
            auto s = sessions_.GetSession(cur_sid);
            std::string st_str;
            if (s)
            {
                std::lock_guard<std::mutex> sl(s->mu);
                st_str = s->state;
                if (raw_rsn.empty())
                    raw_rsn = s->stop_reason;
            }
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                pending = pending_stop_action_;
                pending_stop_action_.clear();
            }
            std::string mapped = (pending == "data breakpoint") ? "data breakpoint" : MapStopReason(raw_rsn, pending, st_str);
            json::Value sb = json::Value::Object();
            sb.Set("reason", json::Value::String(mapped));
            sb.Set("threadId", json::Value::Int(1));
            sb.Set("allThreadsStopped", json::Value::Bool(true));
            SendEvent("stopped", std::move(sb));
        }
        else if (ev.type == "exited" || ev.type == "terminated")
        {
            FlushNewLogpoints(cur_sid);
            int64_t code = ev.data.find("exitCode") ? ev.data.find("exitCode")->AsInt64(0) : 0;
            json::Value eb = json::Value::Object();
            eb.Set("exitCode", json::Value::Int(code));
            SendEvent("exited", std::move(eb));
            SendEvent("terminated", json::Value::Object());
        }
    }

    void CleanupOnTransportEnd()
    {
        std::string sid;
        bool co_debug = false;
        bool attached = false;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            sid = active_session_id_;
            co_debug = is_co_debug_;
            attached = is_attached_;
            active_session_id_.clear();
        }
        if (sid.empty() || co_debug)
            return;
        json::Value args = json::Value::Object();
        args.Set("session_id", json::Value::String(sid));
        registry_.CallTool(attached ? "debug_detach" : "debug_terminate", args);
    }

    std::string ActiveSid()
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        return active_session_id_;
    }

    int AllocVarRef(VarRefEntry entry)
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        int id = next_var_ref_++;
        var_refs_[id] = std::move(entry);
        return id;
    }

    json::Value PropertyToDapVariable(const DbgpProperty &p, int frame_level, int context_id)
    {
        json::Value v = json::Value::Object();
        v.Set("name", json::Value::String(p.name));
        std::string disp = p.value;
        if (!p.classname.empty() && p.has_children)
            disp = p.classname + (disp.empty() ? "" : (" " + disp));
        v.Set("value", json::Value::String(disp));
        if (!p.type.empty())
            v.Set("type", json::Value::String(p.type));
        std::string eval_name = p.fullname.empty() ? p.name : p.fullname;
        if (!eval_name.empty())
            v.Set("evaluateName", json::Value::String(eval_name));
        int child_ref = 0;
        if (p.has_children || !p.children.empty())
        {
            VarRefEntry e;
            e.kind = VarRefEntry::DbProperty;
            e.frame_level = frame_level;
            e.context_id = context_id;
            e.fullname = eval_name;
            child_ref = AllocVarRef(std::move(e));
        }
        v.Set("variablesReference", json::Value::Int(child_ref));
        if (p.has_children)
            v.Set("namedVariables", json::Value::Int(std::max(1, p.num_children)));
        return v;
    }

    void ApplyLineBreakpoints(const std::string &file_path, const json::Value *req_bps, json::Value &out_bps)
    {
        std::string sid = ActiveSid();
        out_bps = json::Value::Array();
        if (sid.empty())
            return;

        std::string key = NormalizePathKey(file_path);
        std::vector<int64_t> old_ids;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            auto it = bp_ids_by_file_.find(key);
            if (it != bp_ids_by_file_.end())
            {
                old_ids = std::move(it->second);
                bp_ids_by_file_.erase(it);
            }
        }
        for (int64_t id : old_ids)
        {
            json::Value rm = json::Value::Object();
            rm.Set("session_id", json::Value::String(sid));
            rm.Set("id", json::Value::Int(id));
            registry_.CallTool("breakpoint_remove", rm);
        }

        std::vector<int64_t> new_ids;
        if (req_bps && req_bps->IsArray())
        {
            for (const auto &b : req_bps->items)
            {
                int64_t line = b.find("line") ? b.find("line")->AsInt64(0) : 0;
                json::Value args = json::Value::Object();
                args.Set("session_id", json::Value::String(sid));
                args.Set("type", json::Value::String("line"));
                args.Set("file", json::Value::String(file_path));
                args.Set("line", json::Value::Int(line));
                if (const json::Value *cv = b.find("condition"))
                    if (cv->IsString() && !cv->AsString().empty())
                        args.Set("condition", *cv);
                if (const json::Value *hv = b.find("hitCondition"))
                {
                    if (hv->IsString() && !hv->AsString().empty())
                    {
                        std::string op;
                        int64_t hval = 0;
                        if (ParseHitConditionExpr(hv->AsString(), op, hval))
                        {
                            args.Set("hit_condition", json::Value::String(op));
                            args.Set("hit_value", json::Value::Int(hval));
                        }
                    }
                }
                if (const json::Value *lv = b.find("logMessage"))
                    if (lv->IsString() && !lv->AsString().empty())
                        args.Set("log_message", *lv);

                json::Value rep = registry_.CallTool("breakpoint_set", args);
                bool ok = rep.find("ok") && rep.find("ok")->AsBool(false);
                int64_t id = rep.find("id") ? rep.find("id")->AsInt64(0) : 0;
                if (ok && id > 0)
                    new_ids.push_back(id);

                json::Value dbp = json::Value::Object();
                if (id > 0) dbp.Set("id", json::Value::Int(id));
                dbp.Set("verified", json::Value::Bool(ok));
                dbp.Set("line", json::Value::Int(line));
                if (!ok && rep.find("error"))
                    dbp.Set("message", *rep.find("error"));
                out_bps.Push(std::move(dbp));
            }
        }
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            bp_ids_by_file_[key] = std::move(new_ids);
        }
    }

    std::string HandleReplCommand(const std::string &expr, const std::string &sid)
    {
        std::string cmd_line = enc::TrimAscii(expr);
        std::string verb = cmd_line;
        std::string rest;
        size_t sp = cmd_line.find_first_of(" \t");
        if (sp != std::string::npos)
        {
            verb = enc::ToLowerAscii(cmd_line.substr(0, sp));
            rest = enc::TrimAscii(cmd_line.substr(sp + 1));
        }
        else
        {
            verb = enc::ToLowerAscii(verb);
        }

        if (verb == ":help")
        {
            return "AHK-MCP REPL commands:\n"
                   "  :keys               - read recent KeyHistory events\n"
                   "  :hotkeys            - list registered hotkeys & conflicts\n"
                   "  :hooks [on|off|reclaim] - toggle or reclaim LL hooks\n"
                   "  :inject <combo>     - inject synthetic key/hotkey into session\n"
                   "  :dialogs            - list suppressed MsgBox/Error dialogs\n"
                   "  :gui [show|hide]    - list or reveal memory-only GUI windows\n"
                   "  :trace [N]          - show last N traced lines/Win32 calls\n"
                   "  :profile            - show top profiler hotspots\n"
                   "  :export [path]      - export self-contained Time-Travel HTML\n"
                   "  :sessions           - list all active MCP/human sessions\n"
                   "  :use <session_id>   - switch Co-Debug target session\n";
        }
        if (verb == ":sessions")
        {
            return json::DumpPretty(registry_.CallTool("debug_sessions", json::Value::Object()));
        }
        if (verb == ":use")
        {
            auto s = sessions_.GetSession(rest);
            if (!s) return "Unknown session: " + rest;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                active_session_id_ = rest;
                is_co_debug_ = true;
            }
            return "Switched active DAP session to " + rest;
        }
        if (sid.empty())
            return "No active debug session.";

        if (verb == ":keys")
        {
            json::Value a = json::Value::Object();
            a.Set("session_id", json::Value::String(sid));
            a.Set("action", json::Value::String("read"));
            a.Set("max_events", json::Value::Int(30));
            return json::DumpPretty(registry_.CallTool("key_history", a));
        }
        if (verb == ":hotkeys")
        {
            json::Value a = json::Value::Object();
            a.Set("session_id", json::Value::String(sid));
            a.Set("action", json::Value::String("hotkeys"));
            return json::DumpPretty(registry_.CallTool("key_history", a));
        }
        if (verb == ":hooks")
        {
            json::Value a = json::Value::Object();
            a.Set("session_id", json::Value::String(sid));
            std::string sub = enc::ToLowerAscii(rest);
            if (sub == "on") { a.Set("action", json::Value::String("toggle_hooks")); a.Set("enabled", json::Value::Bool(true)); }
            else if (sub == "off") { a.Set("action", json::Value::String("toggle_hooks")); a.Set("enabled", json::Value::Bool(false)); }
            else if (sub == "reclaim") { a.Set("action", json::Value::String("reclaim_hooks")); }
            else { a.Set("action", json::Value::String("hooks")); }
            return json::DumpPretty(registry_.CallTool("key_history", a));
        }
        if (verb == ":inject")
        {
            json::Value a = json::Value::Object();
            a.Set("session_id", json::Value::String(sid));
            a.Set("action", json::Value::String("inject"));
            a.Set("key", json::Value::String(rest));
            return json::DumpPretty(registry_.CallTool("key_history", a));
        }
        if (verb == ":dialogs")
        {
            auto s = sessions_.GetSession(sid);
            if (!s) return "Session closed.";
            json::Value arr = json::Value::Array();
            {
                std::lock_guard<std::mutex> lock(s->mu);
                arr.items = s->dialogs;
            }
            return json::DumpPretty(arr);
        }
        if (verb == ":gui")
        {
            json::Value a = json::Value::Object();
            a.Set("session_id", json::Value::String(sid));
            std::string sub = enc::ToLowerAscii(rest);
            a.Set("action", json::Value::String(sub.empty() ? "list" : sub));
            return json::DumpPretty(registry_.CallTool("gui_render", a));
        }
        if (verb == ":trace")
        {
            int n = rest.empty() ? 25 : std::max(1, atoi(rest.c_str()));
            json::Value a = json::Value::Object();
            a.Set("session_id", json::Value::String(sid));
            a.Set("max_events", json::Value::Int(n));
            return json::DumpPretty(registry_.CallTool("trace_read", a));
        }
        if (verb == ":profile")
        {
            json::Value a = json::Value::Object();
            a.Set("session_id", json::Value::String(sid));
            return json::DumpPretty(registry_.CallTool("profile_get", a));
        }
        if (verb == ":export")
        {
            json::Value a = json::Value::Object();
            a.Set("session_id", json::Value::String(sid));
            a.Set("format", json::Value::String("html"));
            if (!rest.empty()) a.Set("output_path", json::Value::String(rest));
            return json::DumpPretty(registry_.CallTool("trace_export", a));
        }
        return "Unknown REPL command '" + verb + "'. Try :help";
    }

    void HandleRequest(const json::Value &req)
    {
        int64_t rseq = req.find("seq") ? req.find("seq")->AsInt64(0) : 0;
        std::string cmd = req.find("command") ? req.find("command")->AsString() : std::string();
        json::Value empty_obj = json::Value::Object();
        const json::Value &args = (req.find("arguments") && req.find("arguments")->IsObject())
                                      ? *req.find("arguments")
                                      : empty_obj;

        if (cmd == "initialize")
        {
            json::Value caps = json::Value::Object();
            caps.Set("supportsConfigurationDoneRequest", json::Value::Bool(true));
            caps.Set("supportsConditionalBreakpoints", json::Value::Bool(true));
            caps.Set("supportsHitConditionalBreakpoints", json::Value::Bool(true));
            caps.Set("supportsLogPoints", json::Value::Bool(true));
            caps.Set("supportsDataBreakpoints", json::Value::Bool(true));
            caps.Set("supportsEvaluateForHovers", json::Value::Bool(true));
            caps.Set("supportsSetVariable", json::Value::Bool(true));
            caps.Set("supportsTerminateRequest", json::Value::Bool(true));
            caps.Set("supportsExceptionInfoRequest", json::Value::Bool(true));
            caps.Set("supportsCompletionsRequest", json::Value::Bool(true));
            caps.Set("supportsLoadedSourcesRequest", json::Value::Bool(true));
            caps.Set("supportsClipboardContext", json::Value::Bool(true));
            json::Value filters = json::Value::Array();
            json::Value fall = json::Value::Object();
            fall.Set("filter", json::Value::String("all"));
            fall.Set("label", json::Value::String("All AHK Exceptions & Errors"));
            fall.Set("default", json::Value::Bool(false));
            filters.Push(std::move(fall));
            caps.Set("exceptionBreakpointFilters", std::move(filters));
            SendResponse(rseq, cmd, true, "", std::move(caps));
            SendEvent("initialized", json::Value::Object());
            return;
        }

        if (cmd == "launch")
        {
            std::string join_sid = args.find("sessionId") ? args.find("sessionId")->AsString() : std::string();
            if (!join_sid.empty())
            {
                auto s = sessions_.GetSession(join_sid);
                if (!s)
                {
                    SendResponse(rseq, cmd, false, "unknown debug session: " + join_sid);
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(state_mu_);
                    active_session_id_ = join_sid;
                    is_co_debug_ = true;
                    is_attached_ = false;
                    user_stop_on_entry_ = true;
                }
                SendResponse(rseq, cmd, true, "", json::Value::Object());
                return;
            }

            json::Value la = json::Value::Object();
            if (const json::Value *v = args.find("program"))
                if (v->IsString() && !v->AsString().empty())
                    la.Set("file", *v);
            if (!la.find("file"))
            {
                if (const json::Value *v = args.find("source"))
                    la.Set("source", *v);
            }
            if (const json::Value *v = args.find("interpreter")) la.Set("interpreter", *v);
            if (const json::Value *v = args.find("args")) la.Set("args", *v);
            if (const json::Value *v = args.find("cwd")) la.Set("cwd", *v);
            if (const json::Value *v = args.find("env")) la.Set("env", *v);
            bool user_stop = args.find("stopOnEntry") ? args.find("stopOnEntry")->AsBool(false) : false;
            la.Set("stop_on_entry", json::Value::Bool(true)); // pause until configurationDone
            la.Set("headless", json::Value::Bool(args.find("headless") ? args.find("headless")->AsBool(false) : false));
            la.Set("suppress_dialogs", json::Value::Bool(args.find("suppressDialogs") ? args.find("suppressDialogs")->AsBool(true) : true));
            la.Set("render_gui", json::Value::Bool(args.find("renderGui") ? args.find("renderGui")->AsBool(false) : false));
            la.Set("block_hooks", json::Value::Bool(args.find("blockHooks") ? args.find("blockHooks")->AsBool(false) : false));
            la.Set("trace", json::Value::Bool(args.find("trace") ? args.find("trace")->AsBool(true) : true));

            json::Value res = registry_.CallTool("debug_launch", la);
            if (!res.find("ok") || !res.find("ok")->AsBool(false))
            {
                std::string err = res.find("error") ? res.find("error")->AsString() : "debug_launch failed";
                SendResponse(rseq, cmd, false, err);
                return;
            }
            std::string sid = res.find("sessionId") ? res.find("sessionId")->AsString() : std::string();
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                active_session_id_ = sid;
                is_co_debug_ = false;
                is_attached_ = false;
                user_stop_on_entry_ = user_stop;
            }
            SendResponse(rseq, cmd, true, "", json::Value::Object());
            return;
        }

        if (cmd == "attach")
        {
            std::string join_sid = args.find("sessionId") ? args.find("sessionId")->AsString() : std::string();
            if (!join_sid.empty())
            {
                auto s = sessions_.GetSession(join_sid);
                if (!s)
                {
                    SendResponse(rseq, cmd, false, "unknown debug session: " + join_sid);
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(state_mu_);
                    active_session_id_ = join_sid;
                    is_co_debug_ = true;
                    is_attached_ = true;
                    user_stop_on_entry_ = true;
                }
                SendResponse(rseq, cmd, true, "", json::Value::Object());
                return;
            }

            int64_t pid = args.find("processId") ? args.find("processId")->AsInt64(0) : 0;
            json::Value aa = json::Value::Object();
            aa.Set("pid", json::Value::Int(pid));
            bool user_pause = args.find("pauseOnAttach") ? args.find("pauseOnAttach")->AsBool(true) : true;
            aa.Set("pause_on_attach", json::Value::Bool(true));
            aa.Set("suppress_dialogs", json::Value::Bool(args.find("suppressDialogs") ? args.find("suppressDialogs")->AsBool(true) : true));
            aa.Set("render_gui", json::Value::Bool(args.find("renderGui") ? args.find("renderGui")->AsBool(true) : true));
            aa.Set("block_hooks", json::Value::Bool(args.find("blockHooks") ? args.find("blockHooks")->AsBool(false) : false));
            aa.Set("trace", json::Value::Bool(args.find("trace") ? args.find("trace")->AsBool(true) : true));

            json::Value res = registry_.CallTool("debug_attach", aa);
            if (!res.find("ok") || !res.find("ok")->AsBool(false))
            {
                std::string err = res.find("error") ? res.find("error")->AsString() : "debug_attach failed";
                SendResponse(rseq, cmd, false, err);
                return;
            }
            std::string sid = res.find("sessionId") ? res.find("sessionId")->AsString() : std::string();
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                active_session_id_ = sid;
                is_co_debug_ = false;
                is_attached_ = true;
                user_stop_on_entry_ = user_pause;
            }
            SendResponse(rseq, cmd, true, "", json::Value::Object());
            return;
        }

        if (cmd == "configurationDone")
        {
            std::string sid;
            bool stop_on = false;
            bool co_debug = false;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                sid = active_session_id_;
                stop_on = user_stop_on_entry_;
                co_debug = is_co_debug_;
                config_done_ = true;
            }
            SendResponse(rseq, cmd, true, "", json::Value::Object());

            auto s = sessions_.GetSession(sid);
            if (s)
            {
                std::string cur_state, cur_reason;
                {
                    std::lock_guard<std::mutex> sl(s->mu);
                    cur_state = s->state;
                    cur_reason = s->stop_reason;
                }
                if (co_debug)
                {
                    if (cur_state == "paused")
                    {
                        json::Value sb = json::Value::Object();
                        sb.Set("reason", json::Value::String(cur_reason.empty() ? "attach" : cur_reason));
                        sb.Set("threadId", json::Value::Int(1));
                        sb.Set("allThreadsStopped", json::Value::Bool(true));
                        SendEvent("stopped", std::move(sb));
                    }
                }
                else if (stop_on)
                {
                    json::Value sb = json::Value::Object();
                    sb.Set("reason", json::Value::String(is_attached_ ? "attach" : "entry"));
                    sb.Set("threadId", json::Value::Int(1));
                    sb.Set("allThreadsStopped", json::Value::Bool(true));
                    SendEvent("stopped", std::move(sb));
                }
                else if (s->dbgp && s->dbgp->IsConnected())
                {
                    {
                        std::lock_guard<std::mutex> sl(s->mu);
                        s->state = "running";
                        s->stop_reason.clear();
                    }
                    bool paused = false;
                    std::string st, rsn, err;
                    s->dbgp->Continue("run", 0, paused, st, rsn, err);
                }
            }
            return;
        }

        if (cmd == "setBreakpoints")
        {
            const json::Value *src = args.find("source");
            std::string file_path = (src && src->find("path")) ? src->find("path")->AsString() : std::string();
            if (file_path.empty())
            {
                if (auto s = sessions_.GetSession(ActiveSid()))
                    file_path = enc::WideToUtf8(s->script_path);
            }
            json::Value bps_arr;
            ApplyLineBreakpoints(file_path, args.find("breakpoints"), bps_arr);
            json::Value b = json::Value::Object();
            b.Set("breakpoints", std::move(bps_arr));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "setExceptionBreakpoints")
        {
            std::string sid = ActiveSid();
            bool want_all = false;
            if (const json::Value *flt = args.find("filters"))
                for (const auto &f : flt->items)
                    if (f.IsString() && f.AsString() == "all")
                        want_all = true;
            if (!sid.empty())
            {
                if (exception_bp_id_ > 0 && !want_all)
                {
                    json::Value rm = json::Value::Object();
                    rm.Set("session_id", json::Value::String(sid));
                    rm.Set("id", json::Value::Int(exception_bp_id_));
                    registry_.CallTool("breakpoint_remove", rm);
                    exception_bp_id_ = 0;
                }
                else if (want_all && exception_bp_id_ == 0)
                {
                    json::Value sb = json::Value::Object();
                    sb.Set("session_id", json::Value::String(sid));
                    sb.Set("type", json::Value::String("exception"));
                    json::Value rep = registry_.CallTool("breakpoint_set", sb);
                    if (rep.find("ok") && rep.find("ok")->AsBool(false))
                        exception_bp_id_ = rep.find("id") ? rep.find("id")->AsInt64(0) : 0;
                }
            }
            json::Value b = json::Value::Object();
            json::Value arr = json::Value::Array();
            if (want_all)
            {
                json::Value item = json::Value::Object();
                item.Set("verified", json::Value::Bool(exception_bp_id_ > 0));
                arr.Push(std::move(item));
            }
            b.Set("breakpoints", std::move(arr));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "dataBreakpointInfo")
        {
            std::string nm = args.find("name") ? args.find("name")->AsString() : std::string();
            json::Value b = json::Value::Object();
            if (nm.empty())
            {
                b.Set("dataId", json::Value::Null());
                b.Set("description", json::Value::String("Variable name required"));
            }
            else
            {
                b.Set("dataId", json::Value::String("var:" + nm));
                b.Set("description", json::Value::String("Hardware Watchpoint (DR0-DR3) on " + nm));
                json::Value at = json::Value::Array();
                at.Push(json::Value::String("write"));
                at.Push(json::Value::String("readWrite"));
                b.Set("accessTypes", std::move(at));
                b.Set("canPersist", json::Value::Bool(true));
            }
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "setDataBreakpoints")
        {
            std::string sid = ActiveSid();
            for (const auto &w : active_watchpoints_)
            {
                if (w.slot >= 0 && !sid.empty())
                {
                    json::Value rm = json::Value::Object();
                    rm.Set("session_id", json::Value::String(sid));
                    rm.Set("slot", json::Value::Int(w.slot));
                    registry_.CallTool("watchpoint_remove", rm);
                }
            }
            active_watchpoints_.clear();

            json::Value out_arr = json::Value::Array();
            if (const json::Value *bps = args.find("breakpoints"))
            {
                for (const auto &db : bps->items)
                {
                    std::string did = db.find("dataId") ? db.find("dataId")->AsString() : std::string();
                    std::string vname = (did.rfind("var:", 0) == 0) ? did.substr(4) : did;
                    std::string atype = db.find("accessType") ? enc::ToLowerAscii(db.find("accessType")->AsString()) : "write";
                    std::string mode = (atype == "readwrite") ? "readwrite" : "write";

                    json::Value wp_args = json::Value::Object();
                    wp_args.Set("session_id", json::Value::String(sid));
                    wp_args.Set("var", json::Value::String(vname));
                    wp_args.Set("mode", json::Value::String(mode));
                    wp_args.Set("pause_on_hit", json::Value::Bool(true));
                    json::Value rep = registry_.CallTool("watchpoint_set", wp_args);
                    bool ok = rep.find("ok") && rep.find("ok")->AsBool(false);
                    int slot = rep.find("slot") ? (int)rep.find("slot")->AsInt64(-1) : -1;
                    if (ok && slot >= 0)
                        active_watchpoints_.push_back(WatchpointEntry{slot, vname, mode});

                    json::Value item = json::Value::Object();
                    item.Set("verified", json::Value::Bool(ok));
                    if (ok) item.Set("id", json::Value::Int(slot + 1));
                    else if (rep.find("error")) item.Set("message", *rep.find("error"));
                    out_arr.Push(std::move(item));
                }
            }
            json::Value b = json::Value::Object();
            b.Set("breakpoints", std::move(out_arr));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "threads")
        {
            std::string sid = ActiveSid();
            auto s = sessions_.GetSession(sid);
            DWORD pid = s ? s->pid : 0;
            json::Value th = json::Value::Object();
            th.Set("id", json::Value::Int(1));
            th.Set("name", json::Value::String("AHK Main Thread" + (pid ? (" (PID " + std::to_string((unsigned long)pid) + ")") : "")));
            json::Value arr = json::Value::Array();
            arr.Push(std::move(th));
            json::Value b = json::Value::Object();
            b.Set("threads", std::move(arr));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "stackTrace")
        {
            std::string sid = ActiveSid();
            json::Value sa = json::Value::Object();
            sa.Set("session_id", json::Value::String(sid));
            json::Value sr = registry_.CallTool("stack_get", sa);
            json::Value frames = json::Value::Array();
            if (sr.find("ok") && sr.find("ok")->AsBool(false))
            {
                if (const json::Value *farr = sr.find("frames"))
                {
                    for (const auto &f : farr->items)
                    {
                        int64_t lvl = f.find("level") ? f.find("level")->AsInt64(0) : 0;
                        std::string file = f.find("file") ? f.find("file")->AsString() : std::string();
                        int64_t line = f.find("line") ? f.find("line")->AsInt64(1) : 1;
                        std::string where = f.find("where") ? f.find("where")->AsString() : "main";
                        json::Value df = json::Value::Object();
                        df.Set("id", json::Value::Int(lvl + 1));
                        df.Set("name", json::Value::String(where.empty() ? ("Line " + std::to_string(line)) : where));
                        df.Set("line", json::Value::Int(std::max<int64_t>(1, line)));
                        df.Set("column", json::Value::Int(1));
                        if (!file.empty())
                        {
                            json::Value src = json::Value::Object();
                            src.Set("name", json::Value::String(BaseNameOf(file)));
                            src.Set("path", json::Value::String(file));
                            df.Set("source", std::move(src));
                        }
                        frames.Push(std::move(df));
                    }
                }
            }
            json::Value b = json::Value::Object();
            b.Set("totalFrames", json::Value::Int((int64_t)frames.items.size()));
            b.Set("stackFrames", std::move(frames));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "scopes")
        {
            int frame_id = args.find("frameId") ? (int)args.find("frameId")->AsInt64(1) : 1;
            int frame_lvl = std::max(0, frame_id - 1);
            int ref_loc = AllocVarRef(VarRefEntry{VarRefEntry::ScopeLocals, frame_lvl, 0, "", json::Value::Null()});
            int ref_glo = AllocVarRef(VarRefEntry{VarRefEntry::ScopeGlobals, frame_lvl, 1, "", json::Value::Null()});
            int ref_run = AllocVarRef(VarRefEntry{VarRefEntry::ScopeRuntime, frame_lvl, 0, "", json::Value::Null()});

            json::Value scopes = json::Value::Array();
            auto mk = [](const char *nm, int ref, bool exp) {
                json::Value s = json::Value::Object();
                s.Set("name", json::Value::String(nm));
                s.Set("variablesReference", json::Value::Int(ref));
                s.Set("expensive", json::Value::Bool(exp));
                return s;
            };
            scopes.Push(mk("Locals", ref_loc, false));
            scopes.Push(mk("Globals", ref_glo, false));
            scopes.Push(mk("AHK Runtime (Hotkeys / Dialogs / GUIs)", ref_run, true));
            json::Value b = json::Value::Object();
            b.Set("scopes", std::move(scopes));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "variables")
        {
            int vref = args.find("variablesReference") ? (int)args.find("variablesReference")->AsInt64(0) : 0;
            VarRefEntry entry;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                auto it = var_refs_.find(vref);
                if (it != var_refs_.end())
                {
                    entry = it->second;
                    found = true;
                }
            }
            json::Value vars = json::Value::Array();
            std::string sid = ActiveSid();
            auto s = sessions_.GetSession(sid);
            if (found && s)
            {
                if (entry.kind == VarRefEntry::StaticChildren)
                {
                    vars = entry.static_vars;
                }
                else if (entry.kind == VarRefEntry::ScopeRuntime)
                {
                    auto add_node = [&](const std::string &nm, const json::Value &arr_val) {
                        json::Value children = json::Value::Array();
                        if (arr_val.IsArray())
                        {
                            for (size_t i = 0; i < arr_val.items.size(); ++i)
                            {
                                json::Value cv = json::Value::Object();
                                cv.Set("name", json::Value::String("[" + std::to_string(i) + "]"));
                                cv.Set("value", json::Value::String(json::Dump(arr_val.items[i])));
                                cv.Set("variablesReference", json::Value::Int(0));
                                children.Push(std::move(cv));
                            }
                        }
                        int cref = children.items.empty() ? 0
                                   : AllocVarRef(VarRefEntry{VarRefEntry::StaticChildren, 0, 0, "", std::move(children)});
                        json::Value top = json::Value::Object();
                        top.Set("name", json::Value::String(nm));
                        top.Set("value", json::Value::String("(" + std::to_string(arr_val.IsArray() ? arr_val.items.size() : 0) + ")"));
                        top.Set("variablesReference", json::Value::Int(cref));
                        vars.Push(std::move(top));
                    };

                    json::Value kha = json::Value::Object();
                    kha.Set("session_id", json::Value::String(sid));
                    kha.Set("action", json::Value::String("hotkeys"));
                    json::Value hk = registry_.CallTool("key_history", kha);
                    if (const json::Value *a = hk.find("hotkeys")) add_node("Hotkeys", *a);

                    json::Value khh = json::Value::Object();
                    khh.Set("session_id", json::Value::String(sid));
                    khh.Set("action", json::Value::String("hooks"));
                    json::Value hks = registry_.CallTool("key_history", khh);
                    if (const json::Value *a = hks.find("hooks")) add_node("Hooks", *a);

                    json::Value dlgs = json::Value::Array();
                    {
                        std::lock_guard<std::mutex> sl(s->mu);
                        dlgs.items = s->dialogs;
                    }
                    add_node("SuppressedDialogs", dlgs);

                    json::Value ga = json::Value::Object();
                    ga.Set("session_id", json::Value::String(sid));
                    ga.Set("action", json::Value::String("list"));
                    json::Value gr = registry_.CallTool("gui_render", ga);
                    if (const json::Value *a = gr.find("windows")) add_node("MemoryGuis", *a);
                }
                else if (s->dbgp && s->dbgp->IsConnected())
                {
                    if (entry.kind == VarRefEntry::ScopeLocals || entry.kind == VarRefEntry::ScopeGlobals)
                    {
                        std::vector<DbgpProperty> props;
                        std::string err;
                        if (s->dbgp->GetContext(entry.context_id, entry.frame_level, props, err))
                            for (const auto &p : props)
                                vars.Push(PropertyToDapVariable(p, entry.frame_level, entry.context_id));
                    }
                    else if (entry.kind == VarRefEntry::DbProperty)
                    {
                        DbgpProperty prop;
                        std::string err;
                        if (s->dbgp->GetProperty(entry.fullname, entry.context_id, entry.frame_level, prop, err))
                            for (const auto &c : prop.children)
                                vars.Push(PropertyToDapVariable(c, entry.frame_level, entry.context_id));
                    }
                }
            }
            json::Value b = json::Value::Object();
            b.Set("variables", std::move(vars));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "setVariable")
        {
            int vref = args.find("variablesReference") ? (int)args.find("variablesReference")->AsInt64(0) : 0;
            std::string nm = args.find("name") ? args.find("name")->AsString() : std::string();
            std::string val = args.find("value") ? args.find("value")->AsString() : std::string();
            int ctx_id = 0;
            std::string fullname = nm;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                auto it = var_refs_.find(vref);
                if (it != var_refs_.end())
                {
                    ctx_id = it->second.context_id;
                    if (!it->second.fullname.empty())
                        fullname = it->second.fullname + "." + nm;
                }
            }
            json::Value va = json::Value::Object();
            va.Set("session_id", json::Value::String(ActiveSid()));
            va.Set("name", json::Value::String(fullname));
            va.Set("value", json::Value::String(val));
            va.Set("context_id", json::Value::Int(ctx_id));
            json::Value rep = registry_.CallTool("var_set", va);
            if (!rep.find("ok") || !rep.find("ok")->AsBool(false))
            {
                SendResponse(rseq, cmd, false, rep.find("error") ? rep.find("error")->AsString() : "var_set failed");
                return;
            }
            json::Value b = json::Value::Object();
            b.Set("value", json::Value::String(val));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "evaluate")
        {
            std::string expr = args.find("expression") ? args.find("expression")->AsString() : std::string();
            std::string trimmed = enc::TrimAscii(expr);
            std::string sid = ActiveSid();
            if (!trimmed.empty() && trimmed[0] == ':')
            {
                std::string res_txt = HandleReplCommand(trimmed, sid);
                json::Value b = json::Value::Object();
                b.Set("result", json::Value::String(res_txt));
                b.Set("variablesReference", json::Value::Int(0));
                SendResponse(rseq, cmd, true, "", std::move(b));
                return;
            }

            json::Value ea = json::Value::Object();
            ea.Set("session_id", json::Value::String(sid));
            ea.Set("expr", json::Value::String(expr));
            ea.Set("depth", json::Value::Int(2));
            json::Value rep = registry_.CallTool("eval", ea);
            if (!rep.find("ok") || !rep.find("ok")->AsBool(false))
            {
                std::string err = rep.find("error") ? rep.find("error")->AsString() : "eval failed";
                SendResponse(rseq, cmd, false, err);
                return;
            }
            std::string res_str;
            if (const json::Value *vv = rep.find("value"))
                res_str = vv->IsString() ? vv->AsString() : json::Dump(*vv);
            json::Value b = json::Value::Object();
            b.Set("result", json::Value::String(res_str));
            if (rep.find("type")) b.Set("type", *rep.find("type"));
            int cref = 0;
            if (const json::Value *ch = rep.find("children"))
            {
                if (ch->IsArray() && !ch->items.empty())
                {
                    json::Value dap_ch = json::Value::Array();
                    for (const auto &c : ch->items)
                    {
                        json::Value cv = json::Value::Object();
                        cv.Set("name", json::Value::String(c.find("name") ? c.find("name")->AsString() : "?"));
                        const json::Value *cvv = c.find("value");
                        cv.Set("value", json::Value::String(cvv ? (cvv->IsString() ? cvv->AsString() : json::Dump(*cvv)) : ""));
                        if (c.find("type")) cv.Set("type", *c.find("type"));
                        cv.Set("variablesReference", json::Value::Int(0));
                        dap_ch.Push(std::move(cv));
                    }
                    cref = AllocVarRef(VarRefEntry{VarRefEntry::StaticChildren, 0, 0, "", std::move(dap_ch)});
                }
            }
            b.Set("variablesReference", json::Value::Int(cref));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "continue" || cmd == "next" || cmd == "stepIn" || cmd == "stepOut")
        {
            std::string sid = ActiveSid();
            auto s = sessions_.GetSession(sid);
            if (!s || !s->dbgp || !s->dbgp->IsConnected())
            {
                SendResponse(rseq, cmd, false, "debugger is not connected");
                return;
            }
            std::string dbgp_mode = "run";
            std::string pending = "";
            if (cmd == "next") { dbgp_mode = "step_over"; pending = "step"; }
            else if (cmd == "stepIn") { dbgp_mode = "step_into"; pending = "step"; }
            else if (cmd == "stepOut") { dbgp_mode = "step_out"; pending = "step"; }
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                pending_stop_action_ = pending;
                var_refs_.clear();
                next_var_ref_ = 100;
            }
            {
                std::lock_guard<std::mutex> sl(s->mu);
                s->state = "running";
                s->stop_reason.clear();
            }
            bool paused = false;
            std::string st, rsn, err;
            if (!s->dbgp->Continue(dbgp_mode, 0, paused, st, rsn, err))
            {
                SendResponse(rseq, cmd, false, err.empty() ? "continue failed" : err);
                return;
            }
            json::Value b = json::Value::Object();
            if (cmd == "continue")
                b.Set("allThreadsContinued", json::Value::Bool(true));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "pause")
        {
            std::string sid = ActiveSid();
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                pending_stop_action_ = "pause";
            }
            json::Value pa = json::Value::Object();
            pa.Set("session_id", json::Value::String(sid));
            json::Value rep = registry_.CallTool("debug_pause", pa);
            bool ok = rep.find("ok") && rep.find("ok")->AsBool(false);
            SendResponse(rseq, cmd, ok, ok ? "" : (rep.find("error") ? rep.find("error")->AsString() : "pause failed"), json::Value::Object());
            return;
        }

        if (cmd == "terminate")
        {
            std::string sid = ActiveSid();
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                active_session_id_.clear();
            }
            if (!sid.empty())
            {
                json::Value ta = json::Value::Object();
                ta.Set("session_id", json::Value::String(sid));
                registry_.CallTool("debug_terminate", ta);
            }
            SendResponse(rseq, cmd, true, "", json::Value::Object());
            return;
        }

        if (cmd == "disconnect")
        {
            std::string sid;
            bool co_debug = false;
            bool attached = false;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                sid = active_session_id_;
                co_debug = is_co_debug_;
                attached = is_attached_;
                active_session_id_.clear();
                disconnect_requested_ = true;
            }
            if (!sid.empty() && !co_debug)
            {
                bool term = args.find("terminateDebuggee")
                                ? args.find("terminateDebuggee")->AsBool(!attached)
                                : !attached;
                json::Value da = json::Value::Object();
                da.Set("session_id", json::Value::String(sid));
                registry_.CallTool(term ? "debug_terminate" : "debug_detach", da);
            }
            SendResponse(rseq, cmd, true, "", json::Value::Object());
            return;
        }

        if (cmd == "loadedSources")
        {
            json::Value sa = json::Value::Object();
            sa.Set("session_id", json::Value::String(ActiveSid()));
            json::Value sr = registry_.CallTool("symbols_list", sa);
            json::Value srcs = json::Value::Array();
            if (const json::Value *farr = sr.find("files"))
            {
                for (const auto &f : farr->items)
                {
                    if (!f.IsString() || f.AsString().empty())
                        continue;
                    json::Value o = json::Value::Object();
                    o.Set("name", json::Value::String(BaseNameOf(f.AsString())));
                    o.Set("path", f);
                    srcs.Push(std::move(o));
                }
            }
            json::Value b = json::Value::Object();
            b.Set("sources", std::move(srcs));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "completions")
        {
            std::string text = args.find("text") ? enc::ToLowerAscii(args.find("text")->AsString()) : std::string();
            json::Value targets = json::Value::Array();
            static const char *const kReplCmds[] = {
                ":keys", ":hotkeys", ":hooks", ":inject", ":dialogs",
                ":gui", ":trace", ":profile", ":export", ":sessions", ":use", ":help"
            };
            for (const char *rc : kReplCmds)
            {
                std::string s(rc);
                if (text.empty() || s.find(text) != std::string::npos)
                {
                    json::Value t = json::Value::Object();
                    t.Set("label", json::Value::String(s));
                    t.Set("type", json::Value::String("keyword"));
                    targets.Push(std::move(t));
                }
            }
            json::Value sa = json::Value::Object();
            sa.Set("session_id", json::Value::String(ActiveSid()));
            json::Value sr = registry_.CallTool("symbols_list", sa);
            auto add_syms = [&](const char *key, const char *typ) {
                if (const json::Value *arr = sr.find(key))
                {
                    for (const auto &it : arr->items)
                    {
                        std::string nm = it.IsString() ? it.AsString()
                                                       : (it.find("name") ? it.find("name")->AsString() : std::string());
                        if (!nm.empty() && (text.empty() || enc::ToLowerAscii(nm).find(text) != std::string::npos))
                        {
                            json::Value t = json::Value::Object();
                            t.Set("label", json::Value::String(nm));
                            t.Set("type", json::Value::String(typ));
                            targets.Push(std::move(t));
                        }
                    }
                }
            };
            add_syms("functions", "function");
            add_syms("globals", "variable");
            json::Value b = json::Value::Object();
            b.Set("targets", std::move(targets));
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "exceptionInfo")
        {
            auto s = sessions_.GetSession(ActiveSid());
            json::Value cr = json::Value::Null();
            if (s)
            {
                std::lock_guard<std::mutex> sl(s->mu);
                cr = s->crash_report;
            }
            json::Value b = json::Value::Object();
            b.Set("exceptionId", json::Value::String(cr.find("code") ? cr.find("code")->AsString() : "AHKException"));
            b.Set("description", json::Value::String(cr.find("name") ? cr.find("name")->AsString() : "AHK Runtime Exception / Crash"));
            b.Set("breakMode", json::Value::String("always"));
            if (!cr.IsNull())
                b.Set("details", json::Value::Object());
            SendResponse(rseq, cmd, true, "", std::move(b));
            return;
        }

        if (cmd == "ahk/listProcesses")
        {
            SendResponse(rseq, cmd, true, "", registry_.CallTool("debug_processes", json::Value::Object()));
            return;
        }
        if (cmd == "ahk/listSessions")
        {
            SendResponse(rseq, cmd, true, "", registry_.CallTool("debug_sessions", json::Value::Object()));
            return;
        }
        if (cmd == "ahk/keyHistory" || cmd == "ahk/toggleHooks" || cmd == "ahk/guiRender" || cmd == "ahk/exportTrace")
        {
            json::Value ta = args;
            if (!ta.find("session_id"))
                ta.Set("session_id", json::Value::String(ActiveSid()));
            std::string tool_nm = "key_history";
            if (cmd == "ahk/toggleHooks") { tool_nm = "key_history"; if (!ta.find("action")) ta.Set("action", json::Value::String("toggle_hooks")); }
            else if (cmd == "ahk/guiRender") tool_nm = "gui_render";
            else if (cmd == "ahk/exportTrace") tool_nm = "trace_export";
            json::Value rep = registry_.CallTool(tool_nm, ta);
            bool ok = rep.find("ok") && rep.find("ok")->AsBool(false);
            SendResponse(rseq, cmd, ok, ok ? "" : (rep.find("error") ? rep.find("error")->AsString() : "failed"), std::move(rep));
            return;
        }

        SendResponse(rseq, cmd, false, "unsupported DAP request: " + cmd);
    }

    SessionManager &sessions_;
    ToolRegistry &registry_;
    DapTransport &transport_;
    std::atomic<int64_t> seq_{1};
    uint64_t listener_id_ = 0;

    std::mutex ev_mu_;
    std::condition_variable ev_cv_;
    std::deque<SessionEvent> ev_queue_;
    bool ev_stop_ = false;
    std::thread ev_thread_;

    std::mutex state_mu_;
    std::string active_session_id_;
    bool is_co_debug_ = false;
    bool is_attached_ = false;
    bool user_stop_on_entry_ = false;
    bool config_done_ = false;
    bool disconnect_requested_ = false;
    std::string pending_stop_action_;
    int64_t last_logpoint_seq_ = 0;
    int64_t exception_bp_id_ = 0;
    int next_var_ref_ = 100;
    std::map<int, VarRefEntry> var_refs_;
    std::map<std::string, std::vector<int64_t>> bp_ids_by_file_;
    std::vector<WatchpointEntry> active_watchpoints_;
};

bool IsLoopbackHost(const std::string &host)
{
    std::string low = enc::ToLowerAscii(enc::TrimAscii(host));
    return low.empty() || low == "127.0.0.1" || low == "localhost" || low == "::1";
}

} // namespace

DapServer::DapServer(SessionManager &sessions, ToolRegistry &registry)
    : sessions_(sessions), registry_(registry)
{
}

DapServer::~DapServer()
{
    StopTcpServer();
}

int DapServer::RunStdio()
{
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    DapTransport tr;
    tr.is_socket = false;
    tr.h_in = GetStdHandle(STD_INPUT_HANDLE);
    tr.h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    DapConnHandler conn(sessions_, registry_, tr);
    conn.Run();
    return 0;
}

bool DapServer::StartTcpServer(const std::string &host, uint16_t port, std::string &out_err)
{
    if (tcp_running_.load())
    {
        out_err = "DAP TCP server is already running";
        return false;
    }
    if (!IsLoopbackHost(host))
    {
        out_err = "DAP TCP server only permits loopback bind addresses (127.0.0.1 / localhost)";
        return false;
    }

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET)
    {
        out_err = "socket() failed for DAP TCP server";
        return false;
    }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(ls, (const sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(ls, 8) == SOCKET_ERROR)
    {
        closesocket(ls);
        out_err = "could not bind DAP TCP server on 127.0.0.1:" + std::to_string((unsigned)port);
        return false;
    }
    int len = sizeof(addr);
    if (getsockname(ls, (sockaddr *)&addr, &len) == SOCKET_ERROR)
    {
        closesocket(ls);
        out_err = "getsockname() failed for DAP TCP server";
        return false;
    }

    listen_sock_ = ls;
    bound_port_.store(ntohs(addr.sin_port));
    tcp_stop_.store(false);
    tcp_running_.store(true);
    accept_thread_ = std::thread(&DapServer::AcceptLoop, this);
    return true;
}

void DapServer::AcceptLoop()
{
    for (;;)
    {
        if (tcp_stop_.load() || listen_sock_ == INVALID_SOCKET)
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

        auto ac = std::make_shared<ActiveConn>();
        ac->sock.store(cs);
        {
            std::lock_guard<std::mutex> lock(conns_mu_);
            // Reap finished connections before adding a new one
            for (auto it = active_conns_.begin(); it != active_conns_.end();)
            {
                if ((*it)->done.load() && (*it)->th.joinable())
                {
                    (*it)->th.join();
                    it = active_conns_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            active_conns_.push_back(ac);
        }

        ac->th = std::thread([this, ac]() {
            DapTransport tr;
            tr.is_socket = true;
            tr.sock = ac->sock.load();
            DapConnHandler conn(sessions_, registry_, tr);
            conn.Run();
            SOCKET s = ac->sock.exchange(INVALID_SOCKET);
            if (s != INVALID_SOCKET)
            {
                shutdown(s, SD_BOTH);
                closesocket(s);
            }
            ac->done.store(true);
        });
    }
}

void DapServer::StopTcpServer()
{
    if (!tcp_running_.exchange(false))
        return;
    tcp_stop_.store(true);
    if (listen_sock_ != INVALID_SOCKET)
    {
        closesocket(listen_sock_);
        listen_sock_ = INVALID_SOCKET;
    }
    if (accept_thread_.joinable())
        accept_thread_.join();

    std::vector<std::shared_ptr<ActiveConn>> conns;
    {
        std::lock_guard<std::mutex> lock(conns_mu_);
        conns.swap(active_conns_);
    }
    for (auto &ac : conns)
    {
        SOCKET s = ac->sock.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET)
        {
            shutdown(s, SD_BOTH);
            closesocket(s);
        }
        if (ac->th.joinable())
            ac->th.join();
    }
    bound_port_.store(0);
}

} // namespace hub
