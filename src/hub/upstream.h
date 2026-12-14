// SPDX-License-Identifier: Apache-2.0
// Generic upstream MCP client + aggregator for ahk-mcp.exe.
//
// Lets the hub connect to arbitrary third-party MCP servers (stdio, newline
// JSON-RPC over TCP, or Streamable HTTP) and re-expose their tools under a
// `<prefix>__<tool>` namespace, forwarding `tools/call` verbatim.

#pragma once

#include "../common/desktop.h"
#include "../common/json.h"

#include <winsock2.h>
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hub {

struct UpstreamSecurityConfig {
    isolation::JobPolicy job;
    bool sanitize_env = true;
    size_t max_frame_bytes = 16ULL * 1024 * 1024;
};

struct UpstreamTool {
    std::string exposed;   // "<prefix>__<tool>"
    std::string original;  // upstream tool name
    json::Value definition; // rewritten tool definition (name/description)
};

struct UpstreamToolMeta {
    std::string exposed;
    std::string original;
    std::string upstream;
    std::string exposure; // "direct" | "deferred"
    json::Value definition;
};

class UpstreamClient {
public:
    // Parses a spec object (mcpServers-compatible). Returns nullptr + err on failure.
    static std::unique_ptr<UpstreamClient> Create(const std::string &name, const json::Value &spec,
                                                  int hub_depth, std::string &err,
                                                  const UpstreamSecurityConfig &sec = UpstreamSecurityConfig{});
    void SetSecurityConfig(const UpstreamSecurityConfig &sec)
    {
        std::lock_guard<std::mutex> lock(mu_);
        sec_ = sec;
    }
    ~UpstreamClient();

    UpstreamClient(const UpstreamClient &) = delete;
    UpstreamClient &operator=(const UpstreamClient &) = delete;

    const std::string &Name() const { return name_; }
    const std::string &Prefix() const { return prefix_; }
    const json::Value &Spec() const { return spec_; }
    bool Enabled() const { return enabled_; }
    DWORD StartupTimeoutMs() const { return startup_timeout_ms_; }
    const std::string &Exposure() const { return exposure_; }
    std::string EffectiveExposure(bool compact_profile) const;

    // Connects, performs initialize + notifications/initialized, and lists tools.
    bool Start(std::string &err);
    void Stop();
    // Clears the stopped flag so Start() may reconnect after Stop().
    void Revive();
    bool RefreshTools(std::string &err);

    // Forwards tools/call; `out_result` is the raw MCP CallToolResult.
    bool CallTool(const std::string &tool, const json::Value &args, DWORD timeout_ms,
                  json::Value &out_result, std::string &err);

    std::vector<UpstreamTool> Tools() const;
    json::Value Status() const;

    // Invoked (from an internal thread) when the upstream emits tools/list_changed.
    void SetToolsChangedCallback(std::function<void(const std::string &)> cb) { on_tools_changed_ = std::move(cb); }

private:
    enum class Transport { Stdio, Tcp, Http };

    UpstreamClient() = default;

    bool ConnectLocked(std::string &err);
    void DisconnectLocked();
    bool RpcLocked(const std::string &method, const json::Value &params, DWORD timeout_ms,
                   json::Value &out_result, std::string &err);
    bool NotifyLocked(const std::string &method, const json::Value &params, std::string &err);
    bool ListToolsLocked(std::string &err);
    bool StartLocked(std::string &err);
    bool SendLine(const std::string &line, std::string &err);

    // Stdio / TCP reader
    void ReaderLoop(HANDLE pipe, SOCKET sock);
    void StderrLoop(HANDLE pipe);
    void HandleIncoming(const std::string &line);

    // Streamable HTTP
    bool HttpPost(const std::string &body, int64_t want_id, DWORD timeout_ms,
                  json::Value &out_msg, bool &out_has_msg, std::string &err);
    void HandleServerMessage(const json::Value &msg);

    std::string name_;
    std::string prefix_;
    json::Value spec_;
    Transport transport_ = Transport::Stdio;
    bool enabled_ = true;
    int hub_depth_ = 0;
    std::string exposure_; // "" (inherit) | "direct" | "deferred"
    UpstreamSecurityConfig sec_;

    // stdio spec
    std::wstring command_line_;
    std::wstring cwd_;
    std::vector<std::pair<std::wstring, std::wstring>> env_;
    // tcp spec
    std::string tcp_host_;
    uint16_t tcp_port_ = 0;
    std::string tcp_token_;
    // http spec
    std::wstring http_host_;
    std::wstring http_path_;
    uint16_t http_port_ = 0;
    bool http_secure_ = false;
    std::vector<std::pair<std::string, std::string>> http_headers_;
    std::string http_session_id_;

    std::vector<std::string> include_;
    std::vector<std::string> exclude_;
    DWORD timeout_ms_ = 120000;
    DWORD startup_timeout_ms_ = 20000;

    std::function<void(const std::string &)> on_tools_changed_;

    // Serializes connect / RPC / refresh.
    std::mutex call_mu_;

    // Protects state below + response map.
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool connected_ = false;
    bool dead_ = false;
    bool stopping_ = false;
    int64_t next_id_ = 1;
    std::map<int64_t, json::Value> responses_;
    std::string protocol_version_;
    json::Value server_info_;
    std::string last_error_;
    std::string stderr_tail_;
    std::vector<UpstreamTool> tools_;
    int restarts_ = 0;

    // OS resources
    isolation::ScopedJob job_;
    HANDLE child_proc_ = nullptr;
    DWORD child_pid_ = 0;
    HANDLE pipe_in_w_ = nullptr;
    HANDLE pipe_out_r_ = nullptr;
    HANDLE pipe_err_r_ = nullptr;
    SOCKET sock_ = INVALID_SOCKET;
    std::mutex write_mu_;
    std::thread reader_;
    std::thread stderr_reader_;
    void *http_session_ = nullptr; // HINTERNET
    void *http_connect_ = nullptr; // HINTERNET
};

class UpstreamManager {
public:
    UpstreamManager() = default;
    ~UpstreamManager();

    void SetHubDepth(int depth) { hub_depth_ = depth; }
    int HubDepth() const { return hub_depth_; }
    void SetCompactProfile(bool compact);
    bool CompactProfile() const;
    void SetSecurityConfig(const UpstreamSecurityConfig &sec);
    void SetReservedNames(std::vector<std::string> names) { reserved_ = std::move(names); }
    void SetToolsChangedNotifier(std::function<void()> fn) { notifier_ = std::move(fn); }
    void SetCatalogChangedCallback(std::function<void()> cb) { catalog_cb_ = std::move(cb); }

    // Adds (or replaces) an upstream definition. When `start_now` is true it connects
    // synchronously (bounded by startupTimeoutMs); otherwise StartAllAsync connects it.
    bool Add(const std::string &name, const json::Value &spec, bool start_now, std::string &err);
    bool Remove(const std::string &name);
    bool Restart(const std::string &name, std::string &err);
    bool Refresh(const std::string &name, std::string &err);

    // Loads `upstreams` / `mcpServers` objects ({name: spec}) without connecting.
    void LoadFromJson(const json::Value &obj, std::vector<std::string> &warnings);
    void StartAllAsync();
    void WaitInitial(DWORD max_ms);

    bool IsUpstreamTool(const std::string &exposed) const;
    void AppendTools(json::Value &tools_array) const;
    std::vector<UpstreamToolMeta> AllToolsMeta() const;
    // Returns a raw MCP CallToolResult (never throws; errors become isError results).
    json::Value CallExposed(const std::string &exposed, const json::Value &args, DWORD timeout_ms = 0);
    bool CallDirect(const std::string &name, const std::string &tool, const json::Value &args,
                    DWORD timeout_ms, json::Value &out_result, std::string &err);

    json::Value StatusJson(bool include_tools) const;
    json::Value SpecsJson() const;
    bool SaveToConfig(const std::wstring &path, std::string &err) const;
    std::vector<std::string> Names() const;
    std::vector<std::string> Warnings() const
    {
        std::lock_guard<std::mutex> lock(mu_);
        return warnings_;
    }
    void AddWarning(const std::string &w);

    void StopAll();
    void NotifyIfToolsChanged();

private:
    struct StarterTask {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };

    std::string ToolSignatureLocked() const;
    std::shared_ptr<UpstreamClient> FindLocked(const std::string &name) const;
    void LaunchRefresh(const std::string &name);
    void SpawnStarterLocked(std::function<void()> fn);
    void PruneStartersLocked();

    mutable std::mutex mu_;
    std::vector<std::shared_ptr<UpstreamClient>> clients_;
    std::vector<StarterTask> starters_;
    std::condition_variable start_cv_;
    int pending_starts_ = 0;
    int hub_depth_ = 0;
    bool compact_profile_ = false;
    std::vector<std::string> reserved_;
    std::vector<std::string> warnings_;
    UpstreamSecurityConfig sec_;
    std::function<void()> notifier_;
    std::function<void()> catalog_cb_;
    std::string last_signature_;
};

} // namespace hub
