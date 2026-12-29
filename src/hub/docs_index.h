// SPDX-License-Identifier: AGPL-3.0-only
// BM25 search over a runtime-loaded AutoHotkey documentation corpus.
// The corpus is NEVER bundled (AHK docs are GPL-derived; this repo is
// AGPL-3.0-only with zero bundled AHK content). It is fetched at runtime into
// gitignored oracles/docs/ via tools/fetch_docs.py.

#pragma once

#include "../common/json.h"
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hub {

class DocsIndex {
public:
    // Loads our flat corpus format: {"entries":[{name,kind,description,signature,url,dialect}]}.
    bool Load(const std::string &path);
    bool Loaded() const;
    std::string Path() const;
    size_t Count() const;

    json::Value Search(const std::string &query, const std::string &kind, int limit);
    json::Value Categories();
    json::Value ListKind(const std::string &kind, int limit);

private:
    struct Entry {
        std::string name, kind, description, signature, url, dialect;
        std::unordered_map<std::string, double> tf;
        double doc_len = 0.0;
    };
    void Rebuild();

    mutable std::mutex mu_;
    std::vector<Entry> entries_;
    std::unordered_map<std::string, double> idf_;
    double avg_dl_ = 1.0;
    std::string path_;
    bool loaded_ = false;
};

} // namespace hub
