// SPDX-License-Identifier: Apache-2.0
// Ephemeral RAM Artifact Store (LRU bounded) & Session RAG for ahk-mcp.exe.

#pragma once

#include "../common/json.h"

#include <windows.h>
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hub {

// Resolves a JSON dot/bracket/slice path (e.g. "crashReport.registers", "events[0..5]",
// "results[-1].name") against `root`. Reused by both ArtifactStore and DagExecutor.
bool ResolveJsonPath(const json::Value &root, const std::string &path,
                     json::Value &out_val, std::string &out_err);

// Normalizes a raw MCP CallToolResult from an upstream server into a queryable JSON payload.
json::Value BuildUpstreamArtifactPayload(const std::string &tool_name, const json::Value &raw_mcp_result);

struct ArtifactConfig {
    size_t max_inline_bytes = 0;                 // 0 = auto-spill disabled
    size_t max_total_bytes = 64ULL * 1024 * 1024; // 64 MiB default RAM cap
    std::wstring persist_dir;                    // optional directory for .json handoff
};

class ArtifactStore {
public:
    ArtifactStore() = default;

    void Configure(const ArtifactConfig &cfg);
    void ConfigureFromJson(const json::Value &artifacts_obj, bool compact_profile);
    ArtifactConfig Config() const;

    bool ShouldSpill(const std::string &tool_name, size_t serialized_bytes) const;

    // Stores payload directly and returns its artifact ID (e.g. "art-0001").
    std::string Put(const std::string &tool_name, json::Value payload,
                    size_t serialized_bytes = 0, bool persist = false,
                    std::string *out_persisted_path = nullptr);

    // Spills payload into the store if above threshold and not forced inline.
    // Returns true and populates `out_envelope` when spilled.
    bool MaybeSpill(const std::string &tool_name, const json::Value &payload,
                    const std::string &serialized_json, bool force_inline,
                    json::Value &out_envelope);

    bool Get(const std::string &id, json::Value &out_payload, std::string *out_tool = nullptr);
    bool Remove(const std::string &id);

    // Executes `artifact_query` MCP tool.
    json::Value Query(const json::Value &args);

private:
    struct Entry {
        std::string id;
        std::string tool;
        json::Value payload;
        size_t bytes = 0;
        uint64_t created_ms = 0;
        std::string persisted_path;
        std::list<std::string>::iterator lru_it;
    };

    bool EnsurePersistDir(const std::wstring &dir) const;
    bool WriteArtifactFile(const std::wstring &dir, const Entry &e, std::string &out_path) const;
    bool TryLoadFromDiskLocked(const std::string &id, Entry &out_entry) const;
    void EvictIfNeededLocked();
    std::string PutLocked(const std::string &tool_name, json::Value payload,
                          size_t serialized_bytes, bool persist,
                          std::string *out_persisted_path);

    mutable std::mutex mu_;
    ArtifactConfig cfg_;
    uint64_t next_seq_ = 0;
    size_t total_bytes_ = 0;
    uint64_t evictions_ = 0;
    std::list<std::string> lru_; // front = MRU, back = LRU
    std::unordered_map<std::string, Entry> map_;
};

} // namespace hub
