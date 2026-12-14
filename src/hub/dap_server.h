// Debug Adapter Protocol (DAP) server for ahk-mcp.exe (--dap stdio & --dap-tcp Co-Debug).

#pragma once

#include "session.h"
#include "tools.h"

#include <winsock2.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hub {

class DapServer {
public:
    DapServer(SessionManager &sessions, ToolRegistry &registry);
    ~DapServer();

    DapServer(const DapServer &) = delete;
    DapServer &operator=(const DapServer &) = delete;

    // Runs a single DAP session synchronously over stdin/stdout (`Content-Length` framing).
    int RunStdio();

    // Starts a loopback DAP TCP server for VS Code / Antigravity / Cursor / nvim-dap
    // Co-Debugging alongside the active MCP stdio hub.
    bool StartTcpServer(const std::string &host, uint16_t port, std::string &out_err);
    void StopTcpServer();

    bool IsTcpRunning() const { return tcp_running_.load(); }
    uint16_t TcpPort() const { return bound_port_.load(); }

private:
    void AcceptLoop();

    SessionManager &sessions_;
    ToolRegistry &registry_;

    std::atomic<bool> tcp_running_{false};
    std::atomic<bool> tcp_stop_{false};
    std::atomic<uint16_t> bound_port_{0};
    SOCKET listen_sock_ = INVALID_SOCKET;
    std::thread accept_thread_;

    std::mutex conns_mu_;
    struct ActiveConn {
        std::atomic<SOCKET> sock{INVALID_SOCKET};
        std::atomic<bool> done{false};
        std::thread th;
    };
    std::vector<std::shared_ptr<ActiveConn>> active_conns_;
};

} // namespace hub
