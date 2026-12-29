// Session & debug-session manager for ahk-mcp.exe.

#pragma once

#include "../common/desktop.h"
#include "../common/json.h"
#include "dbgp_server.h"
#include "router.h"

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hub {

struct OneShotRequest {
    bool is_check = false;
    std::string source;
    std::string file;
    std::vector<std::string> args;
    std::string stdin_data;
    std::string cwd;
    json::Value env;
    DWORD timeout_ms = 60000;
    bool trace = false;
    uint32_t trace_capacity = 0;
    uint32_t win32_categories_mask = 0;
    bool render_gui = false;
    bool block_hooks = false;
    bool key_history = false;
};

struct OneShotResult {
    bool started = false;
    bool ok = false;
    bool hung = false;
    bool died = false;
    DWORD exit_code = 0;
    int desktop_leaks = 0;
    std::string output;
    std::string raw_stderr;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    std::vector<json::Value> dialogs;
    json::Value capabilities;
    json::Value trace;
    json::Value profile;
    json::Value key_history;
    json::Value crash_report;
    std::string error_message;
    int error_line = 0;
    int error_column = 0;
    std::string fault_code;
    std::string before_fault;
    uint64_t peak_memory_bytes = 0;
};

struct DebugLaunchRequest {
    std::string source;
    std::string file;
    std::vector<std::string> args;
    std::string cwd;
    json::Value env;
    bool stop_on_entry = true;
    bool headless = true;
    bool suppress_dialogs = true;
    bool render_gui = false;
    bool block_hooks = false;
    bool trace_enabled = false;
    uint32_t trace_capacity = 0;
};

struct DebugAttachRequest {
    DWORD pid = 0;
    bool pause_on_attach = true;
    bool suppress_dialogs = true;
    bool render_gui = true;
    bool block_hooks = false;
    bool trace_enabled = false;
    uint32_t trace_capacity = 0;
};

struct SessionEvent {
    uint64_t seq = 0;
    uint64_t ts_ms = 0;
    std::string session_id;
    std::string type; // session_created | stopped | continued | output | dialog | logpoint | watchpoint | crash | exited | terminated | detached
    json::Value data;
};

struct AhkProcessInfo {
    DWORD pid = 0;
    int bits = 0;
    std::string name;
    std::string exe_path;
    std::string window_title;
};

struct DebugSession {
    std::string id;
    Oracle oracle;
    DWORD pid = 0;
    std::wstring script_path;
    bool temp_script = false;
    bool headless = true;
    bool suppress_dialogs = true;
    bool render_gui = false;
    bool block_hooks = false;
    bool attached = false;

    isolation::ScopedDesktop desk;
    isolation::ScopedJob job;
    HANDLE target_proc = nullptr;
    HANDLE stop_wait_ev = nullptr;
    HANDLE pipe_srv = INVALID_HANDLE_VALUE;
    HANDLE pipe_cancel = nullptr;
    HANDLE out_read = nullptr;
    HANDLE err_read = nullptr;

    std::thread pipe_reader;
    std::thread out_thread;
    std::thread err_thread;
    std::thread wait_thread;

    std::unique_ptr<DbgpServer> dbgp;

    mutable std::mutex mu;
    std::mutex pipe_write_mu;
    std::condition_variable rpc_cv;
    std::atomic<bool> closing_{false};
    std::atomic<bool> pipe_reader_done_{false};
    std::string state = "starting"; // starting | running | paused | exited | crashed | detached
    std::string stop_reason;
    DWORD exit_code = 0;
    bool died = false;
    std::string fault_code;
    std::string stdout_buf;
    std::string stderr_buf;
    std::vector<json::Value> dialogs;
    json::Value capabilities;
    json::Value crash_report;
    json::Value final_trace;
    json::Value final_profile;
    json::Value final_key_history;
    std::vector<json::Value> timeline_snapshots;
    int64_t next_rpc_id = 1;
    std::map<int64_t, json::Value> rpc_replies;
    std::atomic<bool> terminated_emitted_{false};
    std::function<void(const std::string &type, json::Value data)> on_event;

    ~DebugSession();

    bool PayloadRpc(const json::Value &cmd, json::Value &out_reply, DWORD timeout_ms = 5000);
    void Close(bool kill_target = true);
    void Emit(const std::string &type, json::Value data) const;
    void RecordTimelineSnapshot(json::Value snap);
    json::Value SnapshotSummary() const;
};

class SessionManager {
public:
    using EventListener = std::function<void(const SessionEvent &)>;

    SessionManager(std::wstring hub_dir, std::wstring profiles_dir);
    ~SessionManager();

    OneShotResult RunOneShot(const Oracle &oracle, const OneShotRequest &req);

    bool LaunchDebug(const Oracle &oracle, const DebugLaunchRequest &req,
                     std::shared_ptr<DebugSession> &out_session, std::string &out_err);
    bool LaunchAutoItDebug(const Oracle &oracle, const DebugLaunchRequest &req,
                           std::shared_ptr<DebugSession> &out_session, std::string &out_err);
    bool LaunchAutoItX(const Oracle &oracle, const DebugLaunchRequest &req,
                       std::shared_ptr<DebugSession> &out_session, std::string &out_err);
    bool LaunchRustDebug(const std::wstring &rust_exe, const std::string &interp_name,
                         const std::string &dialect, const DebugLaunchRequest &req,
                         std::shared_ptr<DebugSession> &out_session, std::string &out_err);
    bool AttachDebug(const DebugAttachRequest &req,
                     std::shared_ptr<DebugSession> &out_session, std::string &out_err);
    std::shared_ptr<DebugSession> GetSession(const std::string &id);
    std::vector<std::shared_ptr<DebugSession>> ListSessions();
    bool TerminateSession(const std::string &id, json::Value &out_summary, std::string &out_err);
    bool DetachSession(const std::string &id, json::Value &out_summary, std::string &out_err);

    void SetSecurityPolicy(const SecurityPolicy &policy) { security_ = policy; }
    const SecurityPolicy &GetSecurityPolicy() const { return security_; }

    uint64_t AddEventListener(EventListener fn);
    void RemoveEventListener(uint64_t id);
    void EmitEvent(const std::string &session_id, const std::string &type, json::Value data);
    std::vector<SessionEvent> RecentEvents(uint64_t since_seq = 0, size_t max_count = 200) const;

    static std::vector<AhkProcessInfo> ListAhkProcesses();

    const std::wstring &hub_dir() const { return hub_dir_; }
    const std::wstring &profiles_dir() const { return profiles_dir_; }

private:
    std::wstring hub_dir_;
    std::wstring profiles_dir_;
    SecurityPolicy security_;
    volatile LONG seq_ = 0;
    volatile LONG dbg_seq_ = 0;
    mutable std::mutex events_mu_;
    uint64_t next_event_seq_ = 1;
    uint64_t next_listener_id_ = 1;
    std::map<uint64_t, EventListener> listeners_;
    std::deque<SessionEvent> recent_events_;
    std::mutex sessions_mu_;
    std::map<std::string, std::shared_ptr<DebugSession>> sessions_;
};

} // namespace hub
