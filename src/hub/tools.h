// MCP tool schemas and dispatchers for ahk-mcp.exe.

#pragma once

#include "../common/json.h"
#include "artifact_store.h"
#include "dag.h"
#include "docs_index.h"
#include "ghydra_client.h"
#include "library_catalog.h"
#include "lsp_client.h"
#include "path_policy.h"
#include "router.h"
#include "rust_ahk_client.h"
#include "session.h"
#include "tool_index.h"
#include "uia_inspector.h"
#include "upstream.h"
#include <map>
#include <set>
#include <string>
#include <atomic>
#include <memory>
#include <thread>

namespace hub {

class WebUiServer;
class DapServer;

enum class ToolProfile { Full, Compact };

class ToolRegistry {
public:
    ToolRegistry(OracleRouter &router, SessionManager &sessions,
                 GhydraClient *ghydra = nullptr, RustAhkClient *rust_ahk = nullptr,
                 UpstreamManager *upstreams = nullptr);
    ~ToolRegistry();

    void SetToolProfile(ToolProfile profile) { tool_profile_ = profile; }
    ToolProfile GetToolProfile() const { return tool_profile_; }
    void SetContextLayer(ToolIndex *tool_index, ArtifactStore *artifacts, DagExecutor *dag)
    {
        tool_index_ = tool_index;
        artifacts_ = artifacts;
        dag_ = dag;
    }
    void SetLiveHubServers(WebUiServer *web_ui, DapServer *dap_server)
    {
        web_ui_ = web_ui;
        dap_server_ = dap_server;
    }

    json::Value AllToolsList() const;
    json::Value ToolsList() const;
    json::Value CallTool(const std::string &name, const json::Value &args);
    json::Value DispatchAnyTool(const std::string &name, const json::Value &args, DWORD timeout_ms = 0);
    void SetSecurityPolicy(const SecurityPolicy &policy) { security_ = policy; router_.SetLockConfig(policy.lock_config); }
    void ConfigureToolSettings(const std::set<std::string> &disabled,
                               const std::map<std::string, std::string> &aliases);
    void ConfigurePathPolicy(const std::vector<std::string> &extra_roots);

    static bool IsCompactCoreTool(const std::string &name);

    // Read-only docs resource view (used by the protocol resource handlers).
    json::Value DocsResource(const std::string &kind);
    // Prometheus text-format metrics from the usage counters.
    std::string PrometheusMetrics();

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
    json::Value ToolDebugProcesses(const json::Value &args);
    json::Value ToolTimelineRead(const json::Value &args);
    json::Value ToolTraceExport(const json::Value &args);
    json::Value ToolDebugUi(const json::Value &args);
    json::Value ToolSymbolsList(const json::Value &args);
    json::Value ToolRuntimeInspect(const json::Value &args);
    json::Value ToolGuiRender(const json::Value &args);
    json::Value ToolKeyHistory(const json::Value &args);
    json::Value ToolEval(const json::Value &args);
    json::Value AutoItxFallbackEval(const std::string &expr, const json::Value *vars);
    json::Value ToolAutoItX(const json::Value &args);
    json::Value ToolCall(const json::Value &args);
    json::Value ToolWatchpointSet(const json::Value &args);
    json::Value ToolWatchpointRemove(const json::Value &args);
    json::Value ToolDiffTrace(const json::Value &args);
    json::Value ToolMemoryRead(const json::Value &args);
    json::Value ToolModulesList(const json::Value &args);
    json::Value ToolRustAhkSurface(const json::Value &args);
    json::Value ToolProbeMatrix(const json::Value &args);

    json::Value ToolUiaWindows(const json::Value &args);
    json::Value ToolUiaTree(const json::Value &args);
    json::Value ToolUiaFind(const json::Value &args);
    json::Value ToolUiaElement(const json::Value &args);
    json::Value ToolUiaUnderCursor(const json::Value &args);
    json::Value ToolUiaHighlight(const json::Value &args);
    json::Value ToolNavigate(const json::Value &args);
    json::Value ToolDocSearch(const json::Value &args);
    json::Value ToolLibraryList(const json::Value &args);
    json::Value ToolLibraryInfo(const json::Value &args);
    json::Value ToolLibrarySearch(const json::Value &args);
    json::Value ToolLibraryImport(const json::Value &args);
    json::Value ToolToolSettings(const json::Value &args);
    json::Value ToolAnalytics(const json::Value &args);
    json::Value ToolFileView(const json::Value &args);
    json::Value ToolFileList(const json::Value &args);
    json::Value ToolFileCreate(const json::Value &args);
    json::Value ToolFileEdit(const json::Value &args);
    json::Value ToolActiveFile(const json::Value &args);
    json::Value ToolVscodeOpen(const json::Value &args);
    json::Value ToolVscodeProblems(const json::Value &args);
    json::Value ToolWatchValidate(const json::Value &args);
    json::Value DispatchBuiltin(const std::string &name, const json::Value &args);
    void RecordCall(const std::string &name, const json::Value &res, uint64_t ms);

    json::Value ToolGhydraStatus(const json::Value &args);
    json::Value ToolGhydraDecompile(const json::Value &args);
    json::Value ToolGhydraXrefs(const json::Value &args);
    json::Value ToolGhydraSyncCrash(const json::Value &args);
    json::Value ToolGhydraDiscoverProfile(const json::Value &args);

    json::Value ToolToolSearch(const json::Value &args);
    json::Value ToolToolCall(const json::Value &args);
    json::Value ToolArtifactQuery(const json::Value &args);
    json::Value ToolPipelineRun(const json::Value &args);

    json::Value BuildOracleEntryJson(const Oracle &o) const;
    json::Value BuildOraclesMapJson() const;
    json::Value BuildLatestChecksumsJson() const;
    json::Value BuildHashOverridesJson() const;

    OracleRouter &router_;
    SessionManager &sessions_;
    GhydraClient *ghydra_ = nullptr;
    RustAhkClient *rust_ahk_ = nullptr;
    UpstreamManager *upstreams_ = nullptr;
    ToolProfile tool_profile_ = ToolProfile::Full;
    ToolIndex *tool_index_ = nullptr;
    ArtifactStore *artifacts_ = nullptr;
    DagExecutor *dag_ = nullptr;
    WebUiServer *web_ui_ = nullptr;
    DapServer *dap_server_ = nullptr;
    SecurityPolicy security_;
    UiaInspector uia_;
    LspClient lsp_;
    DocsIndex docs_;
    LibraryCatalog libs_;

    struct ToolStat { int64_t calls = 0, success = 0, fail = 0, total_ms = 0; };
    mutable std::mutex settings_mu_;
    std::set<std::string> disabled_;
    std::map<std::string, std::string> aliases_;
    mutable std::mutex stats_mu_;
    std::map<std::string, ToolStat> stats_;
    PathPolicy paths_;
    std::string active_file_;

    struct WatchEntry {
        std::thread th;
        std::atomic<bool> stop{false};
        std::string file;
        json::Value last;
        int64_t last_ms = 0;
    };
    std::mutex watch_mu_;
    std::map<std::string, std::unique_ptr<WatchEntry>> watches_;
};

} // namespace hub
