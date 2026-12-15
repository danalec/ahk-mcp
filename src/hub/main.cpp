// ahk-mcp.exe
//
// MCP JSON-RPC 2.0 stdio supervisor for unmodified AutoHotkey binaries.
// Owns stdio framing, multi-oracle routing, isolated desktops, Job Objects,
// DBGp loopback debugging, memory trace/profile aggregation, and optional GhydraMCP.

#include "../common/desktop.h"
#include "../common/encoding.h"
#include "../common/json.h"
#include "artifact_store.h"
#include "dag.h"
#include "dap_server.h"
#include "ghydra_client.h"
#include "router.h"
#include "rust_ahk_client.h"
#include "session.h"
#include "tool_index.h"
#include "tools.h"
#include "upstream.h"
#include "web_ui.h"

#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

namespace {

HANDLE g_standalone_stop_ev = nullptr;

BOOL WINAPI StandaloneCtrlHandler(DWORD ctrl_type)
{
    switch (ctrl_type)
    {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        if (g_standalone_stop_ev)
            SetEvent(g_standalone_stop_ev);
        return TRUE;
    default:
        return FALSE;
    }
}

using enc::DirOf;
using enc::EnvW;
using enc::FileExistsW;
using enc::TrimAscii;

std::wstring SelfExe()
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)_countof(buf));
    return std::wstring(buf, (size_t)n);
}

class BufferedStdinReader {
public:
    explicit BufferedStdinReader(size_t max_frame_bytes = 16ULL * 1024 * 1024)
        : buf_(65536, '\0'),
          max_frame_bytes_(std::max<size_t>(4096, max_frame_bytes)) {}

    bool ReadLine(std::string &line, bool &oversized)
    {
        line.clear();
        oversized = false;
        HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
        if (!h || h == INVALID_HANDLE_VALUE)
            return false;

        for (;;)
        {
            if (pos_ < len_)
            {
                const char *start = buf_.data() + pos_;
                size_t avail = len_ - pos_;
                const void *nl = memchr(start, '\n', avail);
                if (nl)
                {
                    size_t take = (const char *)nl - start;
                    if (!oversized)
                    {
                        if (line.size() + take > max_frame_bytes_)
                        {
                            oversized = true;
                            line.clear();
                        }
                        else
                        {
                            line.append(start, take);
                            if (!line.empty() && line.back() == '\r')
                                line.pop_back();
                        }
                    }
                    pos_ += take + 1;
                    return true;
                }
                if (!oversized)
                {
                    if (line.size() + avail > max_frame_bytes_)
                    {
                        oversized = true;
                        line.clear();
                    }
                    else
                    {
                        line.append(start, avail);
                    }
                }
                pos_ = len_;
            }

            DWORD got = 0;
            if (!ReadFile(h, buf_.data(), (DWORD)buf_.size(), &got, nullptr) || got == 0)
            {
                if (!oversized && !line.empty() && line.back() == '\r')
                    line.pop_back();
                return oversized || !line.empty();
            }
            pos_ = 0;
            len_ = (size_t)got;
        }
    }

private:
    std::string buf_;
    size_t pos_ = 0;
    size_t len_ = 0;
    size_t max_frame_bytes_;
};

std::mutex g_stdout_mu;

void WriteLineStdout(const std::string &line)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE)
        return;
    std::string out = line + "\n";
    std::lock_guard<std::mutex> lock(g_stdout_mu);
    const char *p = out.data();
    size_t left = out.size();
    while (left > 0)
    {
        DWORD chunk = left > 0x100000u ? 0x100000u : (DWORD)left;
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0)
            break;
        p += written;
        left -= written;
    }
    FlushFileBuffers(h);
}

bool ParseBoolStr(const std::string &s, bool def)
{
    std::string low = enc::ToLowerAscii(TrimAscii(s));
    if (low == "1" || low == "true" || low == "yes" || low == "on")
        return true;
    if (low == "0" || low == "false" || low == "no" || low == "off")
        return false;
    return def;
}

bool ReadTrimmedFileW(const std::wstring &path, std::string &out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 64 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    bool ok = ReadFile(h, &out[0], (DWORD)out.size(), &rd, nullptr) != FALSE;
    CloseHandle(h);
    if (!ok)
        return false;
    out.resize((size_t)rd);
    out = TrimAscii(out);
    return !out.empty();
}

// Converts a `--upstream name=<value>` value into an upstream spec object.
json::Value UpstreamSpecFromCli(const std::string &value)
{
    json::Value spec = json::Value::Object();
    if (!value.empty() && value[0] == '{')
    {
        json::Value parsed;
        if (json::Parse(value, parsed) && parsed.IsObject())
            return parsed;
    }
    std::string low = enc::ToLowerAscii(value);
    if (low.rfind("http://", 0) == 0 || low.rfind("https://", 0) == 0)
        spec.Set("url", json::Value::String(value));
    else if (low.rfind("tcp://", 0) == 0)
        spec.Set("tcp", json::Value::String(value.substr(6)));
    else
        spec.Set("commandLine", json::Value::String(value));
    return spec;
}

bool ParseHostPortArg(const std::string &spec, std::string &out_host, uint16_t &out_port)
{
    std::string s = TrimAscii(spec);
    if (s.empty())
        return false;
    size_t col = s.rfind(':');
    if (col != std::string::npos)
    {
        out_host = TrimAscii(s.substr(0, col));
        int p = atoi(TrimAscii(s.substr(col + 1)).c_str());
        if (p < 0 || p > 65535) return false;
        out_port = (uint16_t)p;
        return true;
    }
    out_host = "127.0.0.1";
    int p = atoi(s.c_str());
    if (p < 0 || p > 65535) return false;
    out_port = (uint16_t)p;
    return true;
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    std::wstring hub_dir = DirOf(SelfExe());
    std::wstring profiles_dir = hub_dir + L"\\..\\profiles";
    std::wstring config_path;
    bool explicit_config = false;
    std::string cli_tool_profile;
    bool has_cli_max_inline = false;
    size_t cli_max_inline = 0;
    bool has_cli_max_artifact = false;
    size_t cli_max_artifact = 0;
    bool dap_stdio = false;
    bool has_dap_tcp = false;
    std::string dap_tcp_spec = "127.0.0.1:4711";
    bool has_web_ui = false;
    std::string web_ui_spec = "127.0.0.1:7331";
    bool co_debug = false;
    bool standalone_ui = false;
    bool open_browser = false;
    std::string ui_theme;
    std::wstring cli_artifacts_dir;
    for (int i = 1; i < argc; ++i)
    {
        std::wstring a = argv[i];
        if (a == L"--dap")
        {
            dap_stdio = true;
            continue;
        }
        if (a == L"--co-debug")
        {
            co_debug = true;
            continue;
        }
        if (a == L"--standalone" || a == L"--serve")
        {
            standalone_ui = true;
            continue;
        }
        if (a == L"--open")
        {
            open_browser = true;
            continue;
        }
        if (a == L"--dap-tcp")
        {
            has_dap_tcp = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-')
                dap_tcp_spec = enc::WideToUtf8(argv[++i]);
            continue;
        }
        if (a == L"--ui")
        {
            has_web_ui = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-')
                web_ui_spec = enc::WideToUtf8(argv[++i]);
            continue;
        }
        if (i + 1 >= argc)
            continue;
        if (a == L"--profiles-dir")
            profiles_dir = argv[++i];
        else if (a == L"--config")
        {
            config_path = argv[++i];
            explicit_config = true;
        }
        else if (a == L"--tool-profile")
            cli_tool_profile = enc::ToLowerAscii(enc::WideToUtf8(argv[++i]));
        else if (a == L"--max-inline-bytes")
        {
            cli_max_inline = (size_t)std::max<long long>(0, _wtoi64(argv[++i]));
            has_cli_max_inline = true;
        }
        else if (a == L"--max-artifact-bytes")
        {
            cli_max_artifact = (size_t)std::max<long long>(1024, _wtoi64(argv[++i]));
            has_cli_max_artifact = true;
        }
        else if (a == L"--artifacts-dir")
            cli_artifacts_dir = argv[++i];
        else if (a == L"--theme")
        {
            std::string raw = enc::ToLowerAscii(TrimAscii(enc::WideToUtf8(argv[++i])));
            ui_theme.clear();
            for (char c : raw)
            {
                if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')
                    ui_theme.push_back(c);
            }
        }
    }
    if (standalone_ui && !has_web_ui && !has_dap_tcp)
        co_debug = true;
    if (!explicit_config)
    {
        std::wstring env_cfg = EnvW(L"AHK_MCP_CONFIG");
        if (!env_cfg.empty())
        {
            config_path = env_cfg;
            explicit_config = true;
        }
        else
        {
            std::wstring auto_cfg = hub_dir + L"\\..\\oracles.json";
            if (FileExistsW(auto_cfg))
                config_path = auto_cfg;
        }
    }

    hub::OracleRouter router;
    router.LoadProfiles(profiles_dir);

    hub::ConfigExtras cfg_extras;
    if (!config_path.empty())
    {
        std::string cfg_err;
        if (!router.LoadConfigFile(config_path, &cfg_extras, cfg_err, false))
        {
            router.SetConfigPath(config_path);
        }
    }
    else
    {
        router.SetConfigPath(hub_dir + L"\\..\\oracles.json");
    }

    // Environment overrides take priority over config file
    router.LoadEnvOverrides();

    // CLI --hash flags take priority over config file & env, before DiscoverDefaults
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::wstring(argv[i]) == L"--hash")
        {
            std::wstring spec = argv[++i];
            size_t eq = spec.find(L'=');
            if (eq != std::wstring::npos && eq > 0)
            {
                std::string name = enc::WideToUtf8(spec.substr(0, eq));
                std::string sha = enc::WideToUtf8(spec.substr(eq + 1));
                std::string herr;
                router.SetHashOverride(name, sha, "", "", herr);
            }
        }
    }

    router.DiscoverDefaults(hub_dir);

    hub::GhydraClient ghydra;
    hub::RustAhkClient rust_ahk;
    rust_ahk.AutoDiscover(hub_dir);
    if (!cfg_extras.rust_ahk.empty())
        rust_ahk.ConfigureStdio(enc::Utf8ToWide(cfg_extras.rust_ahk));

    hub::SecurityPolicy sec_policy;
    std::string rust_tcp = cfg_extras.rust_ahk_tcp;
    std::string rust_token = cfg_extras.rust_ahk_token;
    std::wstring token_file;
    if (!cfg_extras.security.IsNull() && cfg_extras.security.IsObject())
    {
        const json::Value &s = cfg_extras.security;
        if (const json::Value *v = s.find("memoryLimit"))
        {
            if (v->IsString())
            {
                std::string canon, merr;
                if (isolation::ParseMemoryLimitSpec(v->AsString(), canon, merr))
                    sec_policy.job.memory_spec = canon;
                else
                    router.AddWarning("security.memoryLimit: " + merr);
            }
        }
        if (const json::Value *v = s.find("activeProcessLimit"))
            if (v->IsNumber() && v->AsInt64(32) >= 0)
                sec_policy.job.active_process_limit = (uint32_t)v->AsInt64(32);
        if (const json::Value *v = s.find("uiRestrictions"))
            if (v->IsBool()) sec_policy.job.ui_restrictions = v->AsBool(true);
        if (const json::Value *v = s.find("lockConfig"))
            if (v->IsBool()) sec_policy.lock_config = v->AsBool(false);
        if (const json::Value *v = s.find("sanitizeEnv"))
            if (v->IsBool()) sec_policy.sanitize_env = v->AsBool(true);
        if (const json::Value *v = s.find("lowIntegrity"))
            if (v->IsBool()) sec_policy.low_integrity = v->AsBool(false);
        if (const json::Value *v = s.find("isolateRustDesktop"))
            if (v->IsBool()) sec_policy.isolate_rust_desktop = v->AsBool(true);
        if (const json::Value *v = s.find("rustAhkSha256"))
            if (v->IsString()) sec_policy.rust_ahk_sha256 = TrimAscii(v->AsString());
        if (const json::Value *v = s.find("maxFrameBytes"))
            if (v->IsNumber() && v->AsInt64(0) >= 4096)
                sec_policy.max_frame_bytes = (size_t)std::clamp<int64_t>(v->AsInt64(16777216), 4096, 256LL * 1024 * 1024);
        if (const json::Value *v = s.find("tokenFile"))
            if (v->IsString()) token_file = enc::Utf8ToWide(v->AsString());
    }

    {
        std::wstring v;
        if (!(v = EnvW(L"AHK_MCP_MEM_LIMIT")).empty())
        {
            std::string canon, merr;
            if (isolation::ParseMemoryLimitSpec(enc::WideToUtf8(v), canon, merr))
                sec_policy.job.memory_spec = canon;
        }
        if (!(v = EnvW(L"AHK_MCP_MAX_PROCS")).empty())
        {
            int mp = _wtoi(v.c_str());
            if (mp >= 0)
                sec_policy.job.active_process_limit = (uint32_t)mp;
        }
        if (!(v = EnvW(L"AHK_MCP_LOCK_CONFIG")).empty())
            sec_policy.lock_config = ParseBoolStr(enc::WideToUtf8(v), sec_policy.lock_config);
        if (!(v = EnvW(L"AHK_MCP_LOW_INTEGRITY")).empty())
            sec_policy.low_integrity = ParseBoolStr(enc::WideToUtf8(v), sec_policy.low_integrity);
        if (!(v = EnvW(L"AHK_MCP_SANITIZE_ENV")).empty())
            sec_policy.sanitize_env = ParseBoolStr(enc::WideToUtf8(v), sec_policy.sanitize_env);
        if (!(v = EnvW(L"AHK_MCP_UI_RESTRICTIONS")).empty())
            sec_policy.job.ui_restrictions = ParseBoolStr(enc::WideToUtf8(v), sec_policy.job.ui_restrictions);
        if (!(v = EnvW(L"AHK_MCP_RUST_AHK_SHA256")).empty())
            sec_policy.rust_ahk_sha256 = TrimAscii(enc::WideToUtf8(v));
        if (!(v = EnvW(L"AHK_MCP_RUST_TCP")).empty())
            rust_tcp = TrimAscii(enc::WideToUtf8(v));
        if (!(v = EnvW(L"AHK_MCP_RUST_TOKEN")).empty())
            rust_token = TrimAscii(enc::WideToUtf8(v));
        if (!(v = EnvW(L"AHK_MCP_TOKEN_FILE")).empty())
            token_file = v;
    }

    for (int i = 1; i < argc; ++i)
    {
        std::wstring a = argv[i];
        if (a == L"--oracle" && i + 1 < argc)
        {
            std::wstring spec = argv[++i];
            size_t eq = spec.find(L'=');
            if (eq != std::wstring::npos && eq > 0)
            {
                std::string name = enc::WideToUtf8(spec.substr(0, eq));
                std::wstring path = spec.substr(eq + 1);
                router.AddOverride(name, path);
            }
        }
        else if ((a == L"--profiles-dir" || a == L"--config" || a == L"--hash" || a == L"--upstream" ||
                  a == L"--tool-profile" || a == L"--max-inline-bytes" || a == L"--max-artifact-bytes" ||
                  a == L"--artifacts-dir" || a == L"--dap-tcp" || a == L"--ui") && i + 1 < argc)
        {
            if ((a != L"--dap-tcp" && a != L"--ui") || argv[i + 1][0] != L'-')
                ++i;
        }
        else if (a == L"--ghydra-url" && i + 1 < argc)
        {
            ghydra.SetConfiguredUrl(enc::WideToUtf8(argv[++i]));
        }
        else if (a == L"--rust-ahk" && i + 1 < argc)
        {
            rust_ahk.ConfigureStdio(argv[++i]);
        }
        else if (a == L"--rust-ahk-tcp" && i + 1 < argc)
        {
            rust_tcp = enc::WideToUtf8(argv[++i]);
        }
        else if (a == L"--rust-ahk-token" && i + 1 < argc)
        {
            rust_token = enc::WideToUtf8(argv[++i]);
        }
        else if (a == L"--token-file" && i + 1 < argc)
        {
            token_file = argv[++i];
        }
        else if (a == L"--mem-limit" && i + 1 < argc)
        {
            std::string raw_mem = enc::WideToUtf8(argv[++i]);
            std::string canon, merr;
            if (isolation::ParseMemoryLimitSpec(raw_mem, canon, merr))
                sec_policy.job.memory_spec = canon;
        }
        else if (a == L"--max-procs" && i + 1 < argc)
        {
            int mp = _wtoi(argv[++i]);
            if (mp >= 0)
                sec_policy.job.active_process_limit = (uint32_t)mp;
        }
        else if (a == L"--rust-ahk-sha256" && i + 1 < argc)
        {
            sec_policy.rust_ahk_sha256 = TrimAscii(enc::WideToUtf8(argv[++i]));
        }
        else if (a == L"--lock-config")
        {
            sec_policy.lock_config = true;
        }
        else if (a == L"--low-integrity")
        {
            sec_policy.low_integrity = true;
        }
        else if (a == L"--no-sanitize-env")
        {
            sec_policy.sanitize_env = false;
        }
        else if (a == L"--no-ui-restrictions")
        {
            sec_policy.job.ui_restrictions = false;
        }
        else if (a == L"--no-rust-desktop-isolation")
        {
            sec_policy.isolate_rust_desktop = false;
        }
        else if (a == L"--max-frame-bytes" && i + 1 < argc)
        {
            long long mfb = _wtoi64(argv[++i]);
            if (mfb > 0)
                sec_policy.max_frame_bytes = (size_t)std::clamp<long long>(mfb, 4096, 256LL * 1024 * 1024);
        }
    }
    if (rust_token.empty() && !token_file.empty())
        ReadTrimmedFileW(token_file, rust_token);
    if (!rust_tcp.empty())
        rust_ahk.ConfigureTcp(rust_tcp, rust_token);

    rust_ahk.SetSecurityPolicy(sec_policy);

    hub::SessionManager sessions(hub_dir, profiles_dir);
    sessions.SetSecurityPolicy(sec_policy);

    std::string effective_profile = enc::ToLowerAscii(cfg_extras.tool_profile);
    std::wstring env_profile = EnvW(L"AHK_MCP_TOOL_PROFILE");
    if (!env_profile.empty())
        effective_profile = enc::ToLowerAscii(enc::WideToUtf8(env_profile));
    if (!cli_tool_profile.empty())
        effective_profile = cli_tool_profile;
    bool is_compact = (effective_profile == "compact");

    hub::ToolIndex tool_index;
    if (!cfg_extras.rag.IsNull())
        tool_index.ConfigureFromJson(cfg_extras.rag);

    hub::ArtifactStore artifact_store;
    if (!cfg_extras.artifacts.IsNull() || is_compact)
        artifact_store.ConfigureFromJson(cfg_extras.artifacts, is_compact);
    {
        hub::ArtifactConfig ac = artifact_store.Config();
        std::wstring env_inline = EnvW(L"AHK_MCP_MAX_INLINE_BYTES");
        if (!env_inline.empty())
            ac.max_inline_bytes = (size_t)std::max<long long>(0, _wtoi64(env_inline.c_str()));
        std::wstring env_artdir = EnvW(L"AHK_MCP_ARTIFACTS_DIR");
        if (!env_artdir.empty())
            ac.persist_dir = env_artdir;
        if (has_cli_max_inline)
            ac.max_inline_bytes = cli_max_inline;
        if (has_cli_max_artifact)
            ac.max_total_bytes = cli_max_artifact;
        if (!cli_artifacts_dir.empty())
            ac.persist_dir = cli_artifacts_dir;
        artifact_store.Configure(ac);
    }

    hub::DagExecutor dag_executor;
    if (!cfg_extras.pipelines.IsNull())
        dag_executor.SetPresets(cfg_extras.pipelines);

    // Upstream MCP servers (aggregated as `<prefix>__<tool>`). AHK_MCP_HUB_DEPTH guards
    // against recursive hub -> hub -> hub spawning.
    int hub_depth = _wtoi(EnvW(L"AHK_MCP_HUB_DEPTH").c_str());
    std::atomic<bool> client_ready{false};
    hub::UpstreamManager upstreams;
    upstreams.SetHubDepth(hub_depth);
    upstreams.SetCompactProfile(is_compact);
    {
        hub::UpstreamSecurityConfig up_sec;
        up_sec.job = sec_policy.job;
        up_sec.sanitize_env = sec_policy.sanitize_env;
        up_sec.max_frame_bytes = sec_policy.max_frame_bytes;
        upstreams.SetSecurityConfig(up_sec);
    }
    upstreams.SetCatalogChangedCallback([&tool_index] { tool_index.MarkDirty(); });

    hub::ToolRegistry registry(router, sessions, &ghydra, &rust_ahk, &upstreams);
    registry.SetSecurityPolicy(sec_policy);
    registry.SetToolProfile(is_compact ? hub::ToolProfile::Compact : hub::ToolProfile::Full);
    registry.SetContextLayer(&tool_index, &artifact_store, &dag_executor);
    {
        std::vector<std::string> reserved;
        json::Value tl = registry.AllToolsList();
        if (const json::Value *arr = tl.find("tools"))
            for (const auto &t : arr->items)
                if (const json::Value *n = t.find("name"))
                    reserved.push_back(n->AsString());
        upstreams.SetReservedNames(std::move(reserved));
    }

    const int kMaxHubDepth = 2;
    std::vector<std::pair<std::string, json::Value>> cli_upstreams;
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::wstring(argv[i]) == L"--upstream")
        {
            std::string spec = enc::WideToUtf8(argv[++i]);
            size_t eq = spec.find('=');
            if (eq == std::string::npos || eq == 0)
            {
                upstreams.AddWarning("invalid --upstream (expected name=<command|http(s)://url|tcp://host:port|{json}>): " + spec);
                continue;
            }
            cli_upstreams.emplace_back(spec.substr(0, eq), UpstreamSpecFromCli(spec.substr(eq + 1)));
        }
    }
    bool has_upstreams = !cfg_extras.upstreams.IsNull() || !cli_upstreams.empty();
    if (has_upstreams && hub_depth >= kMaxHubDepth)
    {
        upstreams.AddWarning("upstreams disabled: AHK_MCP_HUB_DEPTH=" + std::to_string(hub_depth) +
                             " reached recursion limit " + std::to_string(kMaxHubDepth));
    }
    else if (has_upstreams)
    {
        std::vector<std::string> warns;
        if (!cfg_extras.upstreams.IsNull())
            upstreams.LoadFromJson(cfg_extras.upstreams, warns);
        for (const auto &cu : cli_upstreams)
        {
            std::string err;
            if (!upstreams.Add(cu.first, cu.second, false, err))
                warns.push_back("upstream '" + cu.first + "': " + err);
        }
        for (const auto &w : warns)
            upstreams.AddWarning(w);
    }
    hub::DapServer dap_server(sessions, registry);
    hub::WebUiServer web_ui(sessions, registry, &dap_server);
    registry.SetLiveHubServers(&web_ui, &dap_server);
    if (dap_stdio)
    {
        return dap_server.RunStdio();
    }
    if (has_dap_tcp || co_debug)
    {
        std::string host = "127.0.0.1";
        uint16_t port = 4711;
        if (!has_dap_tcp || ParseHostPortArg(dap_tcp_spec, host, port))
        {
            std::string derr;
            if (!dap_server.StartTcpServer(host, port, derr))
            {
                if (!co_debug || !dap_server.StartTcpServer(host, 0, derr))
                    router.AddWarning("dap-tcp: " + derr);
            }
        }
        else
        {
            router.AddWarning("invalid --dap-tcp host:port: " + dap_tcp_spec);
        }
    }
    if (has_web_ui || co_debug)
    {
        std::string host = "127.0.0.1";
        uint16_t port = 7331;
        if (!has_web_ui || ParseHostPortArg(web_ui_spec, host, port))
        {
            std::string uerr;
            if (!web_ui.Start(host, port, uerr))
            {
                if (!co_debug || !web_ui.Start(host, 0, uerr))
                    router.AddWarning("web-ui: " + uerr);
            }
        }
        else
        {
            router.AddWarning("invalid --ui host:port: " + web_ui_spec);
        }
    }
    if (web_ui.IsRunning() || dap_server.IsTcpRunning())
    {
        hub::WebUiServer::WriteLiveHubDiscoveryFile(
            web_ui.Url(), web_ui.Port(), web_ui.Token(),
            dap_server.IsTcpRunning() ? dap_server.TcpPort() : 0);
    }
    if (open_browser && web_ui.IsRunning())
    {
        std::string url = web_ui.Url() + "/";
        if (!ui_theme.empty())
            url += "?theme=" + ui_theme;
        ShellExecuteW(nullptr, L"open", enc::Utf8ToWide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (standalone_ui)
    {
        std::string banner =
            "[ahk-mcp] Live Inspector UI: " +
            (web_ui.IsRunning()
                 ? (web_ui.Url() + "/" + (ui_theme.empty() ? std::string() : ("?theme=" + ui_theme)))
                 : std::string("(disabled)")) +
            " | DAP TCP: " +
            (dap_server.IsTcpRunning()
                 ? ("127.0.0.1:" + std::to_string((unsigned)dap_server.TcpPort()))
                 : std::string("(disabled)")) +
            " (Ctrl+C to stop)\n";
        HANDLE h_err = GetStdHandle(STD_ERROR_HANDLE);
        if (h_err && h_err != INVALID_HANDLE_VALUE)
        {
            DWORD wr = 0;
            WriteFile(h_err, banner.data(), (DWORD)banner.size(), &wr, nullptr);
        }
        g_standalone_stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SetConsoleCtrlHandler(StandaloneCtrlHandler, TRUE);
        if (g_standalone_stop_ev)
            WaitForSingleObject(g_standalone_stop_ev, INFINITE);
        SetConsoleCtrlHandler(StandaloneCtrlHandler, FALSE);
        if (g_standalone_stop_ev)
        {
            CloseHandle(g_standalone_stop_ev);
            g_standalone_stop_ev = nullptr;
        }
        hub::WebUiServer::RemoveLiveHubDiscoveryFile();
        web_ui.Stop();
        dap_server.StopTcpServer();
        upstreams.StopAll();
        return 0;
    }

    upstreams.SetToolsChangedNotifier([&client_ready] {
        if (client_ready.load())
            WriteLineStdout("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}");
    });
    upstreams.StartAllAsync();

    BufferedStdinReader stdin_reader(sec_policy.max_frame_bytes);
    for (;;)
    {
        std::string line;
        bool oversized = false;
        if (!stdin_reader.ReadLine(line, oversized))
            break;
        if (oversized)
        {
            WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32600,"
                            "\"message\":\"request frame exceeds max_frame_bytes\"}}");
            continue;
        }
        if (line.empty())
            continue;

        json::Value req;
        if (!json::Parse(line, req) || !req.IsObject())
        {
            WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,"
                            "\"message\":\"parse error\"}}");
            continue;
        }

        bool has_id = false;
        std::string raw_id;
        json::ExtractRawId(line, has_id, raw_id);
        const json::Value *mv = req.find("method");
        std::string method = (mv && mv->IsString()) ? mv->AsString() : std::string();
        if (!has_id)
        {
            if (req.find("id") != nullptr)
            {
                WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32600,"
                                "\"message\":\"invalid request id\"}}");
            }
            // Notifications MUST NOT produce any reply or execute tools.
            continue;
        }

        std::string result_json;
        if (method == "initialize")
        {
            json::Value init = json::Value::Object();
            init.Set("protocolVersion", json::Value::String("2025-03-26"));
            json::Value caps = json::Value::Object();
            json::Value tcaps = json::Value::Object();
            tcaps.Set("listChanged", json::Value::Bool(true));
            caps.Set("tools", std::move(tcaps));
            init.Set("capabilities", std::move(caps));
            json::Value si = json::Value::Object();
            si.Set("name", json::Value::String("ahk-mcp"));
            si.Set("version", json::Value::String("2.0.2"));
            init.Set("serverInfo", std::move(si));
            result_json = json::Dump(init);
        }
        else if (method == "ping")
        {
            result_json = "{}";
        }
        else if (method == "tools/list")
        {
            upstreams.WaitInitial(25000);
            json::Value tl = registry.ToolsList();
            if (json::Value *arr = tl.find_mut("tools"))
                upstreams.AppendTools(*arr);
            WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":" + raw_id + ",\"result\":" + json::Dump(tl) + "}");
            client_ready = true;
            continue;
        }
        else if (method == "tools/call")
        {
            const json::Value *params = req.find("params");
            const json::Value *tname = params ? params->find("name") : nullptr;
            const json::Value *targs = params ? params->find("arguments") : nullptr;
            json::Value empty_obj = json::Value::Object();
            std::string tool_name = tname ? tname->AsString() : std::string();
            const json::Value &tool_args = (targs && targs->IsObject()) ? *targs : empty_obj;

            bool force_inline = tool_args.find("inline") && tool_args.find("inline")->AsBool(false);
            if (!force_inline && tool_name == "tool_call")
            {
                if (const json::Value *sub_args = tool_args.find("arguments"))
                    if (sub_args->find("inline") && sub_args->find("inline")->AsBool(false))
                        force_inline = true;
            }

            if (upstreams.IsUpstreamTool(tool_name))
            {
                json::Value fwd_args = tool_args;
                for (auto it = fwd_args.members.begin(); it != fwd_args.members.end(); ++it)
                {
                    if (it->first == "inline")
                    {
                        fwd_args.members.erase(it);
                        break;
                    }
                }
                json::Value up_res = upstreams.CallExposed(tool_name, fwd_args);
                std::string up_dump = json::Dump(up_res);
                json::Value spill_env;
                if (!force_inline && artifact_store.ShouldSpill(tool_name, up_dump.size()))
                {
                    json::Value norm_payload = hub::BuildUpstreamArtifactPayload(tool_name, up_res);
                    if (artifact_store.MaybeSpill(tool_name, norm_payload, up_dump, false, spill_env))
                    {
                        json::Value content_item = json::Value::Object();
                        content_item.Set("type", json::Value::String("text"));
                        content_item.Set("text", json::Value::String(json::Dump(spill_env)));
                        json::Value content = json::Value::Array();
                        content.Push(std::move(content_item));
                        json::Value wrapper = json::Value::Object();
                        wrapper.Set("content", std::move(content));
                        if (up_res.find("isError") && up_res.find("isError")->AsBool(false))
                            wrapper.Set("isError", json::Value::Bool(true));
                        result_json = json::Dump(wrapper);
                        WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":" + raw_id + ",\"result\":" + result_json + "}");
                        continue;
                    }
                }
                // Forward verbatim: content / structuredContent / isError are the upstream's own.
                result_json = up_dump;
                WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":" + raw_id + ",\"result\":" + result_json + "}");
                continue;
            }

            json::Value tool_res = registry.CallTool(tool_name, tool_args);
            std::string res_dump = json::Dump(tool_res);
            json::Value spill_env;
            if (artifact_store.MaybeSpill(tool_name, tool_res, res_dump, force_inline, spill_env))
            {
                tool_res = std::move(spill_env);
                res_dump = json::Dump(tool_res);
            }

            json::Value content_item = json::Value::Object();
            content_item.Set("type", json::Value::String("text"));
            content_item.Set("text", json::Value::String(std::move(res_dump)));
            json::Value content = json::Value::Array();
            content.Push(std::move(content_item));
            json::Value wrapper = json::Value::Object();
            wrapper.Set("content", std::move(content));
            if (tool_res.find("isError") && tool_res.find("isError")->AsBool(false))
                wrapper.Set("isError", json::Value::Bool(true));
            result_json = json::Dump(wrapper);
        }
        else
        {
            WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":" + raw_id +
                            ",\"error\":{\"code\":-32601,\"message\":\"method not found\"}}");
            continue;
        }

        WriteLineStdout("{\"jsonrpc\":\"2.0\",\"id\":" + raw_id + ",\"result\":" + result_json + "}");
    }

    hub::WebUiServer::RemoveLiveHubDiscoveryFile();
    web_ui.Stop();
    dap_server.StopTcpServer();
    upstreams.StopAll();
    return 0;
}
