// Execution, routing, configuration, and parity matrix tool handlers for ToolRegistry.

#include "tools_internal.h"
#include <fstream>
#include <filesystem>
#include <sstream>
#include <algorithm>

namespace hub {

using detail::ErrJson;
using detail::FormatCheckJson;
using detail::FormatUpstreamCallResult;
using detail::ParseWin32MaskArg;
using detail::ReadFileUtf8ForInline;

json::Value ToolRegistry::BuildOracleEntryJson(const Oracle &o) const
{
    json::Value d = json::Value::Object();
    d.Set("version", json::Value::String(o.pe.file_version));
    if (!o.profile_version.empty())
        d.Set("profileVersion", json::Value::String(o.profile_version));
    if (!o.profile_name.empty())
        d.Set("profile", json::Value::String(o.profile_name));
    if (!o.quirks.empty())
    {
        json::Value qa = json::Value::Array();
        for (const auto &q : o.quirks)
            qa.Push(json::Value::String(q));
        d.Set("quirks", std::move(qa));
    }
    d.Set("bits", json::Value::Int(o.pe.bits));
    d.Set("sha256", json::Value::String(o.pe.sha256));
    d.Set("checksumMatched", json::Value::Bool(o.checksum_matched));
    d.Set("isLatestChecksum", json::Value::Bool(o.is_latest_checksum));
    d.Set("hashOverridden", json::Value::Bool(o.hash_overridden));
    d.Set("pinned", json::Value::Bool(o.pinned));
    std::string expected = router_.ExpectedLatestSha256(o.name);
    if (!expected.empty())
        d.Set("expectedLatestSha256", json::Value::String(expected));
    d.Set("path", json::Value::String(enc::WideToUtf8(o.path)));
    return d;
}

json::Value ToolRegistry::BuildOraclesMapJson() const
{
    json::Value details = json::Value::Object();
    for (const auto &o : router_.All())
        details.Set(o.name, BuildOracleEntryJson(o));
    return details;
}

json::Value ToolRegistry::BuildLatestChecksumsJson() const
{
    json::Value latest_map = json::Value::Object();
    for (const auto &p : router_.Profiles())
    {
        if (!p.is_latest || p.oracle.empty())
            continue;
        json::Value le = json::Value::Object();
        le.Set("profile", json::Value::String(p.name));
        le.Set("version", json::Value::String(p.version));
        le.Set("bits", json::Value::Int(p.bits));
        le.Set("sha256", json::Value::String(p.sha256));
        if (!p.upstream_url.empty())
            le.Set("upstreamUrl", json::Value::String(p.upstream_url));
        latest_map.Set(p.oracle, std::move(le));
    }

    for (const auto &kv : router_.HashOverrides())
    {
        json::Value *existing = latest_map.find_mut(kv.first.c_str());
        if (existing && existing->IsObject())
        {
            if (const json::Value *psha = existing->find("sha256"))
                existing->Set("profileSha256", *psha);
            existing->Set("sha256", json::Value::String(kv.second.sha256));
            existing->Set("overridden", json::Value::Bool(true));
            if (!kv.second.version.empty())
                existing->Set("version", json::Value::String(kv.second.version));
            if (!kv.second.upstream_url.empty())
                existing->Set("upstreamUrl", json::Value::String(kv.second.upstream_url));
        }
        else
        {
            json::Value le = json::Value::Object();
            le.Set("profile", json::Value::String("custom:" + kv.first));
            if (!kv.second.version.empty())
                le.Set("version", json::Value::String(kv.second.version));
            le.Set("sha256", json::Value::String(kv.second.sha256));
            le.Set("overridden", json::Value::Bool(true));
            if (!kv.second.upstream_url.empty())
                le.Set("upstreamUrl", json::Value::String(kv.second.upstream_url));
            latest_map.Set(kv.first, std::move(le));
        }
    }
    return latest_map;
}

json::Value ToolRegistry::BuildHashOverridesJson() const
{
    json::Value out = json::Value::Object();
    for (const auto &kv : router_.HashOverrides())
    {
        json::Value entry = json::Value::Object();
        entry.Set("sha256", json::Value::String(kv.second.sha256));
        if (!kv.second.version.empty())
            entry.Set("version", json::Value::String(kv.second.version));
        if (!kv.second.upstream_url.empty())
            entry.Set("upstreamUrl", json::Value::String(kv.second.upstream_url));
        out.Set(kv.first, std::move(entry));
    }
    return out;
}

json::Value ToolRegistry::ToolVersion(const json::Value &args)
{
    const json::Value *iv = args.find("interpreter");
    std::string interp = (iv && iv->IsString() && !iv->AsString().empty()) ? iv->AsString() : "auto";

    if (interp == "auto" || interp == "all")
    {
        json::Value versions = json::Value::Object();
        for (const auto &o : router_.All())
            versions.Set(o.name, json::Value::String(o.pe.file_version));

        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("interpreter", json::Value::String("all"));
        out.Set("versions", std::move(versions));
        out.Set("oracles", BuildOraclesMapJson());
        out.Set("latestChecksums", BuildLatestChecksumsJson());
        if (!router_.ConfigPath().empty())
            out.Set("configPath", json::Value::String(enc::WideToUtf8(router_.ConfigPath())));
        if (!router_.ProfilesDir().empty())
            out.Set("profilesDir", json::Value::String(enc::WideToUtf8(router_.ProfilesDir())));
        if (!router_.ConfigWarnings().empty())
        {
            json::Value warns = json::Value::Array();
            for (const auto &w : router_.ConfigWarnings())
                warns.Push(json::Value::String(w));
            out.Set("configWarnings", std::move(warns));
        }
        if (rust_ahk_)
            out.Set("rustAhk", rust_ahk_->Status());
        out.Set("toolProfile", json::Value::String(tool_profile_ == ToolProfile::Compact ? "compact" : "full"));
        if (artifacts_)
        {
            ArtifactConfig ac = artifacts_->Config();
            json::Value art = json::Value::Object();
            art.Set("maxInlineBytes", json::Value::Int((int64_t)ac.max_inline_bytes));
            art.Set("maxTotalBytes", json::Value::Int((int64_t)ac.max_total_bytes));
            out.Set("artifactStore", std::move(art));
        }
        {
            uint64_t avail_b = 0, total_b = 0;
            uint64_t mem_b = isolation::ResolveElasticMemoryLimitBytes(security_.job, &avail_b, &total_b);
            json::Value sec = json::Value::Object();
            sec.Set("memoryLimit", json::Value::String(security_.job.memory_spec));
            sec.Set("resolvedMemoryLimitMB", json::Value::Int((int64_t)(mem_b / (1024ULL * 1024ULL))));
            sec.Set("availableHostRAMMB", json::Value::Int((int64_t)(avail_b / (1024ULL * 1024ULL))));
            sec.Set("totalHostRAMMB", json::Value::Int((int64_t)(total_b / (1024ULL * 1024ULL))));
            sec.Set("activeProcessLimit", json::Value::Int((int64_t)security_.job.active_process_limit));
            sec.Set("uiRestrictions", json::Value::Bool(security_.job.ui_restrictions));
            sec.Set("lockConfig", json::Value::Bool(security_.lock_config));
            sec.Set("sanitizeEnv", json::Value::Bool(security_.sanitize_env));
            sec.Set("lowIntegrity", json::Value::Bool(security_.low_integrity));
            sec.Set("isolateRustDesktop", json::Value::Bool(security_.isolate_rust_desktop));
            sec.Set("rustAhkSha256Pinned", json::Value::Bool(!security_.rust_ahk_sha256.empty()));
            out.Set("security", std::move(sec));
        }
        return out;
    }

    Oracle o;
    std::string err;
    if (!router_.Resolve(interp, o, err))
        return ErrJson(err);

    json::Value out = BuildOracleEntryJson(o);
    out.Set("ok", json::Value::Bool(true));
    out.Set("interpreter", json::Value::String(o.name));
    out.Set("versionNumber", json::Value::String(o.pe.file_version));
    return out;
}

json::Value ToolRegistry::ToolUpstreamConfig(const json::Value &args)
{
    if (!upstreams_)
        return ErrJson("UpstreamManager not initialized");
    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : std::string("list");
    if (action.empty())
        action = "list";
    if (security_.lock_config && action != "list")
        return ErrJson("upstream_config mutations disabled by --lock-config");
    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();
    bool include_tools = args.find("include_tools") ? args.find("include_tools")->AsBool(false) : false;
    bool want_save = args.find("save") ? args.find("save")->AsBool(false) : false;
    std::string op_error;

    if (action == "add")
    {
        if (name.empty())
            return ErrJson("'name' is required for add");
        if (upstreams_->HubDepth() >= 2)
            return ErrJson("upstreams disabled at AHK_MCP_HUB_DEPTH >= 2 (recursion guard)");
        json::Value spec;
        if (const json::Value *sv = args.find("spec"))
        {
            if (!sv->IsObject())
                return ErrJson("'spec' must be an object");
            spec = *sv;
        }
        else
        {
            spec = json::Value::Object();
            static const char *kKeys[] = {"command", "args", "commandLine", "cwd", "env", "url", "headers",
                                          "tcp", "token", "prefix", "exposure", "include", "exclude", "type", "disabled"};
            for (const char *k : kKeys)
                if (const json::Value *v = args.find(k))
                    spec.Set(k, *v);
            if (const json::Value *v = args.find("timeout_ms")) spec.Set("timeoutMs", *v);
            if (const json::Value *v = args.find("startup_timeout_ms")) spec.Set("startupTimeoutMs", *v);
        }
        std::string err;
        if (!upstreams_->Add(name, spec, true, err) && !err.empty())
            return ErrJson(err);
        op_error = err; // registered but failed to connect
        include_tools = true;
    }
    else if (action == "remove")
    {
        if (name.empty())
            return ErrJson("'name' is required for remove");
        if (!upstreams_->Remove(name))
            return ErrJson("unknown upstream '" + name + "'");
    }
    else if (action == "restart" || action == "refresh")
    {
        std::vector<std::string> targets;
        if (!name.empty()) targets.push_back(name); else targets = upstreams_->Names();
        for (const auto &n : targets)
        {
            std::string err;
            bool ok = (action == "restart") ? upstreams_->Restart(n, err) : upstreams_->Refresh(n, err);
            if (!ok)
            {
                if (!name.empty() && err.rfind("unknown upstream", 0) == 0)
                    return ErrJson(err);
                op_error += (op_error.empty() ? "" : "; ") + n + ": " + err;
            }
        }
        include_tools = true;
    }
    else if (action != "list" && action != "save")
    {
        return ErrJson("invalid action '" + action + "': expected list | add | remove | restart | refresh | save");
    }

    bool saved = false;
    std::wstring target_cfg;
    if (want_save || action == "save")
    {
        std::string cp = args.find("config_path") ? args.find("config_path")->AsString() : std::string();
        target_cfg = !cp.empty() ? enc::Utf8ToWide(cp) : router_.ConfigPath();
        if (target_cfg.empty() && !router_.HubDir().empty())
            target_cfg = router_.HubDir() + L"\\..\\oracles.json";
        std::string err;
        if (!upstreams_->SaveToConfig(target_cfg, err))
            return ErrJson(err);
        saved = true;
    }

    json::Value out = upstreams_->StatusJson(include_tools);
    out.Set("ok", json::Value::Bool(true));
    out.Set("action", json::Value::String(action));
    out.Set("saved", json::Value::Bool(saved));
    if (saved)
        out.Set("configPath", json::Value::String(enc::WideToUtf8(target_cfg)));
    if (!op_error.empty())
        out.Set("error", json::Value::String(op_error));
    return out;
}

json::Value ToolRegistry::ToolUpstreamCall(const json::Value &args)
{
    if (!upstreams_)
        return ErrJson("UpstreamManager not initialized");
    std::string up = args.find("upstream") ? args.find("upstream")->AsString() : std::string();
    std::string tool = args.find("tool") ? args.find("tool")->AsString() : std::string();
    if (up.empty() || tool.empty())
        return ErrJson("'upstream' and 'tool' are required");
    json::Value targs = json::Value::Object();
    if (const json::Value *av = args.find("arguments"))
        if (av->IsObject()) targs = *av;
    DWORD timeout = args.find("timeout_ms") ? (DWORD)std::max<int64_t>(0, args.find("timeout_ms")->AsInt64(0)) : 0;

    json::Value res;
    std::string err;
    if (!upstreams_->CallDirect(up, tool, targs, timeout, res, err))
    {
        json::Value e = ErrJson(err);
        e.Set("upstream", json::Value::String(up));
        e.Set("tool", json::Value::String(tool));
        return e;
    }
    bool is_error = res.find("isError") && res.find("isError")->AsBool(false);
    (void)is_error;
    return FormatUpstreamCallResult(up, tool, res);
}

json::Value ToolRegistry::ToolOracleConfig(const json::Value &args)
{
    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : std::string();
    std::string oracle_name = args.find("oracle") ? args.find("oracle")->AsString() : std::string();
    const json::Value *path_val = args.find("path");
    const json::Value *sha_val = args.find("sha256");
    std::string ver_label = args.find("version") ? args.find("version")->AsString() : std::string();
    std::string upstream_url = args.find("upstream_url") ? args.find("upstream_url")->AsString()
                                                         : (args.find("upstreamUrl") ? args.find("upstreamUrl")->AsString() : std::string());
    bool adopt_current = args.find("adopt_current_hash") ? args.find("adopt_current_hash")->AsBool(false) : false;
    bool clear_path = args.find("clear_path") ? args.find("clear_path")->AsBool(false) : false;
    bool clear_hash = args.find("clear_hash") ? args.find("clear_hash")->AsBool(false) : false;
    bool reload_profiles = args.find("reload_profiles") ? args.find("reload_profiles")->AsBool(false) : false;
    bool want_save = args.find("save") ? args.find("save")->AsBool(false) : false;
    std::string cfg_path_arg = args.find("config_path") ? args.find("config_path")->AsString() : std::string();
    const json::Value *oracles_obj = args.find("oracles");
    const json::Value *hashes_obj = args.find("hashes");
    const json::Value *rust_val = args.find("rust_ahk");

    if (action.empty())
    {
        if (!oracle_name.empty() || path_val || sha_val || oracles_obj || hashes_obj || adopt_current || rust_val)
            action = (clear_path || clear_hash) ? "clear" : "set";
        else if (clear_path || clear_hash)
            action = "clear";
        else if (reload_profiles)
            action = "reload";
        else if (want_save)
            action = "save";
        else
            action = "get";
    }

    if (action != "get" && action != "set" && action != "clear" && action != "reload" && action != "save")
        return ErrJson("invalid action '" + action + "': expected get | set | clear | reload | save");
    if (security_.lock_config && action != "get")
        return ErrJson("oracle_config mutations disabled by --lock-config");

    if (action == "reload")
    {
        router_.ReloadProfiles();
        std::wstring target_cfg = !cfg_path_arg.empty() ? enc::Utf8ToWide(cfg_path_arg) : router_.ConfigPath();
        if (!cfg_path_arg.empty() || (!reload_profiles && !target_cfg.empty()))
        {
            DWORD attr = GetFileAttributesW(target_cfg.c_str());
            if (!cfg_path_arg.empty() || (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)))
            {
                ConfigExtras extras;
                std::string err;
                if (!router_.LoadConfigFile(target_cfg, &extras, err, true))
                    return ErrJson(err);
                if (rust_ahk_)
                {
                    if (!extras.rust_ahk_tcp.empty())
                        rust_ahk_->ConfigureTcp(extras.rust_ahk_tcp, extras.rust_ahk_token);
                    else if (!extras.rust_ahk.empty())
                        rust_ahk_->ConfigureStdio(enc::Utf8ToWide(extras.rust_ahk));
                }
                if (dag_ && extras.pipelines.IsObject())
                    dag_->SetPresets(extras.pipelines);
                if (tool_index_ && extras.rag.IsObject())
                    tool_index_->ConfigureFromJson(extras.rag);
            }
        }
    }
    else if (action == "clear")
    {
        bool do_path = clear_path || !clear_hash;
        bool do_hash = clear_hash || !clear_path;
        if (!oracle_name.empty())
        {
            if (do_hash)
                router_.ClearHashOverride(oracle_name);
            if (do_path)
                router_.ClearOraclePath(oracle_name);
        }
        else
        {
            if (do_hash)
                router_.ClearAllHashOverrides();
            if (do_path)
                router_.ClearAllOraclePaths();
        }
    }
    else if (action == "set")
    {
        if (hashes_obj)
        {
            if (!hashes_obj->IsObject())
                return ErrJson("'hashes' must be an object");
            for (const auto &m : hashes_obj->members)
            {
                if (m.second.IsNull() || (m.second.IsString() && m.second.AsString().empty()))
                {
                    router_.ClearHashOverride(m.first);
                    continue;
                }
                std::string sha, ver, url, err;
                if (m.second.IsString())
                {
                    sha = m.second.AsString();
                }
                else if (m.second.IsObject())
                {
                    const json::Value *sv = m.second.find("sha256");
                    if (!sv || sv->IsNull() || (sv->IsString() && sv->AsString().empty()))
                    {
                        router_.ClearHashOverride(m.first);
                        continue;
                    }
                    sha = sv->AsString();
                    if (const json::Value *vv = m.second.find("version")) ver = vv->AsString();
                    if (const json::Value *uv = m.second.find("upstreamUrl")) url = uv->AsString();
                    else if (const json::Value *uv2 = m.second.find("upstream_url")) url = uv2->AsString();
                }
                else
                {
                    return ErrJson("invalid entry in 'hashes' for '" + m.first + "'");
                }
                if (!router_.SetHashOverride(m.first, sha, ver, url, err))
                    return ErrJson(err);
            }
        }

        if (oracles_obj)
        {
            if (!oracles_obj->IsObject())
                return ErrJson("'oracles' must be an object");
            for (const auto &m : oracles_obj->members)
            {
                std::string err;
                if (m.second.IsString())
                {
                    if (!router_.SetOraclePath(m.first, enc::Utf8ToWide(m.second.AsString()), err))
                        return ErrJson(err);
                    continue;
                }
                if (!m.second.IsObject())
                    return ErrJson("invalid entry in 'oracles' for '" + m.first + "'");

                std::string p_str;
                std::string ver, url;
                if (const json::Value *pv = m.second.find("path")) p_str = pv->AsString();
                if (const json::Value *vv = m.second.find("version")) ver = vv->AsString();
                if (const json::Value *uv = m.second.find("upstreamUrl")) url = uv->AsString();
                else if (const json::Value *uv2 = m.second.find("upstream_url")) url = uv2->AsString();

                if (const json::Value *sv = m.second.find("sha256"))
                {
                    if (sv->IsNull() || (sv->IsString() && sv->AsString().empty()))
                        router_.ClearHashOverride(m.first);
                    else if (!sv->IsString())
                        return ErrJson("invalid 'sha256' for oracle '" + m.first + "'");
                    else if (!router_.SetHashOverride(m.first, sv->AsString(), ver, url, err))
                        return ErrJson(err);
                }

                if (!p_str.empty())
                {
                    if (!router_.SetOraclePath(m.first, enc::Utf8ToWide(p_str), err))
                        return ErrJson(err);
                }

                bool item_adopt = m.second.find("adopt_current_hash") ? m.second.find("adopt_current_hash")->AsBool(false) : false;
                if (item_adopt)
                {
                    Oracle resolved;
                    if (!router_.Resolve(OracleRouter::CanonicalOracleName(m.first), resolved, err))
                        return ErrJson(err);
                    if (!router_.SetHashOverride(resolved.name, resolved.pe.sha256, ver, url, err))
                        return ErrJson(err);
                }
            }
        }

        if (!oracle_name.empty())
        {
            std::string err;
            if (sha_val)
            {
                if (sha_val->IsNull() || (sha_val->IsString() && sha_val->AsString().empty()))
                    router_.ClearHashOverride(oracle_name);
                else if (!sha_val->IsString())
                    return ErrJson("'sha256' must be a 64-hex string or null");
                else if (!router_.SetHashOverride(oracle_name, sha_val->AsString(), ver_label, upstream_url, err))
                    return ErrJson(err);
            }

            if (path_val)
            {
                if (path_val->IsNull() || (path_val->IsString() && path_val->AsString().empty()))
                    router_.ClearOraclePath(oracle_name);
                else if (!path_val->IsString())
                    return ErrJson("'path' must be a string or null");
                else if (!router_.SetOraclePath(oracle_name, enc::Utf8ToWide(path_val->AsString()), err))
                    return ErrJson(err);
            }

            if (adopt_current)
            {
                Oracle resolved;
                if (!router_.Resolve(OracleRouter::CanonicalOracleName(oracle_name), resolved, err))
                    return ErrJson(err);
                if (!router_.SetHashOverride(resolved.name, resolved.pe.sha256, ver_label, upstream_url, err))
                    return ErrJson(err);
            }
        }
        else
        {
            if (path_val && !path_val->IsNull() && !path_val->AsString().empty())
                return ErrJson("'path' requires 'oracle' to be specified");
            if (sha_val && !sha_val->IsNull() && !sha_val->AsString().empty())
                return ErrJson("'sha256' requires 'oracle' to be specified");
            if (adopt_current)
            {
                for (const auto &o : router_.All())
                {
                    std::string err;
                    if (!router_.SetHashOverride(o.name, o.pe.sha256, ver_label, upstream_url, err))
                        return ErrJson(err);
                }
            }
        }

        if (rust_val && rust_ahk_)
        {
            if (rust_val->IsNull() || (rust_val->IsString() && rust_val->AsString().empty()))
            {
                rust_ahk_->ConfigureStdio(L"");
            }
            else if (rust_val->IsString())
            {
                std::wstring rp = enc::Utf8ToWide(rust_val->AsString());
                DWORD attr = GetFileAttributesW(rp.c_str());
                if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
                    return ErrJson("rust_ahk binary not found: " + rust_val->AsString());
                rust_ahk_->ConfigureStdio(rp);
            }
            else
            {
                return ErrJson("'rust_ahk' must be a string path or empty/null");
            }
        }

        if (reload_profiles)
            router_.ReloadProfiles();
    }

    bool saved = false;
    if (want_save || action == "save")
    {
        std::wstring target_cfg = !cfg_path_arg.empty() ? enc::Utf8ToWide(cfg_path_arg) : router_.ConfigPath();
        if (target_cfg.empty() && !router_.HubDir().empty())
            target_cfg = router_.HubDir() + L"\\..\\oracles.json";
        std::string rust_exe_str;
        if (rust_ahk_ && !rust_ahk_->ExePath().empty())
            rust_exe_str = enc::WideToUtf8(rust_ahk_->ExePath());
        std::string save_err;
        if (!router_.SaveConfigFile(target_cfg, rust_exe_str, save_err))
            return ErrJson(save_err);
        router_.SetConfigPath(target_cfg);
        saved = true;
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("action", json::Value::String(action));
    out.Set("saved", json::Value::Bool(saved));
    if (!router_.ConfigPath().empty())
        out.Set("configPath", json::Value::String(enc::WideToUtf8(router_.ConfigPath())));
    if (!router_.ProfilesDir().empty())
        out.Set("profilesDir", json::Value::String(enc::WideToUtf8(router_.ProfilesDir())));
    out.Set("oracles", BuildOraclesMapJson());
    out.Set("hashOverrides", BuildHashOverridesJson());
    out.Set("latestChecksums", BuildLatestChecksumsJson());
    if (!router_.ConfigWarnings().empty())
    {
        json::Value warns = json::Value::Array();
        for (const auto &w : router_.ConfigWarnings())
            warns.Push(json::Value::String(w));
        out.Set("configWarnings", std::move(warns));
    }
    if (rust_ahk_)
        out.Set("rustAhk", rust_ahk_->Status());
    return out;
}

json::Value ToolRegistry::ToolCheck(const json::Value &args)
{
    const json::Value *sv = args.find("source");
    const json::Value *fv = args.find("file");
    const json::Value *iv = args.find("interpreter");

    std::string source = sv ? sv->AsString() : std::string();
    std::string file = fv ? fv->AsString() : std::string();
    std::string interp = (iv && iv->IsString() && !iv->AsString().empty()) ? iv->AsString() : "auto";

    OneShotRequest req;
    req.is_check = true;
    req.source = source;
    req.file = file;

    if (interp != "auto")
    {
        std::string rust_dialect;
        if (RustAhkClient::ParseRustOracleName(interp, rust_dialect))
        {
            if (!rust_ahk_) return ErrJson("RustAhkClient not initialized");
            std::string inline_src = source;
            if (inline_src.empty() && !file.empty() && !ReadFileUtf8ForInline(file, inline_src))
                return ErrJson("could not read file for Rust ahk check: " + file);
            json::Value r = rust_ahk_->Check(inline_src, rust_dialect);
            if (r.IsObject())
                r.Set("interpreter", json::Value::String(interp));
            return r;
        }
        Oracle o;
        std::string err;
        if (!router_.Resolve(interp, o, err))
            return ErrJson(err);
        OneShotResult r = sessions_.RunOneShot(o, req);
        return FormatCheckJson(r, o.name);
    }

    std::vector<Oracle> candidates = router_.PrimaryAutoOrder();
    if (candidates.empty())
        return ErrJson("no AutoHotkey oracles found");

    std::string effective_src = source;
    if (effective_src.empty() && !file.empty())
        ReadFileUtf8ForInline(file, effective_src);
    RequiresSpec rspec = OracleRouter::ParseRequires(effective_src);
    if (rspec.found)
    {
        std::vector<Oracle> filtered;
        for (const auto &o : candidates)
        {
            if (rspec.is_v1 && (o.dialect == Dialect::V1 || o.dialect == Dialect::HV1))
                filtered.push_back(o);
            else if (rspec.is_v21_alpha && o.dialect == Dialect::V21)
                filtered.push_back(o);
            else if (rspec.is_v2 && (o.dialect == Dialect::V2 || o.dialect == Dialect::V21 || o.dialect == Dialect::HV2))
                filtered.push_back(o);
        }
        if (!filtered.empty())
        {
            OneShotResult r = sessions_.RunOneShot(filtered[0], req);
            return FormatCheckJson(r, filtered[0].name);
        }
    }

    std::vector<std::string> loads_in;
    std::vector<std::string> tried;
    OneShotResult first_fail;
    bool has_first_fail = false;
    bool has_v1_ok = false;
    bool has_v2_ok = false;
    Oracle chosen_ok;
    OneShotResult chosen_res;

    for (const auto &o : candidates)
    {
        tried.push_back(o.name);
        OneShotResult r = sessions_.RunOneShot(o, req);
        if (r.ok)
        {
            loads_in.push_back(o.name);
            if (o.IsV1()) has_v1_ok = true;
            else has_v2_ok = true;
            if (!chosen_ok.available)
            {
                chosen_ok = o;
                chosen_res = r;
            }
        }
        else if (!has_first_fail)
        {
            first_fail = r;
            has_first_fail = true;
        }
    }

    if (!loads_in.empty())
    {
        json::Value out = FormatCheckJson(chosen_res, chosen_ok.name);
        json::Value li = json::Value::Array();
        for (const auto &n : loads_in)
            li.Push(json::Value::String(n));
        out.Set("loads_in", std::move(li));
        if (has_v1_ok && has_v2_ok)
            out.Set("ambiguous", json::Value::Bool(true));
        return out;
    }

    json::Value out = FormatCheckJson(first_fail, candidates[0].name);
    json::Value tr = json::Value::Array();
    for (const auto &n : tried)
        tr.Push(json::Value::String(n));
    out.Set("tried", std::move(tr));
    return out;
}

json::Value ToolRegistry::ToolRun(const json::Value &args)
{
    const json::Value *sv = args.find("source");
    const json::Value *fv = args.find("file");
    const json::Value *iv = args.find("interpreter");
    const json::Value *av = args.find("args");
    const json::Value *inv = args.find("stdin");
    const json::Value *cwdv = args.find("cwd");
    const json::Value *envv = args.find("env");
    const json::Value *tov = args.find("timeout_ms");
    const json::Value *trv = args.find("trace");

    OneShotRequest req;
    req.is_check = false;
    req.source = sv ? sv->AsString() : std::string();
    req.file = fv ? fv->AsString() : std::string();
    if (av && av->IsArray())
        for (const auto &item : av->items)
            if (item.IsString())
                req.args.push_back(item.AsString());
    if (inv && inv->IsString()) req.stdin_data = inv->AsString();
    if (cwdv && cwdv->IsString()) req.cwd = cwdv->AsString();
    if (envv && envv->IsObject()) req.env = *envv;
    if (tov && tov->IsNumber() && tov->AsInt64(0) > 0) req.timeout_ms = (DWORD)tov->AsInt64(60000);
    if (trv && trv->IsBool()) req.trace = trv->AsBool(false);
    if (const json::Value *rgv = args.find("render_gui"))
        if (rgv->IsBool()) req.render_gui = rgv->AsBool(false);
    if (const json::Value *bhv = args.find("block_hooks"))
        if (bhv->IsBool()) req.block_hooks = bhv->AsBool(false);
    if (const json::Value *khv = args.find("key_history"))
        if (khv->IsBool()) req.key_history = khv->AsBool(false);
    req.win32_categories_mask = ParseWin32MaskArg(args.find("win32_categories"));
    if (req.win32_categories_mask != 0)
        req.trace = true;

    std::string interp = (iv && iv->IsString() && !iv->AsString().empty()) ? iv->AsString() : "auto";
    {
        std::string rust_dialect;
        if (RustAhkClient::ParseRustOracleName(interp, rust_dialect))
        {
            if (!rust_ahk_) return ErrJson("RustAhkClient not initialized");
            std::string inline_src = req.source;
            if (inline_src.empty() && !req.file.empty() && !ReadFileUtf8ForInline(req.file, inline_src))
                return ErrJson("could not read file for Rust ahk run: " + req.file);
            uint32_t cap = 0;
            if (const json::Value *cv = args.find("trace_capacity"))
                if (cv->IsNumber() && cv->AsInt64(0) > 0)
                    cap = (uint32_t)cv->AsInt64(0);
            json::Value r = rust_ahk_->Run(inline_src, rust_dialect, req.args, req.trace, cap, req.timeout_ms);
            if (r.IsObject())
                r.Set("interpreter", json::Value::String(interp));
            return r;
        }
    }
    Oracle chosen;
    if (interp == "auto")
    {
        json::Value chk = ToolCheck(args);
        const json::Value *chosen_name = chk.find("interpreter");
        if (!chk.find("ok") || !chk.find("ok")->AsBool(false))
        {
            std::vector<Oracle> cands = router_.PrimaryAutoOrder();
            if (cands.empty()) return chk;
            chosen = cands[0];
        }
        else if (chosen_name)
        {
            std::string err;
            if (!router_.Resolve(chosen_name->AsString(), chosen, err))
                return ErrJson(err);
        }
    }
    else
    {
        std::string err;
        if (!router_.Resolve(interp, chosen, err))
            return ErrJson(err);
    }

    OneShotResult r = sessions_.RunOneShot(chosen, req);
    if (!r.started)
        return ErrJson(r.error_message);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("interpreter", json::Value::String(chosen.name));
    out.Set("output", json::Value::String(r.output));
    out.Set("code", json::Value::Int((int64_t)(int)r.exit_code));
    out.Set("hung", json::Value::Bool(r.hung));
    out.Set("died", json::Value::Bool(r.died));
    if (r.died)
    {
        out.Set("faultCode", json::Value::String(r.fault_code));
        if (!r.crash_report.IsNull())
            out.Set("crashReport", r.crash_report);
    }
    out.Set("desktopLeaks", json::Value::Int(r.desktop_leaks));
    if (r.peak_memory_bytes > 0)
        out.Set("peakMemoryMB", json::Value::Double((double)r.peak_memory_bytes / (1024.0 * 1024.0)));

    json::Value errs = json::Value::Array();
    for (const auto &e : r.errors) errs.Push(json::Value::String(e));
    out.Set("errors", std::move(errs));

    json::Value warns = json::Value::Array();
    for (const auto &w : r.warnings) warns.Push(json::Value::String(w));
    out.Set("warnings", std::move(warns));

    json::Value dlgs = json::Value::Array();
    for (const auto &d : r.dialogs) dlgs.Push(d);
    out.Set("dialogs", std::move(dlgs));

    if (req.trace)
    {
        if (!r.trace.IsNull()) out.Set("trace", r.trace);
        if (!r.profile.IsNull()) out.Set("profile", r.profile);
    }
    if (req.key_history || !r.key_history.IsNull())
    {
        if (!r.key_history.IsNull())
            out.Set("keyHistory", r.key_history);
        else
            out.Set("keyHistory", json::Value::Object());
    }

    return out;
}

json::Value ToolRegistry::ToolRustAhkSurface(const json::Value &args)
{
    if (!rust_ahk_) return ErrJson("RustAhkClient not initialized");
    std::string dialect = args.find("dialect") ? args.find("dialect")->AsString() : "v2";
    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();
    return rust_ahk_->Surface(dialect, name);
}

json::Value ToolRegistry::ToolProbeMatrix(const json::Value &args)
{
    const json::Value *cv = args.find("cases");
    if (!cv || !cv->IsArray() || cv->items.empty())
        return ErrJson("cases must be a non-empty array");

    std::string mode = args.find("mode") ? args.find("mode")->AsString() : "check";
    if (mode != "check" && mode != "run")
        return ErrJson("mode must be 'check' or 'run'");

    std::vector<std::string> interps;
    if (const json::Value *iv = args.find("interpreters"))
    {
        if (iv->IsArray())
        {
            for (const auto &it : iv->items)
                if (it.IsString() && !it.AsString().empty())
                    interps.push_back(it.AsString());
        }
    }
    if (interps.empty())
    {
        for (const auto &o : router_.PrimaryAutoOrder())
            interps.push_back(o.name);
        if (rust_ahk_ && rust_ahk_->IsConfigured())
            interps.push_back("rust-v2.1");
    }
    if (interps.empty())
        return ErrJson("no interpreters configured for probe_matrix");

    uint32_t w32_mask = ParseWin32MaskArg(args.find("win32_categories"));
    bool trace = (args.find("trace") && args.find("trace")->AsBool(false)) || (w32_mask != 0);
    DWORD timeout_ms = (args.find("timeout_ms") && args.find("timeout_ms")->IsNumber() &&
                        args.find("timeout_ms")->AsInt64(0) > 0)
                           ? (DWORD)args.find("timeout_ms")->AsInt64(15000)
                           : 15000;

    json::Value results = json::Value::Array();
    int64_t diverged_count = 0;

    for (size_t ci = 0; ci < cv->items.size(); ++ci)
    {
        const json::Value &cobj = cv->items[ci];
        std::string cname = cobj.find("name") ? cobj.find("name")->AsString() : ("case-" + std::to_string(ci + 1));
        std::string csrc = cobj.find("source") ? cobj.find("source")->AsString() : std::string();
        // A case may name the file the script lives in: the text is still
        // the `source` when the case carries one, and the file is the place
        // of it -- the includes resolve beside it, and `A_LineFile` answers
        // it. A case with a file and no source is read from the file.
        std::string cfile = cobj.find("file") ? cobj.find("file")->AsString() : std::string();
        std::string cdir;
        if (!cfile.empty() && csrc.empty())
        {
            std::ifstream in(std::filesystem::u8path(cfile), std::ios::binary);
            if (!in)
            {
                json::Value row = json::Value::Object();
                row.Set("name", json::Value::String(cname));
                row.Set("diverged", json::Value::Bool(false));
                json::Value outcomes = json::Value::Object();
                std::string err = "probe case file cannot be opened: " + cfile;
                outcomes.Set("error", json::Value::String(err));
                row.Set("outcomes", std::move(outcomes));
                results.Push(std::move(row));
                continue;
            }
            std::ostringstream ss;
            ss << in.rdbuf();
            csrc = ss.str();
        }
        if (!cfile.empty())
        {
            std::filesystem::path p = std::filesystem::u8path(cfile);
            if (p.has_parent_path())
                cdir = p.parent_path().u8string();
        }
        std::vector<std::string> cargs;
        if (const json::Value *av = cobj.find("args"))
        {
            if (av->IsArray())
                for (const auto &it : av->items)
                    if (it.IsString()) cargs.push_back(it.AsString());
        }

        json::Value outcomes = json::Value::Object();
        bool have_baseline = false;
        bool base_ok = false;
        std::string base_out;
        bool case_diverged = false;

        for (const std::string &interp : interps)
        {
            json::Value item;
            std::string rust_dialect;
            if (RustAhkClient::ParseRustOracleName(interp, rust_dialect))
            {
                if (!rust_ahk_)
                    item = ErrJson("RustAhkClient not initialized");
                else if (mode == "check")
                    item = rust_ahk_->Check(csrc, rust_dialect, cfile);
                else
                    item = rust_ahk_->Run(csrc, rust_dialect, cargs, trace, 0, 0, cfile);
            }
            else
            {
                Oracle o;
                std::string rerr;
                if (!router_.Resolve(interp, o, rerr))
                {
                    item = ErrJson(rerr);
                }
                else
                {
                    OneShotRequest req;
                    req.is_check = (mode == "check");
                    req.source = csrc;
                    req.file = cfile;
                    req.cwd = cdir;
                    req.args = cargs;
                    req.timeout_ms = timeout_ms;
                    req.trace = (!req.is_check && trace);
                    req.win32_categories_mask = (!req.is_check) ? w32_mask : 0;
                    OneShotResult r = sessions_.RunOneShot(o, req);
                    if (req.is_check)
                    {
                        item = FormatCheckJson(r, interp);
                    }
                    else
                    {
                        item = json::Value::Object();
                        bool ok = r.started && !r.died && !r.hung && r.errors.empty();
                        item.Set("ok", json::Value::Bool(ok));
                        item.Set("output", json::Value::String(r.output));
                        item.Set("code", json::Value::Int((int64_t)(int)r.exit_code));
                        item.Set("died", json::Value::Bool(r.died));
                        item.Set("hung", json::Value::Bool(r.hung));
                        if (!r.errors.empty())
                            item.Set("error", json::Value::String(r.errors[0]));
                        else if (!r.error_message.empty())
                            item.Set("error", json::Value::String(r.error_message));
                        if (!r.dialogs.empty())
                        {
                            json::Value dlgs = json::Value::Array();
                            dlgs.items = r.dialogs;
                            item.Set("dialogs", std::move(dlgs));
                        }
                        if (!r.trace.IsNull())
                        {
                            json::Value w32_arr = json::Value::Array();
                            if (const json::Value *evs = r.trace.find("events"))
                            {
                                for (const auto &ev : evs->items)
                                {
                                    const json::Value *kd = ev.find("kind");
                                    if (kd && kd->AsString() == "win32")
                                        w32_arr.Push(ev);
                                }
                            }
                            if (!w32_arr.items.empty())
                                item.Set("win32Calls", std::move(w32_arr));
                        }
                    }
                }
            }

            bool this_ok = item.find("ok") ? item.find("ok")->AsBool(false) : false;
            std::string this_out;
            if (const json::Value *cv_str = item.find("console"); cv_str && cv_str->IsString())
            {
                this_out = cv_str->AsString();
            }
            else if (const json::Value *ov = item.find("output"))
            {
                if (ov->IsString())
                    this_out = ov->AsString();
                else if (ov->IsArray())
                {
                    for (const auto &el : ov->items)
                        if (el.IsString()) this_out += el.AsString();
                }
            }
            if (!have_baseline)
            {
                have_baseline = true;
                base_ok = this_ok;
                base_out = this_out;
            }
            else if (this_ok != base_ok || (mode == "run" && this_out != base_out))
            {
                case_diverged = true;
            }
            outcomes.Set(interp, std::move(item));
        }

        if (case_diverged)
            diverged_count++;
        json::Value row = json::Value::Object();
        row.Set("name", json::Value::String(cname));
        row.Set("diverged", json::Value::Bool(case_diverged));
        row.Set("outcomes", std::move(outcomes));
        results.Push(std::move(row));
    }

    json::Value interps_arr = json::Value::Array();
    for (const auto &n : interps)
        interps_arr.Push(json::Value::String(n));

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("mode", json::Value::String(mode));
    out.Set("interpreters", std::move(interps_arr));
    out.Set("totalCases", json::Value::Int((int64_t)cv->items.size()));
    out.Set("divergedCases", json::Value::Int(diverged_count));
    out.Set("results", std::move(results));
    return out;
}

} // namespace hub
