// Optional GhydraMCP HATEOAS REST bridge for ahk-mcp.exe.
// Uses WinHTTP; degrades gracefully when no Ghidra / GhydraMCP server is active.

#pragma once

#include "../common/json.h"

#include <cstdint>
#include <mutex>
#include <string>

namespace hub {

class GhydraClient {
public:
    GhydraClient() = default;

    void SetConfiguredUrl(const std::string &url);

    // Checks connectivity (explicit URL -> GHYDRA_MCP_URL -> 127.0.0.1:8192..8207 probe).
    // Always returns {ok: true, connected: bool, ...}; never fails the hub when offline.
    json::Value Status(bool rescan = false);

    // Converts a runtime VA (or RVA if runtime_base == 0) into Ghidra's imageBase coordinate space.
    uint64_t RebaseAddress(uint64_t runtime_va, uint64_t runtime_base) const;

    // Decompiles a function by hex address (rebased if runtime_base > 0) or FQN / symbol name.
    json::Value Decompile(const std::string &target, uint64_t runtime_base = 0);

    // Queries xrefs to/from an address or matches strings in GhydraMCP.
    json::Value Xrefs(const std::string &target, uint64_t runtime_base = 0, const std::string &direction = "to");

    // Pushes VEH crash telemetry comments + AHK line attribution into Ghidra at fault & backtrace VAs.
    json::Value SyncCrash(const json::Value &crash_report);

    // Synthesizes a Tier-1 profile JSON skeleton from GhydraMCP program metadata, functions, and strings.
    json::Value DiscoverProfile(const std::string &oracle_name, uint64_t expected_sha256_present = 0);

private:
    bool EnsureConnected(bool force_rescan, std::string &out_err);
    bool HttpJson(const std::string &method, const std::string &path_and_query,
                  const std::string &body, uint32_t timeout_ms,
                  int &out_status, json::Value &out_json, std::string &out_err) const;
    bool ProbeUrl(const std::string &candidate_url, uint32_t timeout_ms, json::Value &out_ver) const;

    mutable std::mutex mu_;
    std::string configured_url_;
    std::string active_url_;
    mutable bool connected_ = false;
    uint64_t ghidra_image_base_ = 0x140000000ULL;
    std::string program_name_;
    std::string plugin_version_;
};

} // namespace hub
