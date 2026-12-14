// Embedded loopback DBGp (Xdebug/AHK) server for ahk-mcp.exe.
// Speaks `<decimal_length>\0<xml>\0` over 127.0.0.1:<ephemeral> cleanly.

#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace hub {

struct XmlNode {
    std::string tag;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::string text;
    std::vector<XmlNode> children;

    std::string attr(const char *name, const char *def = "") const
    {
        for (const auto &kv : attrs)
            if (kv.first == name)
                return kv.second;
        return def;
    }

    const XmlNode *first_child(const char *child_tag) const
    {
        for (const auto &c : children)
            if (c.tag == child_tag)
                return &c;
        return nullptr;
    }
};

struct DbgpProperty {
    std::string name;
    std::string fullname;
    std::string type;
    std::string facet;
    std::string classname;
    std::string address;
    std::string value;
    bool has_children = false;
    int num_children = 0;
    std::vector<DbgpProperty> children;
};

struct DbgpStackFrame {
    int level = 0;
    std::string type;
    std::string filename;
    int lineno = 0;
    std::string where;
};

struct DbgpBreakpoint {
    int id = 0;
    std::string type;
    std::string state;
    std::string filename;
    int lineno = 0;
};

class DbgpServer {
public:
    using StreamCallback = std::function<void(const std::string &stream_type, const std::string &text)>;
    using StateCallback = std::function<void(const std::string &status, const std::string &reason)>;

    DbgpServer();
    ~DbgpServer();

    DbgpServer(const DbgpServer &) = delete;
    DbgpServer &operator=(const DbgpServer &) = delete;

    // Binds to 127.0.0.1:0 and starts listening.
    bool Listen(uint16_t &out_port);
    uint16_t port() const { return port_; }

    // Accepts a single AHK debugger connection and waits for <init>.
    bool Accept(DWORD timeout_ms, std::function<bool()> abort_check = nullptr);
    void Close();

    void SetCallbacks(StreamCallback stream_cb, StateCallback state_cb);

    bool IsConnected() const;
    std::string Status() const;
    std::string LastReason() const;
    std::string InitFileUri() const;

    // Sends a DBGp command and waits for its matching transaction_id response.
    bool Command(const std::string &cmd_line_no_tx, XmlNode &out_resp, DWORD timeout_ms = 10000);

    // Continuation commands (run, step_into, step_over, step_out).
    // If wait_ms > 0, waits up to wait_ms for the target to break or stop.
    bool Continue(const std::string &mode, DWORD wait_ms, bool &out_paused,
                  std::string &out_status, std::string &out_reason, std::string &out_err);

    // Convenience typed helpers
    bool ConfigureDefaults();
    bool Pause(DWORD timeout_ms = 5000);
    bool StopTarget(DWORD timeout_ms = 5000);
    bool Detach(DWORD timeout_ms = 5000);

    bool SetLineBreakpoint(const std::string &file_path, int line, bool temporary, bool enabled,
                           int &out_id, std::string &out_err);
    bool SetExceptionBreakpoint(bool temporary, bool enabled, int &out_id, std::string &out_err);
    bool RemoveBreakpoint(int id, std::string &out_err);
    bool UpdateBreakpoint(int id, const std::string &state, int lineno, std::string &out_err);
    bool ListBreakpoints(std::vector<DbgpBreakpoint> &out, std::string &out_err);

    bool GetStack(std::vector<DbgpStackFrame> &out, std::string &out_err);
    bool GetContext(int context_id, int depth, std::vector<DbgpProperty> &out, std::string &out_err);
    bool GetProperty(const std::string &fullname, int context_id, int depth, DbgpProperty &out, std::string &out_err);
    bool SetProperty(const std::string &fullname, int context_id, int depth,
                     const std::string &type, const std::string &value, std::string &out_err);

    static std::string Base64Encode(const std::string &in);
    static std::string Base64Decode(const std::string &in);
    static std::string EncodeFileUri(const std::string &win_path);
    static std::string DecodeFileUri(const std::string &uri);

private:
    void ReaderLoop();
    void HandlePacket(const std::string &xml);
    bool SendRaw(const std::string &cmd_with_tx);
    int NextTx();

    SOCKET listen_sock_ = INVALID_SOCKET;
    SOCKET client_sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;

    std::thread reader_;
    mutable std::mutex mu_;
    std::mutex write_mu_;
    std::condition_variable cv_;
    bool stopping_ = false;
    bool init_received_ = false;
    std::string init_fileuri_;
    std::string status_ = "starting";
    std::string last_reason_;
    int next_tx_ = 1;
    int pending_cont_tx_ = 0;

    std::map<int, XmlNode> responses_;
    std::set<int> discard_txs_;
    StreamCallback stream_cb_;
    StateCallback state_cb_;
};

bool ParseXml(const std::string &xml, XmlNode &out);

} // namespace hub
