// Session & debug-session manager for ahk-mcp.exe.

#include "session.h"
#include "../common/encoding.h"
#include "../common/error_parse.h"
#include "../common/ipc.h"
#include "../common/pe_info.h"

#include <tlhelp32.h>
#include <cstdio>

namespace hub {

namespace {

// True for AutoHotkey builds whose __Main module thread pauses once on a
// pseudo-line before the first statement (v2.1-alpha.41 and every later v2.1+).
bool V21HasModuleEntryStop(const std::string &ahk_version)
{
    std::string v = ahk_version;
    while (!v.empty() && (v.back() == ' ' || v.back() == '\r' || v.back() == '\n'))
        v.pop_back();
    const std::string alpha = "2.1-alpha.";
    if (v.rfind(alpha, 0) == 0)
    {
        int n = 0;
        size_t i = alpha.size();
        bool any = false;
        for (; i < v.size() && v[i] >= '0' && v[i] <= '9'; ++i)
        {
            n = n * 10 + (v[i] - '0');
            any = true;
        }
        return any && n >= 41;
    }
    if (v.rfind("2.1-", 0) == 0 || v.rfind("2.1.", 0) == 0)
        return true;  // beta / rc / stable 2.1 follow alpha.41 semantics
    int major = 0, minor = 0;
    if (sscanf_s(v.c_str(), "%d.%d", &major, &minor) == 2)
        return major > 2 || (major == 2 && minor > 1);
    return false;
}

std::wstring TempFilePath(const wchar_t *prefix, LONG seq, const wchar_t *ext)
{
    wchar_t dir[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, dir))
        wcscpy_s(dir, L".");
    std::wstring base(dir);
    if (!base.empty() && base.back() != L'\\')
        base += L'\\';
    wchar_t name[96];
    swprintf_s(name, L"%s-%lu-%ld%s", prefix, (unsigned long)GetCurrentProcessId(), (long)seq, ext);
    return base + name;
}

bool WriteBytesFile(const std::wstring &path, const std::string &bytes)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    BOOL ok = bytes.empty() || WriteFile(h, bytes.data(), (DWORD)bytes.size(), &written, nullptr);
    CloseHandle(h);
    return ok && written == bytes.size();
}

void DrainPipe(HANDLE h, std::string &sink)
{
    char buf[16384];
    for (;;)
    {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr) || avail == 0)
            break;
        DWORD want = avail > sizeof(buf) ? (DWORD)sizeof(buf) : avail;
        DWORD read = 0;
        if (!ReadFile(h, buf, want, &read, nullptr) || read == 0)
            break;
        sink.append(buf, (size_t)read);
    }
}

std::string ReadAllPipeBlocking(HANDLE h)
{
    std::string out;
    char buf[4096];
    for (;;)
    {
        DWORD read = 0;
        if (!ReadFile(h, buf, sizeof(buf), &read, nullptr) || read == 0)
            break;
        out.append(buf, (size_t)read);
    }
    return out;
}

bool ReadBytesFileMax(const std::wstring &path, size_t max_bytes, std::string &out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || (uint64_t)sz.QuadPart > max_bytes)
    {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    size_t total = 0;
    while (total < out.size())
    {
        DWORD want = (DWORD)std::min<size_t>(out.size() - total, 1024 * 1024);
        DWORD rd = 0;
        if (!ReadFile(h, &out[total], want, &rd, nullptr) || rd == 0)
            break;
        total += rd;
    }
    out.resize(total);
    CloseHandle(h);
    return true;
}

std::string AppendChunkUtf8Safe(std::string &pending, const char *data, size_t len,
                                 std::string &out_buf, std::mutex &mu, bool eof = false)
{
    if (len > 0)
        pending.append(data, len);
    if (pending.empty())
        return std::string();
    size_t cut = pending.size();
    if (!eof && cut > 0)
    {
        size_t back = 0;
        while (back < 3 && back < cut &&
               (((unsigned char)pending[cut - 1 - back] & 0xC0) == 0x80))
        {
            ++back;
        }
        size_t lead_pos = cut - 1 - back;
        unsigned char lead = (unsigned char)pending[lead_pos];
        size_t need = 0;
        if ((lead & 0xE0) == 0xC0) need = 2;
        else if ((lead & 0xF0) == 0xE0) need = 3;
        else if ((lead & 0xF8) == 0xF0) need = 4;
        if (need > 0 && (cut - lead_pos) < need)
            cut = lead_pos;
    }
    if (cut == 0)
        return std::string();
    std::string ready = pending.substr(0, cut);
    pending.erase(0, cut);
    std::string utf8 = enc::OutputToUtf8(ready);
    {
        std::lock_guard<std::mutex> lock(mu);
        out_buf += utf8;
    }
    return utf8;
}

void SafeCloseHandle(HANDLE &h)
{
    if (h != nullptr && h != INVALID_HANDLE_VALUE)
    {
        CloseHandle(h);
        h = nullptr;
    }
}

void SafeJoin(std::thread &t)
{
    if (t.joinable() && t.get_id() != std::this_thread::get_id())
        t.join();
}

void WireDbgpCallbacks(const std::shared_ptr<DebugSession> &sess, bool stream_only_when_attached, bool enable_stream_cb)
{
    std::weak_ptr<DebugSession> weak_sess = sess;
    DbgpServer::StreamCallback scb;
    if (enable_stream_cb)
    {
        scb = [weak_sess, stream_only_when_attached](const std::string &stype, const std::string &text) {
            auto s = weak_sess.lock();
            if (!s) return;
            {
                std::lock_guard<std::mutex> lock(s->mu);
                if (stream_only_when_attached && !s->attached)
                    return;
                if (stype == "stderr")
                    s->stderr_buf += text;
                else
                    s->stdout_buf += text;
            }
            if (!text.empty())
            {
                json::Value d = json::Value::Object();
                d.Set("category", json::Value::String(stype == "stderr" ? "stderr" : "stdout"));
                d.Set("text", json::Value::String(text));
                s->Emit("output", std::move(d));
            }
        };
    }
    sess->dbgp->SetCallbacks(
        std::move(scb),
        [weak_sess](const std::string &st, const std::string &rsn) {
            auto s = weak_sess.lock();
            if (!s) return;
            std::string emit_type;
            std::string emit_reason;
            {
                std::lock_guard<std::mutex> lock(s->mu);
                if (s->state == "exited" || s->state == "crashed" || s->state == "detached")
                    return;
                if (st == "break")
                {
                    s->state = "paused";
                    emit_type = "stopped";
                }
                else if (st == "running")
                {
                    s->state = "running";
                    emit_type = "continued";
                }
                else if (st == "stopping" || st == "stopped")
                {
                    s->state = "exited";
                }
                if (!rsn.empty())
                    s->stop_reason = rsn;
                emit_reason = s->stop_reason;
            }
            if (!emit_type.empty())
            {
                json::Value d = json::Value::Object();
                if (!emit_reason.empty())
                    d.Set("reason", json::Value::String(emit_reason));
                s->Emit(emit_type, std::move(d));
            }
        });
}

void StartPipeReader(const std::shared_ptr<DebugSession> &sess)
{
    if (sess->pipe_srv == INVALID_HANDLE_VALUE || !ipc::AcceptPipeClient(sess->pipe_srv, 5000))
    {
        sess->pipe_reader_done_.store(true);
        return;
    }
    std::weak_ptr<DebugSession> weak_sess = sess;
    sess->pipe_reader = std::thread([weak_sess]() {
        auto s = weak_sess.lock();
        if (!s) return;
        for (;;)
        {
            std::string frame;
            if (!ipc::ReadPipeFrame(s->pipe_srv, frame, s->pipe_cancel))
                break;
            json::Value msg;
            if (!json::Parse(frame, msg) || !msg.IsObject())
                continue;
            std::string type = msg.find("type") ? msg.find("type")->AsString() : std::string();
            if (type == "hello")
            {
                std::lock_guard<std::mutex> lock(s->mu);
                if (const json::Value *caps = msg.find("capabilities"))
                    s->capabilities = *caps;
                s->rpc_cv.notify_all();
            }
            else if (type == "reply")
            {
                const json::Value *idv = msg.find("id");
                if (idv && idv->IsNumber())
                {
                    std::lock_guard<std::mutex> lock(s->mu);
                    s->rpc_replies[idv->AsInt64()] = std::move(msg);
                    s->rpc_cv.notify_all();
                }
            }
            else if (type == "event")
            {
                std::string ev = msg.find("event") ? msg.find("event")->AsString() : std::string();
                if (ev == "dialog")
                {
                    if (const json::Value *dlg = msg.find("dialog"))
                    {
                        json::Value dlg_copy = *dlg;
                        {
                            std::lock_guard<std::mutex> lock(s->mu);
                            s->dialogs.push_back(*dlg);
                        }
                        json::Value d = json::Value::Object();
                        d.Set("dialog", std::move(dlg_copy));
                        s->Emit("dialog", std::move(d));
                    }
                }
                else if (ev == "crash")
                {
                    json::Value rep_copy = msg;
                    {
                        std::lock_guard<std::mutex> lock(s->mu);
                        s->crash_report = msg;
                        s->state = "crashed";
                        s->died = true;
                        s->rpc_cv.notify_all();
                    }
                    s->Emit("crash", std::move(rep_copy));
                }
                else if (ev == "logpoint")
                {
                    s->Emit("logpoint", std::move(msg));
                }
                else if (ev == "watchpoint")
                {
                    bool want_pause = msg.find("pause") && msg.find("pause")->AsBool(false);
                    {
                        std::lock_guard<std::mutex> lock(s->mu);
                        if (want_pause)
                            s->stop_reason = "data breakpoint";
                    }
                    s->Emit("watchpoint", std::move(msg));
                    if (want_pause && s->dbgp && s->dbgp->IsConnected())
                        s->dbgp->Pause(2000);
                }
                else if (ev == "final_trace")
                {
                    std::lock_guard<std::mutex> lock(s->mu);
                    if (const json::Value *tr = msg.find("trace"))
                        s->final_trace = *tr;
                    if (const json::Value *pr = msg.find("profile"))
                        s->final_profile = *pr;
                    s->rpc_cv.notify_all();
                }
                else if (ev == "final_key_history")
                {
                    std::lock_guard<std::mutex> lock(s->mu);
                    if (const json::Value *kh = msg.find("keyHistory"))
                        s->final_key_history = *kh;
                    s->rpc_cv.notify_all();
                }
            }
        }
        s->pipe_reader_done_.store(true);
        s->rpc_cv.notify_all();
    });
}

void StartOutputThreads(const std::shared_ptr<DebugSession> &sess)
{
    std::weak_ptr<DebugSession> weak_sess = sess;
    sess->out_thread = std::thread([weak_sess]() {
        auto s = weak_sess.lock();
        if (!s) return;
        std::string pending;
        char buf[4096];
        for (;;)
        {
            DWORD got = 0;
            if (!ReadFile(s->out_read, buf, sizeof(buf), &got, nullptr) || got == 0)
                break;
            std::string utf8 = AppendChunkUtf8Safe(pending, buf, (size_t)got, s->stdout_buf, s->mu, false);
            if (!utf8.empty())
            {
                json::Value d = json::Value::Object();
                d.Set("category", json::Value::String("stdout"));
                d.Set("text", json::Value::String(std::move(utf8)));
                s->Emit("output", std::move(d));
            }
        }
        std::string tail = AppendChunkUtf8Safe(pending, nullptr, 0, s->stdout_buf, s->mu, true);
        if (!tail.empty())
        {
            json::Value d = json::Value::Object();
            d.Set("category", json::Value::String("stdout"));
            d.Set("text", json::Value::String(std::move(tail)));
            s->Emit("output", std::move(d));
        }
    });
    sess->err_thread = std::thread([weak_sess]() {
        auto s = weak_sess.lock();
        if (!s) return;
        std::string pending;
        char buf[4096];
        for (;;)
        {
            DWORD got = 0;
            if (!ReadFile(s->err_read, buf, sizeof(buf), &got, nullptr) || got == 0)
                break;
            std::string utf8 = AppendChunkUtf8Safe(pending, buf, (size_t)got, s->stderr_buf, s->mu, false);
            if (!utf8.empty())
            {
                json::Value d = json::Value::Object();
                d.Set("category", json::Value::String("stderr"));
                d.Set("text", json::Value::String(std::move(utf8)));
                s->Emit("output", std::move(d));
            }
        }
        std::string tail = AppendChunkUtf8Safe(pending, nullptr, 0, s->stderr_buf, s->mu, true);
        if (!tail.empty())
        {
            json::Value d = json::Value::Object();
            d.Set("category", json::Value::String("stderr"));
            d.Set("text", json::Value::String(std::move(tail)));
            s->Emit("output", std::move(d));
        }
    });
}

void StartExitWaitThread(const std::shared_ptr<DebugSession> &sess)
{
    std::weak_ptr<DebugSession> weak_sess = sess;
    sess->wait_thread = std::thread([weak_sess]() {
        auto s = weak_sess.lock();
        if (!s || !s->target_proc) return;
        HANDLE waits[2] = {s->target_proc, s->stop_wait_ev};
        DWORD w = WaitForMultipleObjects(s->stop_wait_ev ? 2 : 1, waits, FALSE, INFINITE);
        if (w != WAIT_OBJECT_0)
            return;
        DWORD code = 0;
        GetExitCodeProcess(s->target_proc, &code);
        bool died_flag = false;
        std::string fcode;
        {
            std::lock_guard<std::mutex> lock(s->mu);
            s->exit_code = code;
            s->died = errparse::DiedOfAFault(code);
            died_flag = s->died;
            if (s->died)
            {
                s->fault_code = errparse::CodeOf(code);
                fcode = s->fault_code;
            }
            if (s->state != "crashed" && s->state != "detached")
                s->state = s->died ? "crashed" : "exited";
            s->rpc_cv.notify_all();
        }
        if (!s->terminated_emitted_.exchange(true))
        {
            json::Value d = json::Value::Object();
            d.Set("exitCode", json::Value::Int((int64_t)(int)code));
            d.Set("died", json::Value::Bool(died_flag));
            if (!fcode.empty())
                d.Set("faultCode", json::Value::String(fcode));
            s->Emit("exited", std::move(d));
        }
    });
}

} // namespace

DebugSession::~DebugSession()
{
    Close(!attached);
}

bool DebugSession::PayloadRpc(const json::Value &cmd, json::Value &out_reply, DWORD timeout_ms)
{
    int64_t rid = 0;
    json::Value req = cmd;
    {
        std::lock_guard<std::mutex> lock(mu);
        if (pipe_srv == INVALID_HANDLE_VALUE)
            return false;
        rid = next_rpc_id++;
        req.Set("id", json::Value::Int(rid));
    }

    {
        std::lock_guard<std::mutex> wlock(pipe_write_mu);
        HANDLE ps = INVALID_HANDLE_VALUE;
        {
            std::lock_guard<std::mutex> lock(mu);
            ps = pipe_srv;
        }
        if (ps == INVALID_HANDLE_VALUE || !ipc::WritePipeFrame(ps, json::Dump(req), 5000, pipe_cancel))
            return false;
    }

    std::unique_lock<std::mutex> lock(mu);
    bool got = rpc_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
        return rpc_replies.find(rid) != rpc_replies.end() || state == "exited" || state == "crashed" || state == "detached";
    });
    if (!got)
        return false;
    auto it = rpc_replies.find(rid);
    if (it == rpc_replies.end())
        return false;
    out_reply = std::move(it->second);
    rpc_replies.erase(it);
    return true;
}

void DebugSession::Close(bool kill_target)
{
    if (closing_.exchange(true))
        return;

    bool already_exited = false;
    {
        std::lock_guard<std::mutex> lock(mu);
        already_exited = (state == "exited" || state == "crashed");
    }
    if (already_exited && target_proc)
    {
        if (WaitForSingleObject(target_proc, 300) == WAIT_OBJECT_0)
            kill_target = false;
    }
    if (kill_target)
    {
        if (job.handle())
            job.TerminateAll(1);
        else if (target_proc)
            TerminateProcess(target_proc, 1);
        if (target_proc)
            WaitForSingleObject(target_proc, 2000);
    }
    if (dbgp)
        dbgp->Close();
    if (stop_wait_ev)
        SetEvent(stop_wait_ev);

    // On graceful close / already-exited targets, let pipe_reader drain EOF (up to 2s) before canceling.
    if ((!kill_target || already_exited) && pipe_reader.joinable())
    {
        std::unique_lock<std::mutex> lock(mu);
        rpc_cv.wait_for(lock, std::chrono::milliseconds(2000), [&] {
            return pipe_reader_done_.load();
        });
    }
    if (pipe_cancel)
        SetEvent(pipe_cancel);

    if (out_read && out_read != INVALID_HANDLE_VALUE && !(already_exited && !kill_target))
        CancelIoEx(out_read, nullptr);
    SafeJoin(out_thread);
    if (err_thread.joinable() && err_thread.get_id() != std::this_thread::get_id())
    {
        if (!(already_exited && !kill_target) && err_read && err_read != INVALID_HANDLE_VALUE)
            CancelIoEx(err_read, nullptr);
        err_thread.join();
    }
    SafeJoin(pipe_reader);
    SafeJoin(wait_thread);

    SafeCloseHandle(out_read);
    SafeCloseHandle(err_read);

    {
        std::lock_guard<std::mutex> wlock(pipe_write_mu);
        if (pipe_srv != INVALID_HANDLE_VALUE)
        {
            CloseHandle(pipe_srv);
            pipe_srv = INVALID_HANDLE_VALUE;
        }
    }
    SafeCloseHandle(pipe_cancel);
    SafeCloseHandle(stop_wait_ev);
    SafeCloseHandle(target_proc);
    job.Close();
    desk.Close();
    if (temp_script && !script_path.empty())
    {
        DeleteFileW(script_path.c_str());
        temp_script = false;
    }
}

void DebugSession::Emit(const std::string &type, json::Value data) const
{
    if (on_event)
        on_event(type, std::move(data));
}

void DebugSession::RecordTimelineSnapshot(json::Value snap)
{
    std::lock_guard<std::mutex> lock(mu);
    if (timeline_snapshots.size() >= 128)
        timeline_snapshots.erase(timeline_snapshots.begin());
    timeline_snapshots.push_back(std::move(snap));
}

json::Value DebugSession::SnapshotSummary() const
{
    std::lock_guard<std::mutex> lock(mu);
    json::Value s = json::Value::Object();
    s.Set("sessionId", json::Value::String(id));
    s.Set("pid", json::Value::Int((int64_t)pid));
    s.Set("interpreter", json::Value::String(oracle.name));
    s.Set("version", json::Value::String(oracle.pe.file_version));
    s.Set("bits", json::Value::Int(oracle.pe.bits));
    s.Set("state", json::Value::String(state));
    s.Set("headless", json::Value::Bool(headless));
    s.Set("suppressDialogs", json::Value::Bool(suppress_dialogs));
    s.Set("renderGui", json::Value::Bool(render_gui));
    s.Set("blockHooks", json::Value::Bool(block_hooks));
    if (!stop_reason.empty())
        s.Set("reason", json::Value::String(stop_reason));
    s.Set("script", json::Value::String(enc::WideToUtf8(script_path)));
    if (state == "exited" || state == "crashed")
    {
        s.Set("exitCode", json::Value::Int((int64_t)(int)exit_code));
        s.Set("died", json::Value::Bool(died));
        if (died)
            s.Set("faultCode", json::Value::String(fault_code));
    }
    if (!capabilities.IsNull())
        s.Set("capabilities", capabilities);
    if (!crash_report.IsNull())
        s.Set("crashReport", crash_report);
    return s;
}

SessionManager::SessionManager(std::wstring hub_dir, std::wstring profiles_dir)
    : hub_dir_(std::move(hub_dir)), profiles_dir_(std::move(profiles_dir))
{
}

SessionManager::~SessionManager()
{
    std::vector<std::shared_ptr<DebugSession>> all;
    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        for (auto &kv : sessions_)
            all.push_back(kv.second);
        sessions_.clear();
    }
    for (auto &s : all)
        s->Close(!s->attached);
}

uint64_t SessionManager::AddEventListener(EventListener fn)
{
    std::lock_guard<std::mutex> lock(events_mu_);
    uint64_t id = next_listener_id_++;
    listeners_[id] = std::move(fn);
    return id;
}

void SessionManager::RemoveEventListener(uint64_t id)
{
    std::lock_guard<std::mutex> lock(events_mu_);
    listeners_.erase(id);
}

void SessionManager::EmitEvent(const std::string &session_id, const std::string &type, json::Value data)
{
    SessionEvent ev;
    std::vector<EventListener> cbs;
    {
        std::lock_guard<std::mutex> lock(events_mu_);
        ev.seq = next_event_seq_++;
        ev.ts_ms = GetTickCount64();
        ev.session_id = session_id;
        ev.type = type;
        ev.data = std::move(data);
        if (recent_events_.size() >= 512)
            recent_events_.pop_front();
        recent_events_.push_back(ev);
        cbs.reserve(listeners_.size());
        for (const auto &kv : listeners_)
            cbs.push_back(kv.second);
    }
    for (const auto &fn : cbs)
    {
        if (fn)
            fn(ev);
    }
}

std::vector<SessionEvent> SessionManager::RecentEvents(uint64_t since_seq, size_t max_count) const
{
    std::lock_guard<std::mutex> lock(events_mu_);
    std::vector<SessionEvent> out;
    for (const auto &ev : recent_events_)
    {
        if (ev.seq > since_seq)
        {
            out.push_back(ev);
            if (out.size() >= max_count)
                break;
        }
    }
    return out;
}

std::vector<AhkProcessInfo> SessionManager::ListAhkProcesses()
{
    std::map<DWORD, std::string> win_titles;
    struct EnumCtx {
        std::map<DWORD, std::string> *titles;
    } ectx{&win_titles};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto *ctx = (EnumCtx *)lp;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0)
                return TRUE;
            wchar_t wtitle[256]{};
            int n = GetWindowTextW(hwnd, wtitle, (int)_countof(wtitle));
            if (n <= 0)
                return TRUE;
            std::string title = enc::WideToUtf8(std::wstring(wtitle, (size_t)n));
            if (title.empty())
                return TRUE;
            auto it = ctx->titles->find(pid);
            if (it == ctx->titles->end() || IsWindowVisible(hwnd))
                (*ctx->titles)[pid] = title;
            return TRUE;
        },
        (LPARAM)&ectx);

    std::vector<AhkProcessInfo> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return out;

    PROCESSENTRY32W pe32{};
    pe32.dwSize = sizeof(pe32);
    if (Process32FirstW(snap, &pe32))
    {
        do
        {
            std::string name = enc::WideToUtf8(pe32.szExeFile);
            std::string low = enc::ToLowerAscii(name);
            bool looks_ahk = (low.rfind("autohotkey", 0) == 0 || low.rfind("ahk", 0) == 0);
            if (!looks_ahk || low.rfind("ahk-mcp", 0) == 0)
                continue;

            AhkProcessInfo info;
            info.pid = pe32.th32ProcessID;
            info.name = name;
            auto wit = win_titles.find(info.pid);
            if (wit != win_titles.end())
                info.window_title = wit->second;

            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, info.pid);
            if (hp)
            {
                info.bits = pe::ProcessBitness(hp);
                wchar_t path_buf[MAX_PATH * 4]{};
                DWORD plen = (DWORD)_countof(path_buf);
                if (QueryFullProcessImageNameW(hp, 0, path_buf, &plen))
                    info.exe_path = enc::WideToUtf8(std::wstring(path_buf, (size_t)plen));
                CloseHandle(hp);
            }
            if (info.bits == 0)
                info.bits = 64;
            out.push_back(std::move(info));
        } while (Process32NextW(snap, &pe32));
    }
    CloseHandle(snap);
    return out;
}

// Keysharp syntax/compile check runs `Keysharp.exe --validate` out-of-process:
// it parses and Roslyn-compiles the script without running it, so no dialog can
// appear. Error lines look like: file line:col: message (exit code 1).
static OneShotResult RunKeysharpCheckOneShot(const Oracle &oracle, const OneShotRequest &req,
                                             const SecurityPolicy &security, LONG seq)
{
    OneShotResult res;
    bool temp_script = false;
    std::wstring script_path;
    if (!req.file.empty())
    {
        script_path = enc::Utf8ToWide(req.file);
    }
    else
    {
        temp_script = true;
        script_path = TempFilePath(L"ahk-mcp-ks", seq, L".ahk");
        if (!WriteBytesFile(script_path, req.source))
        {
            res.error_message = "could not write temporary Keysharp script";
            return res;
        }
    }

    isolation::ScopedDesktop desk;
    if (!desk.Create(L"ahk-mcp-os"))
    {
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create isolated desktop";
        return res;
    }
    isolation::ScopedJob job;
    if (!job.Create(security.job))
    {
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create Job Object";
        return res;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE out_read = nullptr, out_write = nullptr, err_read = nullptr, err_write = nullptr;
    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, 0, nullptr);
    if (!CreatePipe(&out_read, &out_write, &sa, 0) || !CreatePipe(&err_read, &err_write, &sa, 0))
    {
        if (out_read) CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        if (err_read) CloseHandle(err_read);
        if (err_write) CloseHandle(err_write);
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create stdio pipes";
        return res;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = L"\"" + oracle.path + L"\" --validate \"" + script_path + L"\"";
    std::vector<HANDLE> extra = {out_write, err_write};
    std::wstring env = isolation::BuildSanitizedEnvBlock(security.sanitize_env);
    PROCESS_INFORMATION pi{};
    bool spawned = isolation::SpawnProcessWithHandles(
        oracle.path, cmd, L"", desk.name(), CREATE_NO_WINDOW,
        nul_in, out_write, err_write, extra, &env, false, pi);
    if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    CloseHandle(out_write);
    CloseHandle(err_write);
    if (!spawned)
    {
        CloseHandle(out_read);
        CloseHandle(err_read);
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not start Keysharp --validate";
        return res;
    }
    job.Assign(pi.hProcess);

    std::string out = ReadAllPipeBlocking(out_read);
    std::string err;
    DrainPipe(err_read, err);
    CloseHandle(out_read);
    CloseHandle(err_read);
    DWORD timeout = req.timeout_ms ? req.timeout_ms : 60000;
    DWORD wr = WaitForSingleObject(pi.hProcess, timeout);
    if (wr == WAIT_TIMEOUT)
    {
        res.hung = true;
        job.TerminateAll(2);
        WaitForSingleObject(pi.hProcess, 2000);
    }
    DWORD ec = 0;
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (temp_script) DeleteFileW(script_path.c_str());

    res.started = true;
    res.exit_code = ec;
    res.raw_stderr = err;
    res.output = out + err;

    // Parse "file line:col: message" diagnostic lines.
    std::string combined = out + err;
    size_t pos = 0;
    while (pos < combined.size())
    {
        size_t eol = combined.find('\n', pos);
        std::string line = combined.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? combined.size() : eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        // Expect: <file> <line>:<col>: <message>. The file may contain spaces, so
        // try each space until the token after it parses as line:col:.
        int ln = 0, col = 0;
        size_t tok = std::string::npos;
        size_t search = 0;
        while ((search = line.find(' ', search)) != std::string::npos)
        {
            size_t next = search + 1;
            std::wstring wtok = enc::Utf8ToWide(line.substr(next));
            if (swscanf_s(wtok.c_str(), L"%d:%d:", &ln, &col) == 2 && ln > 0)
            {
                tok = next;
                break;
            }
            search = next;
        }
        if (tok == std::string::npos)
            continue;
        size_t colon2 = line.find(':', tok);
        if (colon2 == std::string::npos)
            continue;
        size_t colon3 = line.find(':', colon2 + 1);
        if (colon3 == std::string::npos)
            continue;
        std::string msg = line.substr(colon3 + 1);
        while (!msg.empty() && msg.front() == ' ')
            msg.erase(msg.begin());
        if (msg.empty())
            continue;
        res.errors.push_back(msg);
        if (res.error_line == 0)
        {
            res.error_line = ln;
            res.error_column = col;
        }
    }
    if (res.hung)
    {
        res.ok = false;
        res.error_message = "Keysharp --validate did not finish in time";
    }
    else
    {
        res.ok = (ec == 0) && res.errors.empty();
        if (!res.ok && res.error_message.empty())
            res.error_message = res.errors.empty() ? res.output : res.errors.front();
    }
    return res;
}

// AutoIt syntax check runs Au3Check.exe out-of-process (the interpreter has no
// in-process /validate mode). Output lines look like: file(line,col) : ERROR: msg
static OneShotResult RunAutoItCheckOneShot(const Oracle &oracle, const OneShotRequest &req,
                                           const SecurityPolicy &security, LONG seq)
{
    OneShotResult res;
    std::wstring exe = oracle.path;
    size_t slash = exe.find_last_of(L"\\/");
    std::wstring dir = (slash != std::wstring::npos) ? exe.substr(0, slash) : L".";
    std::wstring au3check = dir + L"\\Au3Check.exe";
    if (GetFileAttributesW(au3check.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        res.error_message = "Au3Check.exe not found next to the AutoIt interpreter";
        return res;
    }

    bool temp_script = false;
    std::wstring script_path;
    if (!req.file.empty())
    {
        script_path = enc::Utf8ToWide(req.file);
    }
    else
    {
        temp_script = true;
        script_path = TempFilePath(L"ahk-mcp-au3", seq, L".au3");
        if (!WriteBytesFile(script_path, req.source))
        {
            res.error_message = "could not write temporary AutoIt script";
            return res;
        }
    }

    isolation::ScopedDesktop desk;
    if (!desk.Create(L"ahk-mcp-os"))
    {
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create isolated desktop";
        return res;
    }
    isolation::ScopedJob job;
    if (!job.Create(security.job))
    {
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create Job Object";
        return res;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE out_read = nullptr, out_write = nullptr, err_read = nullptr, err_write = nullptr;
    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, 0, nullptr);
    if (!CreatePipe(&out_read, &out_write, &sa, 0) || !CreatePipe(&err_read, &err_write, &sa, 0))
    {
        if (out_read) CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        if (err_read) CloseHandle(err_read);
        if (err_write) CloseHandle(err_write);
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create stdio pipes";
        return res;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = L"\"" + au3check + L"\" \"" + script_path + L"\"";
    std::vector<HANDLE> extra = {out_write, err_write};
    std::wstring env = isolation::BuildSanitizedEnvBlock(security.sanitize_env);
    PROCESS_INFORMATION pi{};
    bool spawned = isolation::SpawnProcessWithHandles(
        au3check, cmd, L"", desk.name(), CREATE_NO_WINDOW,
        nul_in, out_write, err_write, extra, &env, false, pi);
    if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    CloseHandle(out_write);
    CloseHandle(err_write);
    if (!spawned)
    {
        CloseHandle(out_read);
        CloseHandle(err_read);
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not start Au3Check";
        return res;
    }
    job.Assign(pi.hProcess);

    std::string out = ReadAllPipeBlocking(out_read);
    std::string err;
    DrainPipe(err_read, err);
    CloseHandle(out_read);
    CloseHandle(err_read);
    WaitForSingleObject(pi.hProcess, req.timeout_ms);
    DWORD ec = 0;
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (temp_script) DeleteFileW(script_path.c_str());

    res.started = true;
    res.exit_code = ec;
    res.raw_stderr = err;
    res.output = out + err;

    // Parse "file(line,col) : ERROR: msg" / ": WARNING: msg" lines.
    std::string combined = out + err;
    size_t pos = 0;
    while (pos < combined.size())
    {
        size_t eol = combined.find('\n', pos);
        std::string line = combined.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? combined.size() : eol + 1;
        size_t ep = line.find(": error:");
        size_t wp = line.find(": warning:");
        if (ep == std::string::npos) ep = line.find(": ERROR:");
        if (wp == std::string::npos) wp = line.find(": WARNING:");
        bool is_err = ep != std::string::npos;
        bool is_warn = wp != std::string::npos;
        if (!is_err && !is_warn)
            continue;
        size_t mark = is_err ? ep : wp;
        std::string msg = line.substr(mark + (is_err ? 8 : 10));
        while (!msg.empty() && (msg.front() == ' ' || msg.front() == '\r'))
            msg.erase(msg.begin());
        while (!msg.empty() && (msg.back() == ' ' || msg.back() == '\r' || msg.back() == '\n'))
            msg.pop_back();
        int ln = 0, col = 0;
        size_t lp = line.rfind('(', mark);
        size_t rp = line.rfind(')', mark);
        if (lp != std::string::npos && rp != std::string::npos && rp > lp)
        {
            std::string nums = line.substr(lp + 1, rp - lp - 1);
            size_t comma = nums.find(',');
            ln = atoi(nums.substr(0, comma).c_str());
            if (comma != std::string::npos)
                col = atoi(nums.substr(comma + 1).c_str());
        }
        if (is_err)
        {
            res.errors.push_back(msg);
            if (res.error_line == 0)
            {
                res.error_line = ln;
                res.error_column = col;
            }
        }
        else
            res.warnings.push_back(msg);
    }
    res.ok = (ec == 0) && res.errors.empty();
    if (!res.ok && res.error_message.empty() && !res.errors.empty())
        res.error_message = res.errors.front();
    return res;
}

OneShotResult SessionManager::RunOneShot(const Oracle &oracle, const OneShotRequest &req)
{
    OneShotResult res;
    if (!oracle.available || oracle.path.empty())
    {
        res.error_message = "oracle binary is not available";
        return res;
    }

    LONG seq = InterlockedIncrement(&seq_);

    if (oracle.IsKeysharp() && req.is_check)
        return RunKeysharpCheckOneShot(oracle, req, security_, seq);
    if (oracle.IsAutoIt() && req.is_check)
        return RunAutoItCheckOneShot(oracle, req, security_, seq);

    bool temp_script = false;
    std::wstring script_path;
    std::string source_utf8 = req.source;

    if (!req.file.empty())
    {
        script_path = enc::Utf8ToWide(req.file);
    }
    else
    {
        temp_script = true;
        script_path = TempFilePath(L"ahk-mcp-src", seq, oracle.IsAutoIt() ? L".au3" : L".ahk");
        std::string bytes = oracle.IsV1() ? enc::EnsureUtf8Bom(source_utf8) : source_utf8;
        if (!WriteBytesFile(script_path, bytes))
        {
            res.error_message = "could not write temporary script file";
            return res;
        }
    }

    isolation::ScopedDesktop desk;
    if (!desk.Create(L"ahk-mcp-os"))
    {
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create isolated desktop";
        return res;
    }

    isolation::ScopedJob job;
    if (!job.Create(security_.job))
    {
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create Job Object";
        return res;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE out_read = nullptr, out_write = nullptr;
    HANDLE err_read = nullptr, err_write = nullptr;
    HANDLE launch_read = nullptr, launch_write = nullptr;
    HANDLE in_read = nullptr, in_write = nullptr;
    HANDLE nul_in = nullptr;

    if (!CreatePipe(&out_read, &out_write, &sa, 0) ||
        !CreatePipe(&err_read, &err_write, &sa, 0) ||
        !CreatePipe(&launch_read, &launch_write, &sa, 0))
    {
        if (out_read) CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        if (err_read) CloseHandle(err_read);
        if (err_write) CloseHandle(err_write);
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not create stdio pipes";
        return res;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(launch_read, HANDLE_FLAG_INHERIT, 0);

    std::thread stdin_writer;
    if (!req.stdin_data.empty())
    {
        if (CreatePipe(&in_read, &in_write, &sa, 0))
            SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
    }
    else
    {
        nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, 0, nullptr);
        in_read = nul_in;
    }

    wchar_t pipe_buf[128];
    swprintf_s(pipe_buf, L"\\\\.\\pipe\\ahk-mcp-%lu-%ld-%lu",
               (unsigned long)GetCurrentProcessId(), (long)seq, (unsigned long)GetTickCount());
    std::wstring pipe_name(pipe_buf);
    HANDLE pipe_srv = ipc::CreateNamedPipeServer(pipe_name);

    bool use_dbgp_check = req.is_check && (oracle.IsV1() || oracle.dialect == Dialect::HV2);
    bool use_dbgp_trace = !req.is_check && req.trace && !oracle.IsKeysharp() && !oracle.IsAutoIt();
    std::unique_ptr<DbgpServer> aux_dbgp;
    uint16_t aux_port = 0;
    if (use_dbgp_check || use_dbgp_trace)
    {
        aux_dbgp = std::make_unique<DbgpServer>();
        if (!aux_dbgp->Listen(aux_port))
        {
            aux_dbgp.reset();
            use_dbgp_check = false;
            use_dbgp_trace = false;
        }
    }

    std::wstring cmd = L"\"" + oracle.path + L"\"";
    if (req.is_check)
    {
        if (use_dbgp_check)
            cmd += L" /Debug=127.0.0.1:" + std::to_wstring((unsigned)aux_port) + L" /force /ErrorStdOut \"" + script_path + L"\"";
        else if (oracle.IsV1())
            cmd += L" /iLib \"NUL\" /ErrorStdOut \"" + script_path + L"\"";
        else
            cmd += L" /validate /ErrorStdOut \"" + script_path + L"\"";
    }
    else
    {
        if (use_dbgp_trace)
            cmd += L" /Debug=127.0.0.1:" + std::to_wstring((unsigned)aux_port);
        else if (oracle.IsKeysharp() && req.trace)
            cmd += L" /Debug=127.0.0.1:1"; // instrument for the line trace; closed port -> runs free
        cmd += L" /ErrorStdOut \"" + script_path + L"\"";
        for (const std::string &a : req.args)
        {
            cmd += L" ";
            cmd += enc::QuoteWin32Arg(enc::Utf8ToWide(a));
        }
    }

    json::Value spec = json::Value::Object();
    spec.Set("mode", json::Value::String("launch"));
    spec.Set("target", json::Value::String(enc::WideToUtf8(oracle.path)));
    spec.Set("cmdLine", json::Value::String(enc::WideToUtf8(cmd)));
    spec.Set("cwd", json::Value::String(req.cwd));
    spec.Set("desktop", json::Value::String(enc::WideToUtf8(desk.name())));
    spec.Set("suppressAllDialogs", json::Value::Bool(true));
    spec.Set("renderGui", json::Value::Bool(req.render_gui));
    spec.Set("blockHooks", json::Value::Bool(req.block_hooks));
    spec.Set("validateOnly", json::Value::Bool(req.is_check));
    spec.Set("traceEnabled", json::Value::Bool(req.trace));
    spec.Set("traceCapacity", json::Value::Int((int64_t)req.trace_capacity));
    spec.Set("debugPort", json::Value::Int((int64_t)aux_port));
    spec.Set("installHooks", json::Value::Bool(true));
    spec.Set("fastTraceBypass", json::Value::Bool(use_dbgp_trace));
    spec.Set("win32CategoriesMask", json::Value::Int((int64_t)req.win32_categories_mask));
    spec.Set("pipeName", json::Value::String(enc::WideToUtf8(pipe_name)));
    spec.Set("profilesDir", json::Value::String(enc::WideToUtf8(profiles_dir_)));
    spec.Set("scriptPath", json::Value::String(enc::WideToUtf8(script_path)));
    spec.Set("stdInHandle", json::Value::Int((int64_t)(uintptr_t)in_read));
    spec.Set("stdOutHandle", json::Value::Int((int64_t)(uintptr_t)out_write));
    spec.Set("stdErrHandle", json::Value::Int((int64_t)(uintptr_t)err_write));
    if (req.env.IsObject())
        spec.Set("env", req.env);

    std::wstring spec_path = TempFilePath(L"ahk-mcp-spec", seq, L".json");
    if (!WriteBytesFile(spec_path, json::Dump(spec)))
    {
        if (pipe_srv != INVALID_HANDLE_VALUE) CloseHandle(pipe_srv);
        if (in_read) CloseHandle(in_read);
        if (in_write) CloseHandle(in_write);
        CloseHandle(out_read); CloseHandle(out_write);
        CloseHandle(err_read); CloseHandle(err_write);
        CloseHandle(launch_read); CloseHandle(launch_write);
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not write launcher spec";
        return res;
    }

    std::wstring launcher_exe = hub_dir_ + (oracle.pe.bits == 32 ? L"\\ahk-mcp-launch-x86.exe"
                                                                  : L"\\ahk-mcp-launch-x64.exe");
    std::wstring launch_cmd = L"\"" + launcher_exe + L"\" --spec \"" + spec_path + L"\"";

    std::vector<HANDLE> extra_inherit;
    if (in_read && in_read != INVALID_HANDLE_VALUE) extra_inherit.push_back(in_read);
    extra_inherit.push_back(out_write);
    extra_inherit.push_back(err_write);

    HANDLE nul_inj = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &sa, OPEN_EXISTING, 0, nullptr);

    std::wstring inj_env = isolation::BuildSanitizedEnvBlock(security_.sanitize_env);
    PROCESS_INFORMATION pi_inj{};
    bool inj_spawned = isolation::SpawnProcessWithHandles(
        launcher_exe, launch_cmd, L"", L"",
        CREATE_SUSPENDED | CREATE_NO_WINDOW,
        nul_inj, launch_write, launch_write, extra_inherit,
        &inj_env, false, pi_inj);

    if (nul_inj && nul_inj != INVALID_HANDLE_VALUE) CloseHandle(nul_inj);
    CloseHandle(launch_write);
    if (in_read && in_read != INVALID_HANDLE_VALUE) CloseHandle(in_read);
    CloseHandle(out_write);
    CloseHandle(err_write);

    if (!inj_spawned)
    {
        if (in_write) CloseHandle(in_write);
        CloseHandle(launch_read);
        CloseHandle(out_read);
        CloseHandle(err_read);
        if (pipe_srv != INVALID_HANDLE_VALUE) CloseHandle(pipe_srv);
        DeleteFileW(spec_path.c_str());
        if (temp_script) DeleteFileW(script_path.c_str());
        res.error_message = "could not start launcher";
        return res;
    }

    job.Assign(pi_inj.hProcess);
    ResumeThread(pi_inj.hThread);

    if (in_write)
    {
        std::string data = req.stdin_data;
        stdin_writer = std::thread([in_write, data]() {
            size_t total = 0;
            while (total < data.size())
            {
                DWORD chunk = (DWORD)std::min<size_t>(data.size() - total, 1024 * 1024);
                DWORD written = 0;
                if (!WriteFile(in_write, data.data() + total, chunk, &written, nullptr) || written == 0)
                    break;
                total += written;
            }
            CloseHandle(in_write);
        });
    }

    std::string launch_output = ReadAllPipeBlocking(launch_read);
    CloseHandle(launch_read);
    WaitForSingleObject(pi_inj.hProcess, 15000);
    CloseHandle(pi_inj.hProcess);
    CloseHandle(pi_inj.hThread);
    DeleteFileW(spec_path.c_str());

    json::Value launch_res;
    if (!json::Parse(launch_output, launch_res) || !launch_res.find("ok") || !launch_res.find("ok")->AsBool(false))
    {
        job.TerminateAll(1);
        if (stdin_writer.joinable()) stdin_writer.join();
        CloseHandle(out_read);
        CloseHandle(err_read);
        if (pipe_srv != INVALID_HANDLE_VALUE) CloseHandle(pipe_srv);
        if (temp_script) DeleteFileW(script_path.c_str());
        const json::Value *ev = launch_res.find("error");
        res.error_message = ev ? ev->AsString() : ("launcher failed: " + launch_output);
        return res;
    }

    DWORD target_pid = (DWORD)launch_res.find("pid")->AsInt64(0);
    HANDLE target_proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target_pid);

    HANDLE pipe_cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread pipe_reader;
    bool pipe_connected = false;
    if (pipe_srv != INVALID_HANDLE_VALUE && ipc::AcceptPipeClient(pipe_srv, 5000))
    {
        pipe_connected = true;
        pipe_reader = std::thread([&]() {
            for (;;)
            {
                std::string frame;
                if (!ipc::ReadPipeFrame(pipe_srv, frame, pipe_cancel))
                    break;
                json::Value msg;
                if (!json::Parse(frame, msg) || !msg.IsObject())
                    continue;
                const json::Value *tv = msg.find("type");
                std::string type = tv ? tv->AsString() : std::string();
                if (type == "hello")
                {
                    if (const json::Value *caps = msg.find("capabilities"))
                        res.capabilities = *caps;
                }
                else if (type == "event")
                {
                    const json::Value *ev = msg.find("event");
                    if (ev && ev->AsString() == "dialog")
                    {
                        if (const json::Value *dlg = msg.find("dialog"))
                            res.dialogs.push_back(*dlg);
                    }
                    else if (ev && ev->AsString() == "final_trace")
                    {
                        if (const json::Value *tr = msg.find("trace"))
                            res.trace = *tr;
                        if (const json::Value *pr = msg.find("profile"))
                            res.profile = *pr;
                    }
                    else if (ev && ev->AsString() == "final_key_history")
                    {
                        if (const json::Value *kh = msg.find("keyHistory"))
                            res.key_history = *kh;
                    }
                    else if (ev && ev->AsString() == "crash")
                    {
                        res.crash_report = msg;
                    }
                }
            }
        });
    }

    bool dbgp_check_validated = false;
    if (aux_dbgp)
    {
        bool accepted = aux_dbgp->Accept(req.timeout_ms ? req.timeout_ms : 60000, [&]() {
            DrainPipe(out_read, res.output);
            DrainPipe(err_read, res.raw_stderr);
            return target_proc && WaitForSingleObject(target_proc, 0) == WAIT_OBJECT_0;
        });
        if (accepted)
        {
            if (use_dbgp_check)
            {
                dbgp_check_validated = true;
                aux_dbgp->Close();
                job.TerminateAll(0);
            }
            else if (use_dbgp_trace)
            {
                bool paused = false;
                std::string st, rsn, derr;
                aux_dbgp->Continue("run", 0, paused, st, rsn, derr);
            }
        }
    }

    std::string raw_out = std::move(res.output);
    std::string raw_err = std::move(res.raw_stderr);
    res.output.clear();
    res.raw_stderr.clear();
    ULONGLONG start = GetTickCount64();
    DWORD timeout = req.timeout_ms ? req.timeout_ms : 60000;

    if (target_proc)
    {
        for (;;)
        {
            DWORD w = WaitForSingleObject(target_proc, 1);
            DrainPipe(out_read, raw_out);
            DrainPipe(err_read, raw_err);
            if (w == WAIT_OBJECT_0)
                break;
            if (GetTickCount64() - start >= timeout)
            {
                res.hung = true;
                job.TerminateAll(2);
                WaitForSingleObject(target_proc, 2000);
                break;
            }
        }
        GetExitCodeProcess(target_proc, &res.exit_code);
        if (dbgp_check_validated)
            res.exit_code = 0;
        CloseHandle(target_proc);
    }
    if (aux_dbgp)
        aux_dbgp->Close();

    if (stdin_writer.joinable())
        stdin_writer.join();

    for (int i = 0; i < 150; ++i)
    {
        size_t before = raw_out.size() + raw_err.size();
        DrainPipe(out_read, raw_out);
        DrainPipe(err_read, raw_err);
        if (raw_out.size() + raw_err.size() == before)
            break;
        Sleep(2);
    }
    DrainPipe(out_read, raw_out);
    DrainPipe(err_read, raw_err);
    CloseHandle(out_read);
    CloseHandle(err_read);

    if (pipe_connected)
    {
        Sleep(10);
        if (pipe_cancel)
            SetEvent(pipe_cancel);
        if (pipe_reader.joinable())
            pipe_reader.join();
    }
    if (pipe_cancel)
        CloseHandle(pipe_cancel);
    if (pipe_srv != INVALID_HANDLE_VALUE)
        CloseHandle(pipe_srv);

    res.desktop_leaks = isolation::CountVisibleWindowsOnInteractiveDesktop(target_pid);
    job.QueryPeakMemory(res.peak_memory_bytes);

    if (temp_script)
        DeleteFileW(script_path.c_str());

    res.started = true;
    res.output = enc::OutputToUtf8(raw_out);
    res.raw_stderr = enc::OutputToUtf8(raw_err);
    res.died = errparse::DiedOfAFault(res.exit_code);
    if (res.died)
        res.fault_code = errparse::CodeOf(res.exit_code);

    if (req.is_check)
    {
        errparse::LoadError le = errparse::ParseStderr(res.raw_stderr);
        res.warnings = std::move(le.warnings);
        if (res.hung)
        {
            res.ok = false;
            res.error_message = "the interpreter did not finish in the time of the check";
        }
        else if (res.exit_code == 0 && !le.found)
        {
            res.ok = true;
        }
        else if (le.found)
        {
            res.ok = false;
            res.error_line = le.line;
            res.error_message = le.message;
            if (!le.specifically.empty())
                res.error_message += "\n     Specifically: " + le.specifically;
            if (source_utf8.empty() && !req.file.empty())
                ReadBytesFileMax(script_path, 2 * 1024 * 1024, source_utf8);
            res.error_column = errparse::ColumnOf(source_utf8, le.line, le.specifically);
        }
        else
        {
            res.ok = false;
            if (res.died)
            {
                res.error_message = "the interpreter died (" + res.fault_code + ") before it wrote an error";
                res.before_fault = res.raw_stderr.empty() ? res.output : res.raw_stderr;
            }
            else
            {
                res.error_message = res.raw_stderr.empty() ? res.output : res.raw_stderr;
            }
        }
    }
    else
    {
        res.ok = true;
        for (const std::string &m : errparse::MessagesOf(res.raw_stderr))
        {
            errparse::ParsedMessage pm = errparse::ParseSingle(m);
            if (pm.is_warning)
                res.warnings.push_back(m);
            res.errors.push_back(m);
        }
    }

    return res;
}

bool SessionManager::LaunchDebug(const Oracle &oracle, const DebugLaunchRequest &req,
                                 std::shared_ptr<DebugSession> &out_session, std::string &out_err)
{
    if (!oracle.available || oracle.path.empty())
    {
        out_err = "oracle binary is not available";
        return false;
    }

    LONG seq = InterlockedIncrement(&seq_);
    LONG dseq = InterlockedIncrement(&dbg_seq_);

    auto sess = std::make_shared<DebugSession>();
    sess->id = "dbg-" + std::to_string((long)dseq);
    sess->oracle = oracle;
    sess->headless = req.headless;
    sess->suppress_dialogs = req.suppress_dialogs;
    sess->render_gui = req.render_gui;
    sess->block_hooks = req.block_hooks;
    sess->on_event = [this, sid = sess->id](const std::string &type, json::Value data) {
        EmitEvent(sid, type, std::move(data));
    };

    if (!req.file.empty())
    {
        wchar_t full[MAX_PATH * 4];
        std::wstring w = enc::Utf8ToWide(req.file);
        DWORD n = GetFullPathNameW(w.c_str(), (DWORD)_countof(full), full, nullptr);
        sess->script_path = n ? std::wstring(full, (size_t)n) : w;
    }
    else
    {
        sess->temp_script = true;
        sess->script_path = TempFilePath(L"ahk-mcp-dbg", seq, L".ahk");
        std::string bytes = oracle.IsV1() ? enc::EnsureUtf8Bom(req.source) : req.source;
        if (!WriteBytesFile(sess->script_path, bytes))
        {
            sess->Close(true);
            out_err = "could not write temporary debug script";
            return false;
        }
    }

    if (req.headless)
    {
        if (!sess->desk.Create(L"ahk-mcp-dbg"))
        {
            sess->Close(true);
            out_err = "could not create isolated desktop for debug session";
            return false;
        }
    }
    if (!sess->job.Create(security_.job))
    {
        sess->Close(true);
        out_err = "could not create Job Object for debug session";
        return false;
    }

    sess->dbgp = std::make_unique<DbgpServer>();
    uint16_t dbg_port = 0;
    if (!sess->dbgp->Listen(dbg_port))
    {
        sess->Close(true);
        out_err = "could not bind loopback DBGp port";
        return false;
    }

    WireDbgpCallbacks(sess, true, true);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE out_read = nullptr, out_write = nullptr;
    HANDLE err_read = nullptr, err_write = nullptr;
    HANDLE launch_read = nullptr, launch_write = nullptr;
    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, 0, nullptr);
    if (!CreatePipe(&out_read, &out_write, &sa, 0) ||
        !CreatePipe(&err_read, &err_write, &sa, 0) ||
        !CreatePipe(&launch_read, &launch_write, &sa, 0))
    {
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (out_read) CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        if (err_read) CloseHandle(err_read);
        if (err_write) CloseHandle(err_write);
        if (launch_read) CloseHandle(launch_read);
        if (launch_write) CloseHandle(launch_write);
        sess->Close(true);
        out_err = "could not create debug session pipes";
        return false;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(launch_read, HANDLE_FLAG_INHERIT, 0);
    sess->out_read = out_read;
    sess->err_read = err_read;

    wchar_t pipe_buf[128];
    swprintf_s(pipe_buf, L"\\\\.\\pipe\\ahk-mcp-%lu-%ld-%lu",
               (unsigned long)GetCurrentProcessId(), (long)seq, (unsigned long)GetTickCount());
    std::wstring pipe_name(pipe_buf);
    sess->pipe_srv = ipc::CreateNamedPipeServer(pipe_name);
    sess->pipe_cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    // /Debug=127.0.0.1:<port> before script path keeps A_Args and A_ScriptDir untouched.
    std::wstring cmd = L"\"" + oracle.path + L"\" /Debug=127.0.0.1:" +
                       std::to_wstring((unsigned)dbg_port) + L" /ErrorStdOut \"" +
                       sess->script_path + L"\"";
    for (const std::string &a : req.args)
    {
        cmd += L" ";
        cmd += enc::QuoteWin32Arg(enc::Utf8ToWide(a));
    }

    json::Value spec = json::Value::Object();
    spec.Set("mode", json::Value::String("launch"));
    spec.Set("target", json::Value::String(enc::WideToUtf8(oracle.path)));
    spec.Set("cmdLine", json::Value::String(enc::WideToUtf8(cmd)));
    spec.Set("cwd", json::Value::String(req.cwd));
    spec.Set("desktop", json::Value::String(req.headless ? enc::WideToUtf8(sess->desk.name()) : std::string()));
    spec.Set("suppressAllDialogs", json::Value::Bool(req.suppress_dialogs));
    spec.Set("renderGui", json::Value::Bool(req.render_gui));
    spec.Set("blockHooks", json::Value::Bool(req.block_hooks));
    spec.Set("validateOnly", json::Value::Bool(false));
    spec.Set("traceEnabled", json::Value::Bool(req.trace_enabled));
    spec.Set("traceCapacity", json::Value::Int((int64_t)req.trace_capacity));
    spec.Set("debugPort", json::Value::Int((int64_t)dbg_port));
    spec.Set("installHooks", json::Value::Bool(true));
    spec.Set("pipeName", json::Value::String(enc::WideToUtf8(pipe_name)));
    spec.Set("profilesDir", json::Value::String(enc::WideToUtf8(profiles_dir_)));
    spec.Set("scriptPath", json::Value::String(enc::WideToUtf8(sess->script_path)));
    spec.Set("stdInHandle", json::Value::Int((int64_t)(uintptr_t)nul_in));
    spec.Set("stdOutHandle", json::Value::Int((int64_t)(uintptr_t)out_write));
    spec.Set("stdErrHandle", json::Value::Int((int64_t)(uintptr_t)err_write));
    if (req.env.IsObject())
        spec.Set("env", req.env);

    std::wstring spec_path = TempFilePath(L"ahk-mcp-dspec", seq, L".json");
    if (!WriteBytesFile(spec_path, json::Dump(spec)))
    {
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        CloseHandle(out_write);
        CloseHandle(err_write);
        CloseHandle(launch_read);
        CloseHandle(launch_write);
        sess->Close(true);
        out_err = "could not write debug launcher spec";
        return false;
    }

    std::wstring launcher_exe = hub_dir_ + (oracle.pe.bits == 32 ? L"\\ahk-mcp-launch-x86.exe"
                                                                  : L"\\ahk-mcp-launch-x64.exe");
    std::wstring launch_cmd = L"\"" + launcher_exe + L"\" --spec \"" + spec_path + L"\"";

    std::vector<HANDLE> extra_inherit;
    if (nul_in && nul_in != INVALID_HANDLE_VALUE) extra_inherit.push_back(nul_in);
    extra_inherit.push_back(out_write);
    extra_inherit.push_back(err_write);

    HANDLE nul_inj = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &sa, OPEN_EXISTING, 0, nullptr);
    std::wstring inj_env = isolation::BuildSanitizedEnvBlock(security_.sanitize_env);
    PROCESS_INFORMATION pi_inj{};
    bool inj_spawned = isolation::SpawnProcessWithHandles(
        launcher_exe, launch_cmd, L"", L"",
        CREATE_SUSPENDED | CREATE_NO_WINDOW,
        nul_inj, launch_write, launch_write, extra_inherit,
        &inj_env, false, pi_inj);

    if (nul_inj && nul_inj != INVALID_HANDLE_VALUE) CloseHandle(nul_inj);
    if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    CloseHandle(launch_write);
    CloseHandle(out_write);
    CloseHandle(err_write);

    if (!inj_spawned)
    {
        CloseHandle(launch_read);
        DeleteFileW(spec_path.c_str());
        sess->Close(true);
        out_err = "could not start debug launcher";
        return false;
    }

    sess->job.Assign(pi_inj.hProcess);
    ResumeThread(pi_inj.hThread);

    std::string launch_output = ReadAllPipeBlocking(launch_read);
    CloseHandle(launch_read);
    WaitForSingleObject(pi_inj.hProcess, 15000);
    CloseHandle(pi_inj.hProcess);
    CloseHandle(pi_inj.hThread);
    DeleteFileW(spec_path.c_str());

    json::Value launch_res;
    if (!json::Parse(launch_output, launch_res) || !launch_res.find("ok") || !launch_res.find("ok")->AsBool(false))
    {
        const json::Value *ev = launch_res.find("error");
        out_err = ev ? ev->AsString() : ("debug launcher failed: " + launch_output);
        sess->Close(true);
        return false;
    }

    sess->pid = (DWORD)launch_res.find("pid")->AsInt64(0);
    sess->stop_wait_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    sess->target_proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE,
                                    FALSE, sess->pid);

    StartPipeReader(sess);
    StartOutputThreads(sess);

    // Keysharp compiles with Roslyn before connecting out; a cold first compile
    // can take well over the AHK entry window.
    DWORD accept_ms = oracle.IsKeysharp() ? 30000 : 10000;
    if (!sess->dbgp->Accept(accept_ms, [&]() {
            return sess->target_proc && WaitForSingleObject(sess->target_proc, 0) == WAIT_OBJECT_0;
        }))
    {
        Sleep(30);
        out_err = "target did not connect to DBGp loopback server";
        {
            std::lock_guard<std::mutex> lock(sess->mu);
            if (!sess->stderr_buf.empty())
                out_err += ": " + sess->stderr_buf;
        }
        sess->Close(true);
        return false;
    }

    sess->dbgp->ConfigureDefaults();
    {
        std::lock_guard<std::mutex> lock(sess->mu);
        sess->state = "paused";
        sess->stop_reason = "entry";
    }

    // Monitor process termination (cancels cleanly on detach via stop_wait_ev)
    StartExitWaitThread(sess);

    if (!req.stop_on_entry)
    {
        bool paused = false;
        std::string st, rsn, err;
        sess->dbgp->Continue("run", 0, paused, st, rsn, err);
        std::lock_guard<std::mutex> lock(sess->mu);
        sess->state = "running";
        sess->stop_reason.clear();
    }
    else
    {
        // On initial entry break, AHK's DbgStack is empty until AutoExec begins.
        // Step into the first executable line so frame/stepping work immediately.
        std::vector<DbgpStackFrame> frames;
        std::string ferr;
        if (sess->dbgp->GetStack(frames, ferr) && frames.empty())
        {
            bool paused = false;
            std::string st, rsn, err;
            sess->dbgp->Continue("step_into", 5000, paused, st, rsn, err);
            // Profiles declare "quirks": ["moduleEntryStop"] for builds whose __Main
            // module thread pauses once on a pseudo-line before the first statement
            // (v2.1-alpha.41+). Unprofiled Tier-2 v2.1+ binaries fall back to A_AhkVersion.
            if (paused)
            {
                bool need_extra_step = oracle.HasQuirk("moduleEntryStop");
                bool trusted_profile = !oracle.profile_name.empty() &&
                                       oracle.profile_name.rfind("custom:", 0) != 0;
                if (!need_extra_step && !trusted_profile &&
                    !oracle.IsKeysharp() && oracle.dialect == Dialect::V21)
                {
                    DbgpProperty ver;
                    std::string verr;
                    if (sess->dbgp->GetProperty("A_AhkVersion", 1, 0, ver, verr))
                        need_extra_step = V21HasModuleEntryStop(ver.value);
                }
                if (need_extra_step)
                    sess->dbgp->Continue("step_into", 5000, paused, st, rsn, err);
            }
        }
        {
            std::lock_guard<std::mutex> lock(sess->mu);
            sess->state = "paused";
            sess->stop_reason = "entry";
        }
    }

    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        sessions_[sess->id] = sess;
    }
    sess->Emit("session_created", sess->SnapshotSummary());
    if (req.stop_on_entry)
    {
        json::Value d = json::Value::Object();
        d.Set("reason", json::Value::String("entry"));
        sess->Emit("stopped", std::move(d));
    }
    out_session = std::move(sess);
    return true;
}

// AutoIt debug launch: load the agent into a suspended AutoIt3 interpreter and
// drive it over the named pipe only (AutoIt has no DBGp interface, so there is no
// loopback debug server and the session runs freely after the pipe hello).
bool SessionManager::LaunchAutoItDebug(const Oracle &oracle, const DebugLaunchRequest &req,
                                       std::shared_ptr<DebugSession> &out_session, std::string &out_err)
{
    if (!oracle.available || oracle.path.empty())
    {
        out_err = "oracle binary is not available";
        return false;
    }

    LONG seq = InterlockedIncrement(&seq_);
    LONG dseq = InterlockedIncrement(&dbg_seq_);

    auto sess = std::make_shared<DebugSession>();
    sess->id = "dbg-" + std::to_string((long)dseq);
    sess->oracle = oracle;
    sess->headless = req.headless;
    sess->suppress_dialogs = req.suppress_dialogs;
    sess->render_gui = req.render_gui;
    sess->block_hooks = req.block_hooks;
    sess->on_event = [this, sid = sess->id](const std::string &type, json::Value data) {
        EmitEvent(sid, type, std::move(data));
    };

    if (!req.file.empty())
    {
        wchar_t full[MAX_PATH * 4];
        std::wstring w = enc::Utf8ToWide(req.file);
        DWORD n = GetFullPathNameW(w.c_str(), (DWORD)_countof(full), full, nullptr);
        sess->script_path = n ? std::wstring(full, (size_t)n) : w;
    }
    else
    {
        sess->temp_script = true;
        sess->script_path = TempFilePath(L"ahk-mcp-adbg", seq, L".au3");
        if (!WriteBytesFile(sess->script_path, req.source))
        {
            sess->Close(true);
            out_err = "could not write temporary AutoIt debug script";
            return false;
        }
    }

    if (req.headless)
    {
        if (!sess->desk.Create(L"ahk-mcp-dbg"))
        {
            sess->Close(true);
            out_err = "could not create isolated desktop for AutoIt debug session";
            return false;
        }
    }
    if (!sess->job.Create(security_.job))
    {
        sess->Close(true);
        out_err = "could not create Job Object for AutoIt debug session";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE out_read = nullptr, out_write = nullptr;
    HANDLE err_read = nullptr, err_write = nullptr;
    HANDLE launch_read = nullptr, launch_write = nullptr;
    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, 0, nullptr);
    if (!CreatePipe(&out_read, &out_write, &sa, 0) ||
        !CreatePipe(&err_read, &err_write, &sa, 0) ||
        !CreatePipe(&launch_read, &launch_write, &sa, 0))
    {
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (out_read) CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        if (err_read) CloseHandle(err_read);
        if (err_write) CloseHandle(err_write);
        if (launch_read) CloseHandle(launch_read);
        if (launch_write) CloseHandle(launch_write);
        sess->Close(true);
        out_err = "could not create AutoIt debug session pipes";
        return false;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(launch_read, HANDLE_FLAG_INHERIT, 0);
    sess->out_read = out_read;
    sess->err_read = err_read;

    wchar_t pipe_buf[128];
    swprintf_s(pipe_buf, L"\\\\.\\pipe\\ahk-mcp-%lu-%ld-%lu",
               (unsigned long)GetCurrentProcessId(), (long)seq, (unsigned long)GetTickCount());
    std::wstring pipe_name(pipe_buf);
    sess->pipe_srv = ipc::CreateNamedPipeServer(pipe_name);
    sess->pipe_cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    std::wstring cmd = L"\"" + oracle.path + L"\" /ErrorStdOut \"" + sess->script_path + L"\"";
    for (const std::string &a : req.args)
    {
        cmd += L" ";
        cmd += enc::QuoteWin32Arg(enc::Utf8ToWide(a));
    }

    json::Value spec = json::Value::Object();
    spec.Set("mode", json::Value::String("launch"));
    spec.Set("target", json::Value::String(enc::WideToUtf8(oracle.path)));
    spec.Set("cmdLine", json::Value::String(enc::WideToUtf8(cmd)));
    spec.Set("cwd", json::Value::String(req.cwd));
    spec.Set("desktop", json::Value::String(req.headless ? enc::WideToUtf8(sess->desk.name()) : std::string()));
    spec.Set("suppressAllDialogs", json::Value::Bool(req.suppress_dialogs));
    spec.Set("renderGui", json::Value::Bool(req.render_gui));
    spec.Set("blockHooks", json::Value::Bool(req.block_hooks));
    spec.Set("validateOnly", json::Value::Bool(false));
    spec.Set("traceEnabled", json::Value::Bool(false));
    spec.Set("traceCapacity", json::Value::Int(0));
    spec.Set("debugPort", json::Value::Int(0));
    spec.Set("installHooks", json::Value::Bool(true));
    spec.Set("pipeName", json::Value::String(enc::WideToUtf8(pipe_name)));
    spec.Set("profilesDir", json::Value::String(enc::WideToUtf8(profiles_dir_)));
    spec.Set("scriptPath", json::Value::String(enc::WideToUtf8(sess->script_path)));
    spec.Set("stdInHandle", json::Value::Int((int64_t)(uintptr_t)nul_in));
    spec.Set("stdOutHandle", json::Value::Int((int64_t)(uintptr_t)out_write));
    spec.Set("stdErrHandle", json::Value::Int((int64_t)(uintptr_t)err_write));
    if (req.env.IsObject())
        spec.Set("env", req.env);

    std::wstring spec_path = TempFilePath(L"ahk-mcp-aspec", seq, L".json");
    if (!WriteBytesFile(spec_path, json::Dump(spec)))
    {
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        CloseHandle(out_write);
        CloseHandle(err_write);
        CloseHandle(launch_read);
        CloseHandle(launch_write);
        sess->Close(true);
        out_err = "could not write AutoIt debug launcher spec";
        return false;
    }

    std::wstring launcher_exe = hub_dir_ + (oracle.pe.bits == 32 ? L"\\ahk-mcp-launch-x86.exe"
                                                                  : L"\\ahk-mcp-launch-x64.exe");
    std::wstring launch_cmd = L"\"" + launcher_exe + L"\" --spec \"" + spec_path + L"\"";
    std::vector<HANDLE> extra_inherit;
    if (nul_in && nul_in != INVALID_HANDLE_VALUE) extra_inherit.push_back(nul_in);
    extra_inherit.push_back(out_write);
    extra_inherit.push_back(err_write);

    HANDLE nul_inj = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &sa, OPEN_EXISTING, 0, nullptr);
    std::wstring inj_env = isolation::BuildSanitizedEnvBlock(security_.sanitize_env);
    PROCESS_INFORMATION pi_inj{};
    bool inj_spawned = isolation::SpawnProcessWithHandles(
        launcher_exe, launch_cmd, L"", L"",
        CREATE_SUSPENDED | CREATE_NO_WINDOW,
        nul_inj, launch_write, launch_write, extra_inherit,
        &inj_env, false, pi_inj);
    if (nul_inj && nul_inj != INVALID_HANDLE_VALUE) CloseHandle(nul_inj);
    if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    CloseHandle(launch_write);
    CloseHandle(out_write);
    CloseHandle(err_write);
    if (!inj_spawned)
    {
        CloseHandle(launch_read);
        DeleteFileW(spec_path.c_str());
        sess->Close(true);
        out_err = "could not start AutoIt debug launcher";
        return false;
    }

    sess->job.Assign(pi_inj.hProcess);
    ResumeThread(pi_inj.hThread);

    std::string launch_output = ReadAllPipeBlocking(launch_read);
    CloseHandle(launch_read);
    WaitForSingleObject(pi_inj.hProcess, 15000);
    CloseHandle(pi_inj.hProcess);
    CloseHandle(pi_inj.hThread);
    DeleteFileW(spec_path.c_str());

    json::Value launch_res;
    if (!json::Parse(launch_output, launch_res) || !launch_res.find("ok") || !launch_res.find("ok")->AsBool(false))
    {
        const json::Value *ev = launch_res.find("error");
        out_err = ev ? ev->AsString() : ("AutoIt debug launcher failed: " + launch_output);
        sess->Close(true);
        return false;
    }

    sess->pid = (DWORD)launch_res.find("pid")->AsInt64(0);
    sess->stop_wait_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    sess->target_proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE,
                                    FALSE, sess->pid);

    StartPipeReader(sess);
    StartOutputThreads(sess);

    // Wait for the agent hello (capabilities) so the launch summary is accurate.
    bool got_hello = false;
    for (int i = 0; i < 60; ++i)
    {
        {
            std::lock_guard<std::mutex> lock(sess->mu);
            got_hello = !sess->capabilities.IsNull();
        }
        if (got_hello || sess->pipe_reader_done_.load())
            break;
        Sleep(50);
    }

    if (!got_hello)
    {
        Sleep(30);
        out_err = "AutoIt agent did not connect to the control pipe";
        {
            std::lock_guard<std::mutex> lock(sess->mu);
            if (!sess->stderr_buf.empty())
                out_err += ": " + sess->stderr_buf;
        }
        sess->Close(true);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(sess->mu);
        sess->state = "running";
        sess->stop_reason.clear();
    }
    StartExitWaitThread(sess);

    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        sessions_[sess->id] = sess;
    }
    sess->Emit("session_created", sess->SnapshotSummary());
    out_session = std::move(sess);
    return true;
}

bool SessionManager::LaunchAutoItX(const Oracle &oracle, const DebugLaunchRequest &req,
                                   std::shared_ptr<DebugSession> &out_session, std::string &out_err)
{
    if (!oracle.available || oracle.path.empty())
    {
        out_err = "AutoItX DLL is not available";
        return false;
    }

    LONG seq = InterlockedIncrement(&seq_);
    LONG dseq = InterlockedIncrement(&dbg_seq_);

    auto sess = std::make_shared<DebugSession>();
    sess->id = "dbg-" + std::to_string((long)dseq);
    sess->oracle = oracle;
    sess->headless = req.headless;
    sess->suppress_dialogs = req.suppress_dialogs;
    sess->render_gui = req.render_gui;
    sess->block_hooks = req.block_hooks;
    sess->script_path = oracle.path; // the hosted DLL, for reporting
    sess->on_event = [this, sid = sess->id](const std::string &type, json::Value data) {
        EmitEvent(sid, type, std::move(data));
    };

    if (req.headless)
    {
        if (!sess->desk.Create(L"ahk-mcp-dbg"))
        {
            sess->Close(true);
            out_err = "could not create isolated desktop for AutoItX session";
            return false;
        }
    }
    if (!sess->job.Create(security_.job))
    {
        sess->Close(true);
        out_err = "could not create Job Object for AutoItX session";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE out_read = nullptr, out_write = nullptr;
    HANDLE err_read = nullptr, err_write = nullptr;
    HANDLE launch_read = nullptr, launch_write = nullptr;
    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, 0, nullptr);
    if (!CreatePipe(&out_read, &out_write, &sa, 0) ||
        !CreatePipe(&err_read, &err_write, &sa, 0) ||
        !CreatePipe(&launch_read, &launch_write, &sa, 0))
    {
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (out_read) CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        if (err_read) CloseHandle(err_read);
        if (err_write) CloseHandle(err_write);
        if (launch_read) CloseHandle(launch_read);
        if (launch_write) CloseHandle(launch_write);
        sess->Close(true);
        out_err = "could not create AutoItX session pipes";
        return false;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(launch_read, HANDLE_FLAG_INHERIT, 0);
    sess->out_read = out_read;
    sess->err_read = err_read;

    wchar_t pipe_buf[128];
    swprintf_s(pipe_buf, L"\\\\.\\pipe\\ahk-mcp-%lu-%ld-%lu",
               (unsigned long)GetCurrentProcessId(), (long)seq, (unsigned long)GetTickCount());
    std::wstring pipe_name(pipe_buf);
    sess->pipe_srv = ipc::CreateNamedPipeServer(pipe_name);
    sess->pipe_cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    json::Value spec = json::Value::Object();
    spec.Set("mode", json::Value::String("autoitx"));
    spec.Set("target", json::Value::String(enc::WideToUtf8(oracle.path)));
    spec.Set("desktop", json::Value::String(req.headless ? enc::WideToUtf8(sess->desk.name()) : std::string()));
    spec.Set("suppressAllDialogs", json::Value::Bool(req.suppress_dialogs));
    spec.Set("renderGui", json::Value::Bool(req.render_gui));
    spec.Set("blockHooks", json::Value::Bool(req.block_hooks));
    spec.Set("installHooks", json::Value::Bool(true));
    spec.Set("pipeName", json::Value::String(enc::WideToUtf8(pipe_name)));
    spec.Set("profilesDir", json::Value::String(enc::WideToUtf8(profiles_dir_)));
    spec.Set("stdInHandle", json::Value::Int((int64_t)(uintptr_t)nul_in));
    spec.Set("stdOutHandle", json::Value::Int((int64_t)(uintptr_t)out_write));
    spec.Set("stdErrHandle", json::Value::Int((int64_t)(uintptr_t)err_write));
    if (req.env.IsObject())
        spec.Set("env", req.env);

    std::wstring spec_path = TempFilePath(L"ahk-mcp-axspec", seq, L".json");
    if (!WriteBytesFile(spec_path, json::Dump(spec)))
    {
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        CloseHandle(out_write);
        CloseHandle(err_write);
        CloseHandle(launch_read);
        CloseHandle(launch_write);
        sess->Close(true);
        out_err = "could not write AutoItX host spec";
        return false;
    }

    std::wstring launcher_exe = hub_dir_ + (oracle.pe.bits == 32 ? L"\\ahk-mcp-launch-x86.exe"
                                                                  : L"\\ahk-mcp-launch-x64.exe");
    std::wstring launch_cmd = L"\"" + launcher_exe + L"\" --spec \"" + spec_path + L"\"";
    std::vector<HANDLE> extra_inherit;
    if (nul_in && nul_in != INVALID_HANDLE_VALUE) extra_inherit.push_back(nul_in);
    extra_inherit.push_back(out_write);
    extra_inherit.push_back(err_write);

    HANDLE nul_inj = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &sa, OPEN_EXISTING, 0, nullptr);
    std::wstring inj_env = isolation::BuildSanitizedEnvBlock(security_.sanitize_env);
    PROCESS_INFORMATION pi_inj{};
    // The launcher hosts AutoItX in-process and stays alive; spawn it normally.
    bool inj_spawned = isolation::SpawnProcessWithHandles(
        launcher_exe, launch_cmd, L"", L"",
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        nul_inj, launch_write, launch_write, extra_inherit,
        &inj_env, false, pi_inj);
    if (nul_inj && nul_inj != INVALID_HANDLE_VALUE) CloseHandle(nul_inj);
    if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    CloseHandle(launch_write);
    CloseHandle(out_write);
    CloseHandle(err_write);
    if (!inj_spawned)
    {
        CloseHandle(launch_read);
        DeleteFileW(spec_path.c_str());
        sess->Close(true);
        out_err = "could not start AutoItX host launcher";
        return false;
    }

    sess->job.Assign(pi_inj.hProcess);
    // The host writes its result then closes stdout; read it without waiting for exit.
    std::string launch_output = ReadAllPipeBlocking(launch_read);
    CloseHandle(launch_read);
    DeleteFileW(spec_path.c_str());
    CloseHandle(pi_inj.hThread);

    json::Value launch_res;
    if (!json::Parse(launch_output, launch_res) || !launch_res.find("ok") || !launch_res.find("ok")->AsBool(false))
    {
        const json::Value *ev = launch_res.find("error");
        out_err = ev ? ev->AsString() : ("AutoItX host failed: " + launch_output);
        TerminateProcess(pi_inj.hProcess, 1);
        CloseHandle(pi_inj.hProcess);
        sess->Close(true);
        return false;
    }

    sess->pid = (DWORD)launch_res.find("pid")->AsInt64(0);
    sess->target_proc = pi_inj.hProcess; // the host process is the session target
    sess->stop_wait_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    StartPipeReader(sess);
    StartOutputThreads(sess);

    bool got_hello = false;
    for (int i = 0; i < 60; ++i)
    {
        {
            std::lock_guard<std::mutex> lock(sess->mu);
            got_hello = !sess->capabilities.IsNull();
        }
        if (got_hello || sess->pipe_reader_done_.load())
            break;
        Sleep(50);
    }
    if (!got_hello)
    {
        out_err = "AutoItX agent did not connect to the control pipe";
        sess->Close(true);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(sess->mu);
        sess->state = "running";
        sess->stop_reason.clear();
    }
    StartExitWaitThread(sess);

    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        sessions_[sess->id] = sess;
    }
    sess->Emit("session_created", sess->SnapshotSummary());
    out_session = std::move(sess);
    return true;
}

bool SessionManager::LaunchRustDebug(const std::wstring &rust_exe, const std::string &interp_name,
                                     const std::string &dialect, const DebugLaunchRequest &req,
                                     std::shared_ptr<DebugSession> &out_session, std::string &out_err)
{
    if (rust_exe.empty() || GetFileAttributesW(rust_exe.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        out_err = "Rust ahk executable not found for debug_launch";
        return false;
    }

    if (!security_.rust_ahk_sha256.empty())
    {
        std::string norm_exp;
        std::string actual = pe::Sha256OfFile(rust_exe);
        if (!OracleRouter::NormalizeSha256(security_.rust_ahk_sha256, norm_exp) ||
            actual.empty() || actual != norm_exp)
        {
            out_err = "Rust ahk SHA-256 mismatch (expected " + security_.rust_ahk_sha256 +
                      ", got " + (actual.empty() ? std::string("<unreadable>") : actual) + ")";
            return false;
        }
    }

    LONG seq = InterlockedIncrement(&seq_);
    LONG dseq = InterlockedIncrement(&dbg_seq_);

    auto sess = std::make_shared<DebugSession>();
    sess->id = "dbg-" + std::to_string((long)dseq);
    sess->oracle.name = interp_name;
    sess->oracle.path = rust_exe;
    sess->oracle.pe.file_version = "rust-ahk";
    sess->oracle.pe.bits = 64;
    const bool isolate_desk = req.headless && security_.isolate_rust_desktop;
    sess->headless = isolate_desk;
    sess->suppress_dialogs = req.suppress_dialogs;
    sess->render_gui = req.render_gui;
    sess->block_hooks = req.block_hooks;
    sess->on_event = [this, sid = sess->id](const std::string &type, json::Value data) {
        EmitEvent(sid, type, std::move(data));
    };

    if (!req.file.empty())
    {
        wchar_t full[MAX_PATH * 4];
        std::wstring w = enc::Utf8ToWide(req.file);
        DWORD n = GetFullPathNameW(w.c_str(), (DWORD)_countof(full), full, nullptr);
        sess->script_path = n ? std::wstring(full, (size_t)n) : w;
    }
    else
    {
        sess->temp_script = true;
        sess->script_path = TempFilePath(L"ahk-mcp-rdbg", seq, L".ahk");
        if (!WriteBytesFile(sess->script_path, req.source))
        {
            sess->Close(true);
            out_err = "could not write temporary Rust debug script";
            return false;
        }
    }

    if (isolate_desk)
    {
        if (!sess->desk.Create(L"ahk-mcp-dbg", security_.low_integrity))
        {
            sess->Close(true);
            out_err = "could not create isolated desktop for Rust debug session";
            return false;
        }
    }
    if (!sess->job.Create(security_.job))
    {
        sess->Close(true);
        out_err = "could not create Job Object for Rust debug session";
        return false;
    }

    sess->dbgp = std::make_unique<DbgpServer>();
    uint16_t dbg_port = 0;
    if (!sess->dbgp->Listen(dbg_port))
    {
        sess->Close(true);
        out_err = "could not bind loopback DBGp port";
        return false;
    }

    WireDbgpCallbacks(sess, false, false);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE out_read = nullptr, out_write = nullptr;
    HANDLE err_read = nullptr, err_write = nullptr;
    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, 0, nullptr);
    if (!CreatePipe(&out_read, &out_write, &sa, 0) ||
        !CreatePipe(&err_read, &err_write, &sa, 0))
    {
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (out_read) CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        if (err_read) CloseHandle(err_read);
        if (err_write) CloseHandle(err_write);
        sess->Close(true);
        out_err = "could not create Rust debug pipes";
        return false;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
    sess->out_read = out_read;
    sess->err_read = err_read;

    std::wstring cmd = L"\"" + rust_exe + L"\" --dialect=" + enc::Utf8ToWide(dialect) +
                       L" --debug=127.0.0.1:" + std::to_wstring((unsigned)dbg_port);
    if (req.suppress_dialogs)
        cmd += L" --auto-ok";
    cmd += req.render_gui ? L" --render-gui" : L" --headless-gui";
    cmd += L" \"" + sess->script_path + L"\"";
    for (const std::string &a : req.args)
    {
        cmd += L" ";
        cmd += enc::QuoteWin32Arg(enc::Utf8ToWide(a));
    }

    std::vector<std::pair<std::wstring, std::wstring>> env_ov;
    if (req.env.IsObject())
    {
        for (const auto &m : req.env.members)
            if (m.second.IsString())
                env_ov.emplace_back(enc::Utf8ToWide(m.first), enc::Utf8ToWide(m.second.AsString()));
    }
    std::wstring rust_env = isolation::BuildSanitizedEnvBlock(security_.sanitize_env, env_ov);

    std::wstring cwd_w = enc::Utf8ToWide(req.cwd);
    std::wstring desk_w = isolate_desk ? sess->desk.name() : std::wstring();
    PROCESS_INFORMATION pi{};
    bool spawned = isolation::SpawnProcessWithHandles(
        rust_exe, cmd, cwd_w, desk_w,
        CREATE_SUSPENDED | CREATE_NO_WINDOW,
        nul_in, out_write, err_write, {},
        &rust_env, security_.low_integrity, pi);

    if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    CloseHandle(out_write);
    CloseHandle(err_write);

    if (!spawned)
    {
        sess->Close(true);
        out_err = "could not spawn Rust ahk process for debugging";
        return false;
    }

    sess->job.Assign(pi.hProcess);
    sess->pid = pi.dwProcessId;
    sess->stop_wait_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    sess->target_proc = pi.hProcess;
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    {
        json::Value caps = json::Value::Object();
        caps.Set("dbgp", json::Value::Bool(true));
        caps.Set("iatDialogs", json::Value::Bool(false));
        caps.Set("vehCrash", json::Value::Bool(false));
        caps.Set("memTrace", json::Value::Bool(false));
        caps.Set("memSymbols", json::Value::Bool(false));
        caps.Set("hwWatchpoints", json::Value::Bool(false));
        caps.Set("liveAttach", json::Value::Bool(false));
        caps.Set("validateHook", json::Value::Bool(false));
        caps.Set("eval", json::Value::Bool(false));
        sess->capabilities = std::move(caps);
    }

    StartOutputThreads(sess);

    if (!sess->dbgp->Accept(10000, [&]() {
            return sess->target_proc && WaitForSingleObject(sess->target_proc, 0) == WAIT_OBJECT_0;
        }))
    {
        Sleep(30);
        out_err = "Rust ahk target did not connect to DBGp loopback server";
        {
            std::lock_guard<std::mutex> lock(sess->mu);
            if (!sess->stderr_buf.empty())
                out_err += ": " + sess->stderr_buf;
        }
        sess->Close(true);
        return false;
    }

    sess->dbgp->ConfigureDefaults();
    {
        std::lock_guard<std::mutex> lock(sess->mu);
        sess->state = "paused";
        sess->stop_reason = "entry";
    }

    StartExitWaitThread(sess);

    if (!req.stop_on_entry)
    {
        bool paused = false;
        std::string st, rsn, err;
        sess->dbgp->Continue("run", 0, paused, st, rsn, err);
        std::lock_guard<std::mutex> lock(sess->mu);
        sess->state = "running";
        sess->stop_reason.clear();
    }

    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        sessions_[sess->id] = sess;
    }
    sess->Emit("session_created", sess->SnapshotSummary());
    if (req.stop_on_entry)
    {
        json::Value d = json::Value::Object();
        d.Set("reason", json::Value::String("entry"));
        sess->Emit("stopped", std::move(d));
    }
    out_session = std::move(sess);
    return true;
}

std::shared_ptr<DebugSession> SessionManager::GetSession(const std::string &id)
{
    std::lock_guard<std::mutex> lock(sessions_mu_);
    auto it = sessions_.find(id);
    return it == sessions_.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<DebugSession>> SessionManager::ListSessions()
{
    std::lock_guard<std::mutex> lock(sessions_mu_);
    std::vector<std::shared_ptr<DebugSession>> out;
    for (const auto &kv : sessions_)
        out.push_back(kv.second);
    return out;
}

bool SessionManager::TerminateSession(const std::string &id, json::Value &out_summary, std::string &out_err)
{
    std::shared_ptr<DebugSession> s;
    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        auto it = sessions_.find(id);
        if (it == sessions_.end())
        {
            out_err = "unknown debug session: " + id;
            return false;
        }
        s = it->second;
        sessions_.erase(it);
    }
    s->Close(true);
    if (!s->terminated_emitted_.exchange(true))
    {
        json::Value d = json::Value::Object();
        d.Set("reason", json::Value::String("terminated"));
        s->Emit("terminated", std::move(d));
    }
    out_summary = s->SnapshotSummary();
    {
        std::lock_guard<std::mutex> lock(s->mu);
        out_summary.Set("output", json::Value::String(s->stdout_buf));
        out_summary.Set("stderr", json::Value::String(s->stderr_buf));
        json::Value dlgs = json::Value::Array();
        dlgs.items = s->dialogs;
        out_summary.Set("dialogs", std::move(dlgs));
    }
    return true;
}

bool SessionManager::AttachDebug(const DebugAttachRequest &req,
                                 std::shared_ptr<DebugSession> &out_session,
                                 std::string &out_err)
{
    if (req.pid == 0)
    {
        out_err = "pid must be nonzero";
        return false;
    }

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, req.pid);
    if (!proc)
    {
        out_err = "could not open target process";
        return false;
    }

    int bits = pe::ProcessBitness(proc);
    wchar_t exe_buf[MAX_PATH * 4]{};
    DWORD exe_len = (DWORD)_countof(exe_buf);
    std::wstring exe_path;
    if (QueryFullProcessImageNameW(proc, 0, exe_buf, &exe_len))
        exe_path.assign(exe_buf, (size_t)exe_len);

    pe::Info pinfo;
    if (!exe_path.empty())
        pe::InspectFile(exe_path, pinfo);
    if (bits == 0)
        bits = pinfo.bits ? pinfo.bits : 64;

    LONG seq = InterlockedIncrement(&seq_);
    LONG dseq = InterlockedIncrement(&dbg_seq_);

    auto sess = std::make_shared<DebugSession>();
    sess->id = "dbg-" + std::to_string((long)dseq);
    sess->attached = true;
    sess->headless = false;
    sess->suppress_dialogs = req.suppress_dialogs;
    sess->render_gui = req.render_gui;
    sess->block_hooks = req.block_hooks;
    sess->on_event = [this, sid = sess->id](const std::string &type, json::Value data) {
        EmitEvent(sid, type, std::move(data));
    };
    sess->pid = req.pid;
    sess->target_proc = proc;
    sess->stop_wait_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    sess->script_path = exe_path;
    sess->oracle.path = exe_path;
    sess->oracle.pe = pinfo;
    sess->oracle.pe.bits = bits;
    sess->oracle.name = (bits == 32) ? "attached-x86" : "attached-x64";

    bool is_keysharp = false;
    bool is_autoit = false;
    {
        size_t slash = exe_path.find_last_of(L"\\/");
        std::wstring base = (slash != std::wstring::npos) ? exe_path.substr(slash + 1) : exe_path;
        is_keysharp = _wcsnicmp(base.c_str(), L"Keysharp", 8) == 0;
        is_autoit = _wcsnicmp(base.c_str(), L"AutoIt3", 7) == 0;
        if (is_keysharp)
            sess->oracle.name = "keysharp";
        else if (is_autoit)
            sess->oracle.name = "autoit";
    }

    uint16_t dbg_port = 0;
    if (!is_autoit)
    {
        sess->dbgp = std::make_unique<DbgpServer>();
        if (!sess->dbgp->Listen(dbg_port))
        {
            sess->Close(false);
            out_err = "could not bind loopback DBGp port";
            return false;
        }
        WireDbgpCallbacks(sess, false, true);
    }

    wchar_t pipe_buf[128];
    swprintf_s(pipe_buf, L"\\\\.\\pipe\\ahk-mcp-%lu-%ld-%lu",
               (unsigned long)GetCurrentProcessId(), (long)seq, (unsigned long)GetTickCount());
    std::wstring pipe_name(pipe_buf);
    sess->pipe_srv = ipc::CreateNamedPipeServer(pipe_name);
    sess->pipe_cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    json::Value spec = json::Value::Object();
    spec.Set("mode", json::Value::String("attach"));
    spec.Set("pid", json::Value::Int((int64_t)req.pid));
    spec.Set("suppressAllDialogs", json::Value::Bool(req.suppress_dialogs));
    spec.Set("renderGui", json::Value::Bool(req.render_gui));
    spec.Set("blockHooks", json::Value::Bool(req.block_hooks));
    spec.Set("validateOnly", json::Value::Bool(false));
    spec.Set("traceEnabled", json::Value::Bool(req.trace_enabled));
    spec.Set("traceCapacity", json::Value::Int((int64_t)req.trace_capacity));
    spec.Set("debugPort", json::Value::Int((int64_t)dbg_port));
    spec.Set("installHooks", json::Value::Bool(true));
    spec.Set("pipeName", json::Value::String(enc::WideToUtf8(pipe_name)));
    spec.Set("profilesDir", json::Value::String(enc::WideToUtf8(profiles_dir_)));

    std::wstring spec_path = TempFilePath(L"ahk-mcp-aspec", seq, L".json");
    if (!WriteBytesFile(spec_path, json::Dump(spec)))
    {
        sess->Close(false);
        out_err = "could not write attach spec";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE launch_read = nullptr, launch_write = nullptr;
    if (!CreatePipe(&launch_read, &launch_write, &sa, 0))
    {
        DeleteFileW(spec_path.c_str());
        sess->Close(false);
        out_err = "could not create attach launcher pipe";
        return false;
    }
    SetHandleInformation(launch_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring launcher_exe = hub_dir_ + (bits == 32 ? L"\\ahk-mcp-launch-x86.exe"
                                                       : L"\\ahk-mcp-launch-x64.exe");
    std::wstring launch_cmd = L"\"" + launcher_exe + L"\" --spec \"" + spec_path + L"\"";
    HANDLE nul_inj = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &sa, OPEN_EXISTING, 0, nullptr);
    PROCESS_INFORMATION pi_inj{};
    bool launch_ok = isolation::SpawnProcessWithHandles(
        launcher_exe, launch_cmd, L"", L"",
        CREATE_NO_WINDOW, nul_inj, launch_write, launch_write, {}, pi_inj);
    if (nul_inj && nul_inj != INVALID_HANDLE_VALUE) CloseHandle(nul_inj);
    CloseHandle(launch_write);
    if (!launch_ok)
    {
        CloseHandle(launch_read);
        DeleteFileW(spec_path.c_str());
        sess->Close(false);
        out_err = "could not start arch-matched launcher";
        return false;
    }
    std::string launch_output = ReadAllPipeBlocking(launch_read);
    CloseHandle(launch_read);
    WaitForSingleObject(pi_inj.hProcess, 15000);
    CloseHandle(pi_inj.hProcess);
    CloseHandle(pi_inj.hThread);
    DeleteFileW(spec_path.c_str());

    json::Value launch_res;
    if (!json::Parse(launch_output, launch_res) || !launch_res.find("ok") || !launch_res.find("ok")->AsBool(false))
    {
        const json::Value *ev = launch_res.find("error");
        sess->Close(false);
        out_err = ev ? ev->AsString() : ("attach launcher failed: " + launch_output);
        return false;
    }

    StartPipeReader(sess);

    {
        std::unique_lock<std::mutex> lock(sess->mu);
        sess->rpc_cv.wait_for(lock, std::chrono::milliseconds(500), [&] {
            return !sess->capabilities.IsNull();
        });
    }

    StartExitWaitThread(sess);

    // Trigger the live DBGp connection: AHK via AHK_ATTACH_DEBUGGER inside the
    // payload; Keysharp via its own --attach CLI (the script must run with /Debug).
    // AutoIt targets have no DBGp interface and skip the trigger.
    bool dbgp_connected = false;
    if (is_keysharp)
    {
        std::wstring acmd = L"\"" + exe_path + L"\" --attach=127.0.0.1:" +
                            std::to_wstring((unsigned)dbg_port) + L" " + std::to_wstring(req.pid);
        HANDLE nul_a = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &sa, OPEN_EXISTING, 0, nullptr);
        PROCESS_INFORMATION pi_a{};
        bool a_ok = isolation::SpawnProcessWithHandles(
            exe_path, acmd, L"", L"", CREATE_NO_WINDOW,
            nul_a, nul_a, nul_a, {}, pi_a);
        if (nul_a && nul_a != INVALID_HANDLE_VALUE) CloseHandle(nul_a);
        if (a_ok)
        {
            WaitForSingleObject(pi_a.hProcess, 8000);
            DWORD aec = 1;
            GetExitCodeProcess(pi_a.hProcess, &aec);
            CloseHandle(pi_a.hProcess);
            CloseHandle(pi_a.hThread);
            if (aec == 0 && sess->dbgp->Accept(5000, [&]() {
                    return WaitForSingleObject(sess->target_proc, 0) == WAIT_OBJECT_0;
                }))
            {
                dbgp_connected = true;
                sess->dbgp->ConfigureDefaults();
                if (!req.pause_on_attach)
                {
                    bool paused = false;
                    std::string st, rsn, err;
                    sess->dbgp->Continue("run", 0, paused, st, rsn, err);
                    std::lock_guard<std::mutex> lock(sess->mu);
                    sess->state = "running";
                }
                else
                {
                    std::lock_guard<std::mutex> lock(sess->mu);
                    sess->state = "paused";
                    sess->stop_reason = "attach";
                }
            }
        }
    }
    else if (!is_autoit)
    {
        json::Value lcmd = json::Value::Object();
        lcmd.Set("cmd", json::Value::String("live_attach_connect"));
        lcmd.Set("port", json::Value::Int((int64_t)dbg_port));
        json::Value lrep;
        if (sess->PayloadRpc(lcmd, lrep, 3000) && lrep.find("ok") && lrep.find("ok")->AsBool(false))
        {
            if (sess->dbgp->Accept(3000, [&]() {
                    return WaitForSingleObject(sess->target_proc, 0) == WAIT_OBJECT_0;
                }))
            {
                dbgp_connected = true;
                sess->dbgp->ConfigureDefaults();
                if (!req.pause_on_attach)
                {
                    bool paused = false;
                    std::string st, rsn, err;
                    sess->dbgp->Continue("run", 0, paused, st, rsn, err);
                    std::lock_guard<std::mutex> lock(sess->mu);
                    sess->state = "running";
                }
                else
                {
                    std::lock_guard<std::mutex> lock(sess->mu);
                    sess->state = "paused";
                    sess->stop_reason = "attach";
                }
            }
        }
    }
    if (!dbgp_connected)
    {
        if (sess->dbgp)
            sess->dbgp->Close();
        std::lock_guard<std::mutex> lock(sess->mu);
        sess->state = "running";
    }

    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        sessions_[sess->id] = sess;
    }
    sess->Emit("session_created", sess->SnapshotSummary());
    if (dbgp_connected && req.pause_on_attach)
    {
        json::Value d = json::Value::Object();
        d.Set("reason", json::Value::String("attach"));
        sess->Emit("stopped", std::move(d));
    }
    out_session = std::move(sess);
    return true;
}

bool SessionManager::DetachSession(const std::string &id, json::Value &out_summary, std::string &out_err)
{
    std::shared_ptr<DebugSession> s;
    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        auto it = sessions_.find(id);
        if (it == sessions_.end())
        {
            out_err = "unknown debug session: " + id;
            return false;
        }
        s = it->second;
        sessions_.erase(it);
    }

    if (s->dbgp && s->dbgp->IsConnected())
        s->dbgp->Detach(2000);

    json::Value dcmd = json::Value::Object();
    dcmd.Set("cmd", json::Value::String("detach"));
    json::Value drep;
    s->PayloadRpc(dcmd, drep, 2000);

    bool still_alive = s->target_proc && WaitForSingleObject(s->target_proc, 0) == WAIT_TIMEOUT;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        s->state = "detached";
    }
    s->Close(false);
    if (!s->terminated_emitted_.exchange(true))
    {
        json::Value d = json::Value::Object();
        d.Set("reason", json::Value::String("detached"));
        d.Set("targetAlive", json::Value::Bool(still_alive));
        s->Emit("detached", std::move(d));
    }
    out_summary = s->SnapshotSummary();
    out_summary.Set("targetAlive", json::Value::Bool(still_alive));
    return true;
}

} // namespace hub
