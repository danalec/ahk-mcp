// SPDX-License-Identifier: Apache-2.0
// Clean-room LSP client for source navigation (AHK v2 via THQBY's server).
//
// Written from the Language Server Protocol specification only. The language
// server (THQBY vscode-autohotkey2-lsp, LGPL-3.0) is treated strictly as a
// black box spawned as a separate process — the same arm's-length pattern used
// for the GPL AutoHotkey oracles. It is never bundled or committed; it is
// user-installed or runtime-fetched into gitignored oracles/lsp/. No server
// source is read or copied. When no server is available, an approximate
// text-search fallback is used and clearly marked.

#pragma once

#include "../common/json.h"
#include <string>

namespace hub {

class LspClient {
public:
    LspClient();
    ~LspClient();
    LspClient(const LspClient &) = delete;
    LspClient &operator=(const LspClient &) = delete;

    // action: symbols | definition | references | hover | workspace_symbols | rename
    json::Value Navigate(const json::Value &args, bool sanitize_env);
    json::Value Status();

private:
    struct Impl;
    Impl *impl_;
};

} // namespace hub
