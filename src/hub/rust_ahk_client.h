// SPDX-License-Identifier: AGPL-3.0-only
// Clean-room MCP client bridge for communicating with sibling Rust `ahk`
// (`ahk --mcp` over stdio or `ahk --serve` over token-authenticated TCP).

#pragma once

#include "../common/desktop.h"
#include "../common/json.h"
#include "router.h"

#include <winsock2.h>
#include <windows.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace hub {

class RustAhkClient {
public:
    RustAhkClient() = default;
    ~RustAhkClient();

    RustAhkClient(const RustAhkClient &) = delete;
    RustAhkClient &operator=(const RustAhkClient &) = delete;

    void ConfigureStdio(const std::wstring &exe_path);
    void ConfigureTcp(const std::string &host_port, const std::string &token);
    void AutoDiscover(const std::wstring &hub_dir);
    void SetSecurityPolicy(const SecurityPolicy &policy);
    SecurityPolicy GetSecurityPolicy() const;

    bool IsConfigured() const;
    std::wstring ExePath() const;
    json::Value Status();

    json::Value Check(const std::string &source, const std::string &dialect,
                      const std::string &path = std::string());
    json::Value Symbols(const std::string &source, const std::string &dialect);
    json::Value Run(const std::string &source, const std::string &dialect,
                    const std::vector<std::string> &args = {},
                    bool trace = false, uint32_t trace_capacity = 0,
                    DWORD timeout_ms = 0,
                    const std::string &path = std::string());
    json::Value Surface(const std::string &dialect, const std::string &name = std::string());

    static bool ParseRustOracleName(const std::string &name, std::string &out_dialect);

private:
    enum class Mode { None, Stdio, Tcp };

    bool EnsureConnectedLocked(std::string &out_err);
    void DisconnectLocked();
    bool SendLineLocked(const std::string &line, std::string &out_err);
    bool ReadLineLocked(std::string &out_line, std::string &out_err);
    bool RpcCallLocked(const std::string &method, const json::Value &params,
                       json::Value &out_result, std::string &out_err);
    json::Value CallTool(const std::string &tool_name, const json::Value &args);

    mutable std::mutex mu_;
    Mode mode_ = Mode::None;
    std::wstring exe_path_;
    std::string tcp_host_;
    uint16_t tcp_port_ = 7739;
    std::string tcp_token_;

    bool connected_ = false;
    std::string protocol_version_;
    int64_t next_id_ = 1;
    std::string recv_buf_;

    isolation::ScopedDesktop desk_;
    isolation::ScopedJob job_;
    SecurityPolicy policy_;
    HANDLE child_proc_ = nullptr;
    HANDLE pipe_stdin_w_ = nullptr;
    HANDLE pipe_stdout_r_ = nullptr;

    SOCKET sock_ = INVALID_SOCKET;
};

} // namespace hub
