// ahk-mcp.exe
//
// MCP JSON-RPC 2.0 stdio supervisor for unmodified AutoHotkey binaries.
// Owns stdio framing, multi-oracle routing, isolated desktops, Job Objects,
// DBGp loopback debugging, memory trace/profile aggregation, and optional GhydraMCP.

#include "../common/encoding.h"
#include "../common/json.h"
#include "artifact_store.h"
#include "dag.h"
#include "ghydra_client.h"
#include "router.h"
#include "rust_ahk_client.h"
#include "session.h"
#include "tool_index.h"
#include "tools.h"
#include "upstream.h"

#include <winsock2.h>
#include <windows.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

namespace {

std::wstring EnvW(const wchar_t *name)
{
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (!n)
        return std::wstring();
    std::wstring buf(n, L'\0');
    DWORD got = GetEnvironmentVariableW(name, &buf[0], n);
    if (got && got < n)
        buf.resize(got);
    else
        buf.clear();
    return buf;
}

bool FileExistsW(const std::wstring &p)
{
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring SelfExe()
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)_countof(buf));
    return std::wstring(buf, (size_t)n);
}

std::wstring DirOf(const std::wstring &p)
{
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : p.substr(0, slash);
}

class BufferedStdinReader {
public:
    BufferedStdinReader() : buf_(65536, '\0') {}

    bool ReadLine(std::string &line)
    {
        line.clear();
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
                    line.append(start, take);
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    pos_ += take + 1;
                    return true;
                }
                line.append(start, avail);
                pos_ = len_;
            }

            DWORD got = 0;
            if (!ReadFile(h, buf_.data(), (DWORD)buf_.size(), &got, nullptr) || got == 0)
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                return !line.empty();
            }
            pos_ = 0;
            len_ = (size_t)got;
        }
    }

private:
    std::string buf_;
    size_t pos_ = 0;
    size_t len_ = 0;
};

std::mutex g_stdout_mu;

void WriteLineStdout(const std::string &line)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE)
        return;
    std::string out = line + "\n";
    std::lock_guard<std::mutex> lock(g_stdout_mu);
    DWORD written = 0;
    WriteFile(h, out.data(), (DWORD)out.size(), &written, nullptr);
    FlushFileBuffers(h);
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
    std::wstring cli_artifacts_dir;
    for (int i = 1; i + 1 < argc; ++i)
    {
        std::wstring a = argv[i];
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
    }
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
    if (!cfg_extras.rust_ahk_tcp.empty())
        rust_ahk.ConfigureTcp(cfg_extras.rust_ahk_tcp, cfg_extras.rust_ahk_token);
    else if (!cfg_extras.rust_ahk.empty())
        rust_ahk.ConfigureStdio(enc::Utf8ToWide(cfg_extras.rust_ahk));

    std::string rust_tcp;
    std::string rust_token;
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
                  a == L"--artifacts-dir") && i + 1 < argc)
        {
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
    }
    if (!rust_tcp.empty())
        rust_ahk.ConfigureTcp(rust_tcp, rust_token);

    hub::SessionManager sessions(hub_dir, profiles_dir);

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
    upstreams.SetCatalogChangedCallback([&tool_index] { tool_index.MarkDirty(); });

    hub::ToolRegistry registry(router, sessions, &ghydra, &rust_ahk, &upstreams);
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
    upstreams.SetToolsChangedNotifier([&client_ready] {
        if (client_ready.load())
            WriteLineStdout("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}");
    });
    upstreams.StartAllAsync();

    BufferedStdinReader stdin_reader;
    for (;;)
    {
        std::string line;
        if (!stdin_reader.ReadLine(line))
            break;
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
            // Notifications MUST NOT produce any reply or execute tools. tools/list_changed is
            // only emitted after the host has fetched tools/list at least once (client_ready).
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
            si.Set("version", json::Value::String("2.0.0"));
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
            result_json = json::Dump(tl);
            client_ready = true;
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

    upstreams.StopAll();
    return 0;
}
