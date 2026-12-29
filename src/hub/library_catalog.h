// SPDX-License-Identifier: AGPL-3.0-only
// AutoHotkey library catalog: scan .ahk libraries, extract symbols, fuzzy
// search, and import (copy with attribution; preview by default).
// Stateless per call (no cached mutable state) so it is safe under task workers.

#pragma once

#include "../common/json.h"
#include <functional>
#include <string>
#include <vector>

namespace hub {

class LibraryCatalog {
public:
    // Optional scope-aware symbol provider (e.g. the Rust ahk `symbols` tool).
    // Receives file source, returns {ok, symbols:[{name,kind,line,container,...}]}.
    void SetSymbolProvider(std::function<json::Value(const std::string &)> p) { symbol_provider_ = std::move(p); }
    json::Value List(const json::Value &args);
    json::Value Info(const json::Value &args);
    json::Value Search(const json::Value &args);
    json::Value Import(const json::Value &args);

private:
    struct Symbol { std::string name, kind, container; int line = 0; };
    struct Lib {
        std::string name, path, description, category;
        int64_t size = 0;
        bool scope_aware = false;
        std::vector<Symbol> symbols;
        std::vector<std::string> includes;
    };
    std::vector<std::string> ResolveDirs(const json::Value &args);
    std::vector<Lib> Scan(const std::vector<std::string> &dirs);
    Lib ParseFile(const std::string &path);
    std::function<json::Value(const std::string &)> symbol_provider_;
};

} // namespace hub
