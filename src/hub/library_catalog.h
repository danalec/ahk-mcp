// SPDX-License-Identifier: Apache-2.0
// AutoHotkey library catalog: scan .ahk libraries, extract symbols, fuzzy
// search, and import (copy with attribution; preview by default).
// Stateless per call (no cached mutable state) so it is safe under task workers.

#pragma once

#include "../common/json.h"
#include <string>
#include <vector>

namespace hub {

class LibraryCatalog {
public:
    json::Value List(const json::Value &args);
    json::Value Info(const json::Value &args);
    json::Value Search(const json::Value &args);
    json::Value Import(const json::Value &args);

private:
    struct Symbol { std::string name, kind, container; int line = 0; };
    struct Lib {
        std::string name, path, description, category;
        int64_t size = 0;
        std::vector<Symbol> symbols;
        std::vector<std::string> includes;
    };
    std::vector<std::string> ResolveDirs(const json::Value &args);
    std::vector<Lib> Scan(const std::vector<std::string> &dirs);
    Lib ParseFile(const std::string &path);
};

} // namespace hub
