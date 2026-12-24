// SPDX-License-Identifier: AGPL-3.0-only
// Clean-room LSP client for AHK v2 navigation. Treats THQBY's LGPL-3.0 server
// strictly as an external black-box process (never bundled or committed).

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
