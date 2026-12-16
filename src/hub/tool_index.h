// SPDX-License-Identifier: Apache-2.0
// Progressive Tool Discovery & BM25/Semantic Tool RAG index for ahk-mcp.exe.

#pragma once

#include "../common/json.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hub {

// Shared identifier-aware tokenizer (splits snake_case, camelCase, dots, __, punctuation).
std::vector<std::string> TokenizeForSearch(const std::string &text);

struct RagConfig {
    std::string mode = "auto"; // "auto" | "bm25" | "hybrid"
    std::string embed_url;
    std::string embed_model = "text-embedding-local";
    int top_k = 8;
    DWORD timeout_ms = 2500;
};

struct IndexedTool {
    std::string name;
    std::string source;   // "builtin" or upstream name
    std::string exposure; // "direct" or "deferred"
    std::string description;
    std::vector<std::string> required;
    std::vector<std::string> params;
    json::Value input_schema;
    std::string extra_tags;
};

class ToolIndex {
public:
    ToolIndex() = default;

    void Configure(const RagConfig &cfg);
    void ConfigureFromJson(const json::Value &rag_obj);
    RagConfig Config() const;

    void MarkDirty() { dirty_.store(true); }
    bool IsDirty() const { return dirty_.load(); }
    uint64_t CatalogHash() const;
    size_t TotalIndexed() const;

    // Rebuilds index if catalog changed; no-op when catalog hash matches.
    void Rebuild(std::vector<IndexedTool> tools);

    // Executes tool_search query. Thread-safe.
    json::Value Search(const json::Value &args);

private:
    struct DocEntry {
        IndexedTool meta;
        std::string name_lower;
        std::string source_lower;
        std::string search_text; // compact concatenation for optional embedding
        std::unordered_map<std::string, double> tf; // field-weighted term frequencies
        double doc_len = 0.0;
    };

    bool TrySemanticRerank(const std::string &query,
                           uint64_t snap_hash,
                           const std::vector<DocEntry> &docs_snap,
                           std::vector<std::vector<float>> &cached_vecs_snap,
                           const std::vector<size_t> &candidate_indices,
                           std::vector<double> &out_cos_scores);

    mutable std::mutex mu_;
    RagConfig cfg_;
    std::atomic<bool> dirty_{true};
    uint64_t catalog_hash_ = 0;
    std::vector<DocEntry> docs_;
    std::unordered_map<std::string, double> idf_;
    double avg_doc_len_ = 1.0;

    // Cached catalog embeddings keyed by catalog_hash_ + embed_url + embed_model
    uint64_t embed_cache_hash_ = 0;
    std::string embed_cache_key_;
    std::vector<std::vector<float>> doc_embeddings_;
    uint64_t embed_backoff_until_ms_ = 0;
};

} // namespace hub
