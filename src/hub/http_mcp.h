// SPDX-License-Identifier: AGPL-3.0-only
// Streamable HTTP MCP transport (request/response over POST /mcp).
// Loopback + token by default; remote requires an explicit opt-in. Reuses the
// same ToolRegistry / protocol extensions / task manager as the stdio path,
// without modifying the stdio loop. Server-initiated push notifications over
// SSE are a documented v1 limitation (clients poll tasks/get instead).

#pragma once

#include "../common/json.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <winsock2.h>

namespace hub {

class ToolRegistry;
class ArtifactStore;
class TaskManager;
class UpstreamManager;

class HttpMcpServer {
public:
    HttpMcpServer(ToolRegistry &registry, ArtifactStore &artifacts,
                  TaskManager &tasks, UpstreamManager &upstreams);
    ~HttpMcpServer();
    HttpMcpServer(const HttpMcpServer &) = delete;
    HttpMcpServer &operator=(const HttpMcpServer &) = delete;

    bool Start(const std::string &host, uint16_t port, std::string &out_err);
    void Stop();
    bool IsRunning() const { return running_.load(); }
    uint16_t Port() const { return bound_port_.load(); }
    std::string Token() const;
    std::string Url() const;

private:
    struct Client {
        std::atomic<SOCKET> sock{INVALID_SOCKET};
        std::thread th;
    };
    void AcceptLoop();
    void HandleClient(const std::shared_ptr<Client> &c);
    std::string Dispatch(const std::string &body);

    ToolRegistry &registry_;
    ArtifactStore &artifacts_;
    TaskManager &tasks_;
    UpstreamManager &upstreams_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};
    std::atomic<uint16_t> bound_port_{0};
    SOCKET listen_sock_ = INVALID_SOCKET;
    std::thread accept_thread_;
    mutable std::mutex meta_mu_;
    std::string token_;
    std::string session_id_;
    std::string host_;
    std::mutex clients_mu_;
    std::vector<std::shared_ptr<Client>> clients_;
};

} // namespace hub
