// Embedded loopback HTTP/1.1 + SSE Live Inspector Web UI server for ahk-mcp.exe.

#pragma once

#include "../common/json.h"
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

class DapServer;

class WebUiServer {
public:
    WebUiServer(SessionManager &sessions, ToolRegistry &registry, DapServer *dap = nullptr);
    ~WebUiServer();

    WebUiServer(const WebUiServer &) = delete;
    WebUiServer &operator=(const WebUiServer &) = delete;

    void SetDapServer(DapServer *dap) { dap_ = dap; }

    bool Start(const std::string &host, uint16_t port, std::string &out_err);
    void Stop();

    bool IsRunning() const { return running_.load(); }
    uint16_t Port() const { return bound_port_.load(); }
    std::string Url() const;
    std::string Token() const;

    // Writes or removes `<LOCALAPPDATA>\ahk-mcp\live-hub.json` for editor / monitor discovery.
    static bool WriteLiveHubDiscoveryFile(const std::string &ui_url, uint16_t ui_port,
                                        const std::string &ui_token, uint16_t dap_port);
    static void RemoveLiveHubDiscoveryFile();

private:
    struct HttpClient {
        std::atomic<SOCKET> sock{INVALID_SOCKET};
        std::atomic<bool> done{false};
        std::thread th;
    };

    void AcceptLoop();
    void HandleClient(const std::shared_ptr<HttpClient> &client);
    json::Value BuildSessionSnapshot(const std::string &sid);

    SessionManager &sessions_;
    ToolRegistry &registry_;
    DapServer *dap_ = nullptr;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};
    std::atomic<uint16_t> bound_port_{0};
    SOCKET listen_sock_ = INVALID_SOCKET;
    std::thread accept_thread_;

    mutable std::mutex meta_mu_;
    std::string ui_url_;
    std::string auth_token_;

    std::mutex clients_mu_;
    std::vector<std::shared_ptr<HttpClient>> clients_;
};

} // namespace hub
