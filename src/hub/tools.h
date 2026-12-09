// MCP tool schemas and dispatchers for ahk-mcp.exe.

#pragma once

#include "../common/json.h"
#include "ghydra_client.h"
#include "router.h"
#include "rust_ahk_client.h"
#include "session.h"
#include "upstream.h"
#include <string>

namespace hub {

class ToolRegistry {
public:
    ToolRegistry(OracleRouter &router, SessionManager &sessions,
                 GhydraClient *ghydra = nullptr, RustAhkClient *rust_ahk = nullptr,
                 UpstreamManager *upstreams = nullptr);

    json::Value ToolsList() const;
    json::Value CallTool(const std::string &name, const json::Value &args);
    void SetSecurityPolicy(const SecurityPolicy &policy) { security_ = policy; }

private:
    json::Value ToolVersion(const json::Value &args);
    json::Value ToolOracleConfig(const json::Value &args);
    json::Value ToolUpstreamConfig(const json::Value &args);
    json::Value ToolUpstreamCall(const json::Value &args);
    json::Value ToolCheck(const json::Value &args);
    json::Value ToolRun(const json::Value &args);

    json::Value ToolDebugLaunch(const json::Value &args);
    json::Value ToolDebugTerminate(const json::Value &args);
    json::Value ToolDebugSessions(const json::Value &args);
    json::Value ToolDebugContinue(const json::Value &args);
    json::Value ToolDebugPause(const json::Value &args);
    json::Value ToolDebugStep(const json::Value &args);
    json::Value ToolBreakpointSet(const json::Value &args);
    json::Value ToolBreakpointList(const json::Value &args);
    json::Value ToolBreakpointRemove(const json::Value &args);
    json::Value ToolBreakpointUpdate(const json::Value &args);
    json::Value ToolStackGet(const json::Value &args);
    json::Value ToolVarsGet(const json::Value &args);
    json::Value ToolVarSet(const json::Value &args);

    json::Value ToolTraceControl(const json::Value &args);
    json::Value ToolTraceRead(const json::Value &args);
    json::Value ToolProfileGet(const json::Value &args);

    json::Value ToolDebugAttach(const json::Value &args);
    json::Value ToolDebugDetach(const json::Value &args);
    json::Value ToolSymbolsList(const json::Value &args);
    json::Value ToolRuntimeInspect(const json::Value &args);
    json::Value ToolEval(const json::Value &args);
    json::Value ToolCall(const json::Value &args);
    json::Value ToolWatchpointSet(const json::Value &args);
    json::Value ToolWatchpointRemove(const json::Value &args);
    json::Value ToolDiffTrace(const json::Value &args);
    json::Value ToolMemoryRead(const json::Value &args);
    json::Value ToolModulesList(const json::Value &args);
    json::Value ToolRustAhkSurface(const json::Value &args);
    json::Value ToolProbeMatrix(const json::Value &args);

    json::Value ToolGhydraStatus(const json::Value &args);
    json::Value ToolGhydraDecompile(const json::Value &args);
    json::Value ToolGhydraXrefs(const json::Value &args);
    json::Value ToolGhydraSyncCrash(const json::Value &args);
    json::Value ToolGhydraDiscoverProfile(const json::Value &args);

    json::Value BuildOracleEntryJson(const Oracle &o) const;
    json::Value BuildOraclesMapJson() const;
    json::Value BuildLatestChecksumsJson() const;
    json::Value BuildHashOverridesJson() const;

    OracleRouter &router_;
    SessionManager &sessions_;
    GhydraClient *ghydra_ = nullptr;
    RustAhkClient *rust_ahk_ = nullptr;
    UpstreamManager *upstreams_ = nullptr;
    SecurityPolicy security_;
};

} // namespace hub
