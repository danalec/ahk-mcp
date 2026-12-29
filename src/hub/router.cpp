// Multi-oracle registry and auto-dialect router for ahk-mcp.exe.

#include "router.h"
#include "../common/encoding.h"
#include "../common/json.h"

#include <windows.h>
#include <algorithm>
#include <mutex>
#include <set>

namespace hub {

namespace {

using enc::EnvW;
using enc::FileExistsW;
using enc::TrimAscii;

bool ReadFileStrMax(const std::wstring &path, std::string &out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 4 * 1024 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    bool ok = ReadFile(h, &out[0], (DWORD)out.size(), &rd, nullptr) != FALSE;
    CloseHandle(h);
    if (ok)
        out.resize((size_t)rd);
    return ok;
}

bool WriteFileStr(const std::wstring &path, const std::string &content, std::string &out_err)
{
    std::wstring tmp_path = path + L".tmp." + std::to_wstring((unsigned long)GetCurrentProcessId());
    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        out_err = "cannot open config file for writing: " + enc::WideToUtf8(path);
        return false;
    }
    size_t total = 0;
    while (total < content.size())
    {
        DWORD chunk = (DWORD)std::min<size_t>(content.size() - total, 1024 * 1024);
        DWORD written = 0;
        if (!WriteFile(h, content.data() + total, chunk, &written, nullptr) || written == 0)
        {
            CloseHandle(h);
            DeleteFileW(tmp_path.c_str());
            out_err = "failed writing config file: " + enc::WideToUtf8(path);
            return false;
        }
        total += written;
    }
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!MoveFileExW(tmp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileW(tmp_path.c_str());
        out_err = "failed atomically replacing config file: " + enc::WideToUtf8(path);
        return false;
    }
    return true;
}

Dialect ParseDialectStr(const std::string &s)
{
    std::string low = enc::ToLowerAscii(s);
    if (low == "v1") return Dialect::V1;
    if (low == "v2") return Dialect::V2;
    if (low == "v2.1") return Dialect::V21;
    if (low == "h-v1") return Dialect::HV1;
    if (low == "h-v2") return Dialect::HV2;
    return Dialect::Unknown;
}

Dialect DialectForOracleName(const std::string &cname, const std::string &ver, const std::string &path_utf8)
{
    std::string low = enc::ToLowerAscii(cname);
    if (low == "v1" || low == "v1-x86") return Dialect::V1;
    if (low == "v2" || low == "v2-x86") return Dialect::V2;
    if (low == "v2.1" || low == "v2.1-x86") return Dialect::V21;
    if (low == "h-v1" || low == "h-v1-x86") return Dialect::HV1;
    if (low == "h-v2" || low == "h-v2-x86") return Dialect::HV2;
    std::string lpath = enc::ToLowerAscii(path_utf8);
    bool h_hint = (lpath.find("ahkdll") != std::string::npos || lpath.find("ahk_h") != std::string::npos);
    return OracleRouter::InferDialectFromVersion(ver, h_hint);
}

std::wstring NormalizeFull(const std::wstring &p)
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(p.c_str(), (DWORD)_countof(buf), buf, nullptr);
    return n ? std::wstring(buf, (size_t)n) : p;
}

bool DirExistsW(const std::wstring &p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring ParentDir(const std::wstring &p)
{
    std::wstring full = NormalizeFull(p);
    size_t slash = full.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash == 0)
        return full;
    std::wstring parent = full.substr(0, slash);
    if (parent.size() == 2 && parent[1] == L':')
        return parent + L"\\";
    return parent;
}

} // namespace

bool OracleRouter::NormalizeSha256(const std::string &raw, std::string &out_lower)
{
    std::string s = TrimAscii(raw);
    std::string low = enc::ToLowerAscii(s);
    if (low.rfind("sha256:", 0) == 0)
        low = TrimAscii(low.substr(7));
    if (low.size() != 64)
        return false;
    for (char c : low)
    {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    out_lower = std::move(low);
    return true;
}

std::string OracleRouter::CanonicalOracleName(const std::string &name)
{
    std::string trimmed = TrimAscii(name);
    std::string low = enc::ToLowerAscii(trimmed);
    if (low == "v1" || low == "v1-x86" ||
        low == "v2" || low == "v2-x86" ||
        low == "v2.1" || low == "v2.1-x86" ||
        low == "h-v1" || low == "h-v1-x86" ||
        low == "h-v2" || low == "h-v2-x86")
    {
        return low;
    }
    if (low == "v21") return "v2.1";
    if (low == "v21-x86") return "v2.1-x86";
    if (low == "hv1") return "h-v1";
    if (low == "hv1-x86") return "h-v1-x86";
    if (low == "hv2") return "h-v2";
    if (low == "hv2-x86") return "h-v2-x86";
    if (low == "keysharp" || low == "ks") return "keysharp";
    if (low == "autoit" || low == "autoit3" || low == "au3") return "autoit";
    if (low == "autoit-x86" || low == "autoit3-x86") return "autoit-x86";
    if (low == "autoitx" || low == "autoitx3" || low == "au3x") return "autoitx";
    if (low == "autoitx-x86" || low == "autoitx3-x86") return "autoitx-x86";
    return trimmed;
}

Dialect OracleRouter::InferDialectFromVersion(const std::string &ver, bool is_h_hint)
{
    if (ver.rfind("1.", 0) == 0)
        return is_h_hint ? Dialect::HV1 : Dialect::V1;
    if (ver.rfind("2.1", 0) == 0)
        return Dialect::V21;
    if (ver.rfind("2.", 0) == 0)
        return is_h_hint ? Dialect::HV2 : Dialect::V2;
    return is_h_hint ? Dialect::HV2 : Dialect::Unknown;
}

void OracleRouter::LoadProfiles(const std::wstring &profiles_dir)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    LoadProfilesLocked(profiles_dir);
}

void OracleRouter::LoadProfilesLocked(const std::wstring &profiles_dir)
{
    profiles_dir_ = profiles_dir;
    profiles_.clear();
    if (profiles_dir.empty())
    {
        ReevaluateAllLocked();
        return;
    }

    std::wstring dir = profiles_dir;
    if (dir.back() != L'\\' && dir.back() != L'/')
        dir += L'\\';
    std::wstring pat = dir + L"*.json";

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pat.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE)
    {
        ReevaluateAllLocked();
        return;
    }

    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        std::string raw;
        if (!ReadFileStrMax(dir + fd.cFileName, raw))
            continue;
        json::Value doc;
        if (!json::Parse(raw, doc) || !doc.IsObject())
            continue;
        std::string sha = doc.find("sha256") ? enc::ToLowerAscii(doc.find("sha256")->AsString()) : std::string();
        if (sha.empty())
            continue;

        ProfileEntry pe_entry;
        pe_entry.name = doc.find("name") ? doc.find("name")->AsString() : enc::WideToUtf8(fd.cFileName);
        pe_entry.oracle = doc.find("oracle") ? doc.find("oracle")->AsString() : std::string();
        pe_entry.dialect = doc.find("dialect") ? ParseDialectStr(doc.find("dialect")->AsString()) : Dialect::Unknown;
        pe_entry.version = doc.find("version") ? doc.find("version")->AsString() : std::string();
        pe_entry.sha256 = std::move(sha);
        pe_entry.bits = (int)(doc.find("bits") ? doc.find("bits")->AsInt64(0) : 0);
        pe_entry.is_latest = doc.find("isLatest") ? doc.find("isLatest")->AsBool(false) : false;
        pe_entry.upstream_url = doc.find("upstreamUrl") ? doc.find("upstreamUrl")->AsString() : std::string();
        if (const json::Value *qv = doc.find("quirks"); qv && qv->IsArray())
        {
            for (const auto &item : qv->items)
                if (item.IsString() && !item.AsString().empty())
                    pe_entry.quirks.push_back(item.AsString());
        }
        profiles_.push_back(std::move(pe_entry));
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    ReevaluateAllLocked();
}

void OracleRouter::ReloadProfiles()
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    LoadProfilesLocked(profiles_dir_);
    RediscoverDefaultsLocked();
}

const ProfileEntry *OracleRouter::FindProfileBySha256Locked(const std::string &sha256) const
{
    if (sha256.empty())
        return nullptr;
    std::string low = enc::ToLowerAscii(sha256);
    for (const auto &p : profiles_)
    {
        if (p.sha256 == low)
            return &p;
    }
    return nullptr;
}

const ProfileEntry *OracleRouter::FindLatestProfileForOracleLocked(const std::string &oracle_name) const
{
    if (oracle_name.empty())
        return nullptr;
    for (const auto &p : profiles_)
    {
        if (p.is_latest && p.oracle == oracle_name)
            return &p;
    }
    return nullptr;
}

bool OracleRouter::FindProfileBySha256(const std::string &sha256, ProfileEntry &out) const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    if (const ProfileEntry *p = FindProfileBySha256Locked(sha256))
    {
        out = *p;
        return true;
    }
    return false;
}

bool OracleRouter::FindLatestProfileForOracle(const std::string &oracle_name, ProfileEntry &out) const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    if (const ProfileEntry *p = FindLatestProfileForOracleLocked(oracle_name))
    {
        out = *p;
        return true;
    }
    return false;
}

std::string OracleRouter::ExpectedLatestSha256Locked(const std::string &oracle_name, bool *out_overridden) const
{
    std::string cname = CanonicalOracleName(oracle_name);
    auto it = hash_overrides_.find(cname);
    if (it != hash_overrides_.end())
    {
        if (out_overridden)
            *out_overridden = true;
        return it->second.sha256;
    }
    if (out_overridden)
        *out_overridden = false;
    if (const ProfileEntry *lp = FindLatestProfileForOracleLocked(cname))
        return lp->sha256;
    return std::string();
}

std::string OracleRouter::ExpectedLatestSha256(const std::string &oracle_name, bool *out_overridden) const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    return ExpectedLatestSha256Locked(oracle_name, out_overridden);
}

std::map<std::string, HashOverride> OracleRouter::HashOverrides() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    return hash_overrides_;
}

std::wstring OracleRouter::ProfilesDir() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    return profiles_dir_;
}

std::wstring OracleRouter::HubDir() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    return hub_dir_;
}

std::wstring OracleRouter::ConfigPath() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    return config_path_;
}

void OracleRouter::SetConfigPath(const std::wstring &p)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    config_path_ = p;
}

std::vector<std::string> OracleRouter::ConfigWarnings() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    return config_warnings_;
}

void OracleRouter::AddWarning(const std::string &w)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    config_warnings_.push_back(w);
}

std::vector<Oracle> OracleRouter::All() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    return oracles_;
}

std::vector<ProfileEntry> OracleRouter::Profiles() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    return profiles_;
}

void OracleRouter::ApplyProfileMatchLocked(Oracle &o) const
{
    o.profile_name.clear();
    o.profile_version.clear();
    o.quirks.clear();
    o.checksum_matched = false;
    o.is_latest_checksum = false;
    o.hash_overridden = false;

    if (const ProfileEntry *p = FindProfileBySha256Locked(o.pe.sha256))
    {
        o.profile_name = p->name;
        o.profile_version = p->version;
        o.quirks = p->quirks;
        o.checksum_matched = true;
        o.is_latest_checksum = p->is_latest;
        if (p->dialect != Dialect::Unknown)
            o.dialect = p->dialect;
    }

    auto it = hash_overrides_.find(o.name);
    if (it != hash_overrides_.end())
    {
        o.hash_overridden = true;
        bool eq = (!o.pe.sha256.empty() && enc::ToLowerAscii(o.pe.sha256) == it->second.sha256);
        o.checksum_matched = eq;
        o.is_latest_checksum = eq;
        if (eq)
        {
            if (!it->second.version.empty())
                o.profile_version = it->second.version;
            if (o.profile_name.empty())
                o.profile_name = "custom:" + o.name;
        }
    }
}

void OracleRouter::ReevaluateAllLocked()
{
    for (auto &o : oracles_)
        ApplyProfileMatchLocked(o);
}

void OracleRouter::ReevaluateAll()
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    ReevaluateAllLocked();
}

void OracleRouter::RegisterCandidateLocked(const std::string &name, Dialect d, const std::wstring &raw_path, bool pinned)
{
    if (raw_path.empty())
        return;
    std::wstring path = NormalizeFull(raw_path);
    if (!FileExistsW(path))
        return;

    pe::Info info;
    if (!pe::InspectFile(path, info))
        return;
    Oracle o;
    o.name = name;
    o.path = path;
    o.dialect = (d == Dialect::Unknown) ? InferDialectFromVersion(info.file_version) : d;
    o.pe = info;
    o.available = true;
    o.pinned = pinned;
    ApplyProfileMatchLocked(o);

    for (auto &existing : oracles_)
    {
        if (existing.name == name)
        {
            if (existing.pinned)
                return;
            bool replace = pinned ||
                           (!existing.is_latest_checksum && o.is_latest_checksum) ||
                           (!existing.checksum_matched && o.checksum_matched);
            if (replace)
                existing = std::move(o);
            return;
        }
    }
    oracles_.push_back(std::move(o));
}

bool OracleRouter::SetOraclePathLocked(const std::string &name, const std::wstring &raw_path, std::string &out_err)
{
    std::string cname = CanonicalOracleName(name);
    if (cname.empty())
    {
        out_err = "oracle name cannot be empty";
        return false;
    }
    if (raw_path.empty())
    {
        out_err = "oracle path cannot be empty for '" + cname + "'";
        return false;
    }
    std::wstring path = NormalizeFull(raw_path);
    if (!FileExistsW(path))
    {
        out_err = "oracle binary not found: " + enc::WideToUtf8(raw_path);
        return false;
    }
    pe::Info info;
    if (!pe::InspectFile(path, info))
    {
        out_err = "oracle is not a valid x64/x86 PE binary: " + enc::WideToUtf8(path);
        return false;
    }

    Oracle o;
    o.name = cname;
    o.path = path;
    o.dialect = DialectForOracleName(cname, info.file_version, enc::WideToUtf8(path));
    o.pe = info;
    o.available = true;
    o.pinned = true;
    ApplyProfileMatchLocked(o);

    for (auto &existing : oracles_)
    {
        if (existing.name == cname)
        {
            existing = std::move(o);
            return true;
        }
    }
    oracles_.push_back(std::move(o));
    return true;
}

bool OracleRouter::SetOraclePath(const std::string &name, const std::wstring &raw_path, std::string &out_err)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    return SetOraclePathLocked(name, raw_path, out_err);
}

void OracleRouter::AddOverride(const std::string &name, const std::wstring &raw_path)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    std::string err;
    if (!SetOraclePathLocked(name, raw_path, err))
        config_warnings_.push_back(err);
}

bool OracleRouter::ClearOraclePath(const std::string &name)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    std::string cname = CanonicalOracleName(name);
    bool removed = false;
    for (auto it = oracles_.begin(); it != oracles_.end(); )
    {
        if (it->name == cname)
        {
            it = oracles_.erase(it);
            removed = true;
        }
        else
        {
            ++it;
        }
    }
    RediscoverDefaultsLocked();
    return removed;
}

void OracleRouter::ClearAllOraclePaths()
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    for (auto it = oracles_.begin(); it != oracles_.end(); )
    {
        if (it->pinned)
            it = oracles_.erase(it);
        else
            ++it;
    }
    RediscoverDefaultsLocked();
}

bool OracleRouter::SetHashOverrideLocked(const std::string &name, const std::string &sha256,
                                         const std::string &version, const std::string &upstream_url,
                                         std::string &out_err)
{
    std::string cname = CanonicalOracleName(name);
    if (cname.empty())
    {
        out_err = "oracle name cannot be empty";
        return false;
    }
    std::string norm_sha;
    if (!NormalizeSha256(sha256, norm_sha))
    {
        out_err = "invalid sha256 for '" + cname + "': expected 64 hex characters";
        return false;
    }

    HashOverride ov;
    ov.sha256 = std::move(norm_sha);
    ov.version = TrimAscii(version);
    ov.upstream_url = TrimAscii(upstream_url);
    hash_overrides_[cname] = std::move(ov);

    ReevaluateAllLocked();
    RediscoverDefaultsLocked();
    return true;
}

bool OracleRouter::SetHashOverride(const std::string &name, const std::string &sha256,
                                   const std::string &version, const std::string &upstream_url,
                                   std::string &out_err)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    return SetHashOverrideLocked(name, sha256, version, upstream_url, out_err);
}

bool OracleRouter::ClearHashOverride(const std::string &name)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    std::string cname = CanonicalOracleName(name);
    bool removed = hash_overrides_.erase(cname) > 0;
    ReevaluateAllLocked();
    RediscoverDefaultsLocked();
    return removed;
}

void OracleRouter::ClearAllHashOverrides()
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    hash_overrides_.clear();
    ReevaluateAllLocked();
    RediscoverDefaultsLocked();
}

void OracleRouter::LoadEnvOverrides()
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    struct EnvHashMap {
        const wchar_t *env;
        const char *name;
    } hash_maps[] = {
        {L"AHK_MCP_HASH_V1", "v1"},
        {L"AHK_MCP_HASH_V1_X86", "v1-x86"},
        {L"AHK_MCP_HASH_V2", "v2"},
        {L"AHK_MCP_HASH_V2_X86", "v2-x86"},
        {L"AHK_MCP_HASH_V21", "v2.1"},
        {L"AHK_MCP_HASH_V21_X86", "v2.1-x86"},
        {L"AHK_MCP_HASH_HV1", "h-v1"},
        {L"AHK_MCP_HASH_HV1_X86", "h-v1-x86"},
        {L"AHK_MCP_HASH_HV2", "h-v2"},
        {L"AHK_MCP_HASH_HV2_X86", "h-v2-x86"},
    };
    for (const auto &hm : hash_maps)
    {
        std::wstring v = EnvW(hm.env);
        if (!v.empty())
        {
            std::string err;
            if (!SetHashOverrideLocked(hm.name, enc::WideToUtf8(v), "", "", err))
                config_warnings_.push_back(std::string("env ") + enc::WideToUtf8(hm.env) + ": " + err);
        }
    }

    struct EnvOracleMap {
        const wchar_t *env;
        const char *name;
    } oracle_maps[] = {
        {L"AHK_MCP_ORACLE_V1", "v1"},
        {L"AHK_MCP_ORACLE_V1_X86", "v1-x86"},
        {L"AHK_MCP_ORACLE_V2", "v2"},
        {L"AHK_MCP_ORACLE_V2_X86", "v2-x86"},
        {L"AHK_MCP_ORACLE_V21", "v2.1"},
        {L"AHK_MCP_ORACLE_V21_X86", "v2.1-x86"},
        {L"AHK_MCP_ORACLE_HV1", "h-v1"},
        {L"AHK_MCP_ORACLE_HV1_X86", "h-v1-x86"},
        {L"AHK_MCP_ORACLE_HV2", "h-v2"},
        {L"AHK_MCP_ORACLE_HV2_X86", "h-v2-x86"},
    };
    for (const auto &om : oracle_maps)
    {
        std::wstring v = EnvW(om.env);
        if (!v.empty())
        {
            std::string err;
            if (!SetOraclePathLocked(om.name, v, err))
                config_warnings_.push_back(std::string("env ") + enc::WideToUtf8(om.env) + ": " + err);
        }
    }
}

bool OracleRouter::LoadConfigFile(const std::wstring &config_path, ConfigExtras *extras,
                                  std::string &out_err, bool strict)
{
    if (config_path.empty())
    {
        out_err = "config path cannot be empty";
        return false;
    }
    std::wstring norm_path = NormalizeFull(config_path);
    std::string raw;
    if (!ReadFileStrMax(norm_path, raw))
    {
        out_err = "cannot read config file: " + enc::WideToUtf8(norm_path);
        return false;
    }
    json::Value doc;
    if (!json::Parse(raw, doc) || !doc.IsObject())
    {
        out_err = "invalid JSON object in config file: " + enc::WideToUtf8(norm_path);
        return false;
    }

    std::unique_lock<std::shared_mutex> lock(mu_);
    config_path_ = norm_path;

    auto record_err = [&](const std::string &e) -> bool {
        if (strict)
        {
            out_err = e;
            return false;
        }
        config_warnings_.push_back(e);
        return true;
    };

    if (const json::Value *hv = doc.find("hashes"))
    {
        if (!hv->IsObject())
            return record_err("config 'hashes' must be an object");
        for (const auto &m : hv->members)
        {
            std::string sha, ver, url, err;
            if (m.second.IsString())
            {
                sha = m.second.AsString();
            }
            else if (m.second.IsObject())
            {
                if (const json::Value *sv = m.second.find("sha256")) sha = sv->AsString();
                if (const json::Value *vv = m.second.find("version")) ver = vv->AsString();
                if (const json::Value *uv = m.second.find("upstreamUrl")) url = uv->AsString();
                else if (const json::Value *uv2 = m.second.find("upstream_url")) url = uv2->AsString();
            }
            else
            {
                if (!record_err("invalid hash entry for '" + m.first + "'"))
                    return false;
                continue;
            }
            if (!sha.empty() && !SetHashOverrideLocked(m.first, sha, ver, url, err))
            {
                if (!record_err(err))
                    return false;
            }
        }
    }

    if (const json::Value *ov = doc.find("oracles"))
    {
        if (!ov->IsObject())
            return record_err("config 'oracles' must be an object");
        for (const auto &m : ov->members)
        {
            std::string path_str, sha, ver, url, err;
            if (m.second.IsString())
            {
                path_str = m.second.AsString();
            }
            else if (m.second.IsObject())
            {
                if (const json::Value *pv = m.second.find("path")) path_str = pv->AsString();
                if (const json::Value *sv = m.second.find("sha256")) sha = sv->AsString();
                if (const json::Value *vv = m.second.find("version")) ver = vv->AsString();
                if (const json::Value *uv = m.second.find("upstreamUrl")) url = uv->AsString();
                else if (const json::Value *uv2 = m.second.find("upstream_url")) url = uv2->AsString();
            }
            else
            {
                if (!record_err("invalid oracle entry for '" + m.first + "'"))
                    return false;
                continue;
            }
            if (!sha.empty() && !SetHashOverrideLocked(m.first, sha, ver, url, err))
            {
                if (!record_err(err))
                    return false;
            }
            if (!path_str.empty() && !SetOraclePathLocked(m.first, enc::Utf8ToWide(path_str), err))
            {
                if (!record_err(err))
                    return false;
            }
        }
    }

    if (extras)
    {
        if (const json::Value *rv = doc.find("rustAhk"))
            extras->rust_ahk = rv->AsString();
        else if (const json::Value *rv2 = doc.find("rust_ahk"))
            extras->rust_ahk = rv2->AsString();

        if (const json::Value *rt = doc.find("rustAhkTcp"))
            extras->rust_ahk_tcp = rt->AsString();
        else if (const json::Value *rt2 = doc.find("rust_ahk_tcp"))
            extras->rust_ahk_tcp = rt2->AsString();

        if (const json::Value *tk = doc.find("rustAhkToken"))
            extras->rust_ahk_token = tk->AsString();
        else if (const json::Value *tk2 = doc.find("rust_ahk_token"))
            extras->rust_ahk_token = tk2->AsString();

        if (const json::Value *tp = doc.find("toolProfile"))
            extras->tool_profile = tp->AsString();
        else if (const json::Value *tp2 = doc.find("tool_profile"))
            extras->tool_profile = tp2->AsString();

        if (const json::Value *up = doc.find("upstreams"))
            extras->upstreams = *up;
        else if (const json::Value *ms = doc.find("mcpServers"))
            extras->upstreams = *ms;

        if (const json::Value *rg = doc.find("rag"))
            extras->rag = *rg;
        if (const json::Value *ar = doc.find("artifacts"))
            extras->artifacts = *ar;
        if (const json::Value *pl = doc.find("pipelines"))
            extras->pipelines = *pl;
        if (const json::Value *sec = doc.find("security"))
            extras->security = *sec;
    }

    return true;
}

bool OracleRouter::SaveConfigFile(const std::wstring &config_path, const std::string &rust_ahk_override,
                                  std::string &out_err) const
{
    if (config_path.empty())
    {
        out_err = "config path cannot be empty";
        return false;
    }
    std::wstring norm_path = NormalizeFull(config_path);

    json::Value oracles_obj = json::Value::Object();
    {
        std::shared_lock<std::shared_mutex> lock(mu_);
        std::set<std::string> names;
        std::map<std::string, const Oracle *> pinned_by_name;
        for (const auto &o : oracles_)
        {
            if (o.pinned)
            {
                names.insert(o.name);
                pinned_by_name[o.name] = &o;
            }
        }
        for (const auto &kv : hash_overrides_)
            names.insert(kv.first);

        for (const auto &name : names)
        {
            json::Value entry = json::Value::Object();
            auto pit = pinned_by_name.find(name);
            if (pit != pinned_by_name.end())
                entry.Set("path", json::Value::String(enc::WideToUtf8(pit->second->path)));
            auto hit = hash_overrides_.find(name);
            if (hit != hash_overrides_.end())
            {
                entry.Set("sha256", json::Value::String(hit->second.sha256));
                if (!hit->second.version.empty())
                    entry.Set("version", json::Value::String(hit->second.version));
                if (!hit->second.upstream_url.empty())
                    entry.Set("upstreamUrl", json::Value::String(hit->second.upstream_url));
            }
            oracles_obj.Set(name, std::move(entry));
        }
    }

    json::Value root = json::Value::Object();
    {
        // Preserve unrelated sections (e.g. `upstreams`, `rag`, `artifacts`, `pipelines`) already present in the file.
        std::string existing;
        json::Value doc;
        if (ReadFileStrMax(norm_path, existing) && json::Parse(existing, doc) && doc.IsObject())
            root = std::move(doc);
    }
    root.Set("oracles", std::move(oracles_obj));
    if (!rust_ahk_override.empty())
        root.Set("rustAhk", json::Value::String(rust_ahk_override));

    return WriteFileStr(norm_path, json::DumpPretty(root, 2), out_err);
}

void OracleRouter::RediscoverDefaultsLocked()
{
    if (!hub_dir_.empty())
        DiscoverDefaultsLocked(hub_dir_);
}

void OracleRouter::RediscoverDefaults()
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    RediscoverDefaultsLocked();
}

void OracleRouter::DiscoverDefaults(const std::wstring &hub_dir)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    DiscoverDefaultsLocked(hub_dir);
}

void OracleRouter::DiscoverDefaultsLocked(const std::wstring &hub_dir)
{
    hub_dir_ = hub_dir;

    // Resolve paths worktree-aware. In a git worktree the hub root is
    // ahk-mcp/.worktrees/<name>, so the sibling project root (ahk-project) and the
    // gitignored oracles/ directory (owned by the main checkout) must be found by
    // walking up. In a normal checkout both resolve to the previous hub_dir\..
    // arithmetic, leaving main-repo behaviour unchanged.
    std::wstring repo_root = NormalizeFull(hub_dir + L"\\..");

    // proj = ahk-project: nearest ancestor that contains the ahk-mcp checkout.
    std::wstring proj = repo_root + L"\\..";
    {
        std::wstring cur = repo_root;
        for (int i = 0; i < 8; ++i)
        {
            if (DirExistsW(cur + L"\\ahk-mcp"))
            {
                proj = cur;
                break;
            }
            std::wstring parent = ParentDir(cur);
            if (parent == cur)
                break;
            cur = parent;
        }
    }

    // oracles_dir = AHK_MCP_ORACLES_DIR, else nearest ancestor owning oracles/.
    std::wstring oracles_dir = EnvW(L"AHK_MCP_ORACLES_DIR");
    if (oracles_dir.empty())
    {
        oracles_dir = repo_root + L"\\oracles";
        std::wstring cur = repo_root;
        for (int i = 0; i < 8; ++i)
        {
            if (DirExistsW(cur + L"\\oracles"))
            {
                oracles_dir = cur + L"\\oracles";
                break;
            }
            std::wstring parent = ParentDir(cur);
            if (parent == cur)
                break;
            cur = parent;
        }
    }

    RegisterCandidateLocked("v2", Dialect::V2, oracles_dir + L"\\v2\\AutoHotkey64.exe");
    RegisterCandidateLocked("v2-x86", Dialect::V2, oracles_dir + L"\\v2\\AutoHotkey32.exe");
    RegisterCandidateLocked("v2.1", Dialect::V21, oracles_dir + L"\\v2.1\\AutoHotkey64.exe");
    RegisterCandidateLocked("v2.1-x86", Dialect::V21, oracles_dir + L"\\v2.1\\AutoHotkey32.exe");
    RegisterCandidateLocked("v1", Dialect::V1, oracles_dir + L"\\v1\\AutoHotkeyU64.exe");
    RegisterCandidateLocked("v1-x86", Dialect::V1, oracles_dir + L"\\v1\\AutoHotkeyU32.exe");
    RegisterCandidateLocked("h-v2", Dialect::HV2, oracles_dir + L"\\h-v2\\x64w\\AutoHotkey.exe");
    RegisterCandidateLocked("h-v2-x86", Dialect::HV2, oracles_dir + L"\\h-v2\\Win32w\\AutoHotkey.exe");
    RegisterCandidateLocked("h-v1", Dialect::HV1, oracles_dir + L"\\h-v1\\x64w\\AutoHotkey.exe");
    RegisterCandidateLocked("h-v1-x86", Dialect::HV1, oracles_dir + L"\\h-v1\\Win32w\\AutoHotkey.exe");

    // Inspect Program Files\AutoHotkey\v2 and per-user %LOCALAPPDATA%\Programs\AutoHotkey\v2
    std::vector<std::wstring> install_roots = {L"C:\\Program Files\\AutoHotkey"};
    std::wstring local_app = EnvW(L"LOCALAPPDATA");
    if (!local_app.empty())
        install_roots.push_back(local_app + L"\\Programs\\AutoHotkey");

    for (const auto &root : install_roots)
    {
        std::wstring v2_64 = root + L"\\v2\\AutoHotkey64.exe";
        if (FileExistsW(v2_64))
        {
            std::string ver = pe::FileVersionOf(v2_64);
            if (ver.rfind("2.0.", 0) == 0)
                RegisterCandidateLocked("v2", Dialect::V2, v2_64);
            else if (ver.rfind("2.1", 0) == 0)
                RegisterCandidateLocked("v2.1", Dialect::V21, v2_64);
        }
        std::wstring v2_32 = root + L"\\v2\\AutoHotkey32.exe";
        if (FileExistsW(v2_32))
        {
            std::string ver = pe::FileVersionOf(v2_32);
            if (ver.rfind("2.0.", 0) == 0)
                RegisterCandidateLocked("v2-x86", Dialect::V2, v2_32);
            else if (ver.rfind("2.1", 0) == 0)
                RegisterCandidateLocked("v2.1-x86", Dialect::V21, v2_32);
        }
        // Dynamically scan any v1.* subdirectory under install_roots (no pinned patch version).
        WIN32_FIND_DATAW fd_v1{};
        std::wstring pat_v1 = root + L"\\v1.*";
        HANDLE h_v1 = FindFirstFileW(pat_v1.c_str(), &fd_v1);
        if (h_v1 != INVALID_HANDLE_VALUE)
        {
            std::vector<std::wstring> v1_dirs;
            do
            {
                if (!(fd_v1.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    continue;
                if (wcscmp(fd_v1.cFileName, L".") == 0 || wcscmp(fd_v1.cFileName, L"..") == 0)
                    continue;
                v1_dirs.push_back(root + L"\\" + fd_v1.cFileName);
            } while (FindNextFileW(h_v1, &fd_v1));
            FindClose(h_v1);
            std::sort(v1_dirs.rbegin(), v1_dirs.rend());
            for (const auto &v1d : v1_dirs)
            {
                RegisterCandidateLocked("v1", Dialect::V1, v1d + L"\\AutoHotkeyU64.exe");
                RegisterCandidateLocked("v1-x86", Dialect::V1, v1d + L"\\AutoHotkeyU32.exe");
            }
        }
    }

    // Dynamically scan sibling proj\refs\* directories (and optional extracted\ subdir)
    // so new AutoHotkey releases never require hardcoded version paths in router.cpp.
    auto scan_ref_dir = [&](const std::wstring &dir) {
        static const wchar_t *kExes[] = {
            L"AutoHotkey64.exe", L"AutoHotkey32.exe",
            L"AutoHotkeyU64.exe", L"AutoHotkeyU32.exe",
        };
        for (const wchar_t *exe : kExes)
        {
            std::wstring cand = dir + L"\\" + exe;
            if (!FileExistsW(cand))
                continue;
            pe::Info info;
            if (!pe::InspectFile(cand, info))
                continue;
            Dialect d = InferDialectFromVersion(info.file_version, false);
            if (d == Dialect::V1)
                RegisterCandidateLocked(info.bits == 32 ? "v1-x86" : "v1", Dialect::V1, cand);
            else if (d == Dialect::V2)
                RegisterCandidateLocked(info.bits == 32 ? "v2-x86" : "v2", Dialect::V2, cand);
            else if (d == Dialect::V21)
                RegisterCandidateLocked(info.bits == 32 ? "v2.1-x86" : "v2.1", Dialect::V21, cand);
        }
    };
    {
        std::wstring refs_root = proj + L"\\refs";
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((refs_root + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            std::vector<std::wstring> subdirs;
            do
            {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    continue;
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                    continue;
                subdirs.push_back(refs_root + L"\\" + fd.cFileName);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            // Visit newest names first; RegisterCandidateLocked still prefers isLatest SHA matches.
            std::sort(subdirs.rbegin(), subdirs.rend());
            for (const auto &sd : subdirs)
            {
                scan_ref_dir(sd);
                if (DirExistsW(sd + L"\\extracted"))
                    scan_ref_dir(sd + L"\\extracted");
            }
        }
    }

    RegisterCandidateLocked("v2", Dialect::V2, proj + L"\\ahk-v2-headless\\temp\\vanilla\\AutoHotkey64.exe");
    RegisterCandidateLocked("v2.1", Dialect::V21, proj + L"\\ahk-v2.1-headless\\temp\\vanilla\\AutoHotkey64.exe");
    RegisterCandidateLocked("v1", Dialect::V1, proj + L"\\ahk-v1-headless\\temp\\vanilla\\AutoHotkeyU64.exe");

    RegisterCandidateLocked("h-v2", Dialect::HV2, proj + L"\\ahkdll-v2-release\\x64w\\AutoHotkey.exe");
    RegisterCandidateLocked("h-v2", Dialect::HV2, proj + L"\\ahk_H-v2-headless\\temp\\vanilla\\AutoHotkey.exe");
    RegisterCandidateLocked("h-v2-x86", Dialect::HV2, proj + L"\\ahkdll-v2-release\\Win32w\\AutoHotkey.exe");

    RegisterCandidateLocked("h-v1", Dialect::HV1, proj + L"\\ahkdll-v1-release\\x64w\\AutoHotkey.exe");
    RegisterCandidateLocked("h-v1", Dialect::HV1, proj + L"\\ahk_H-v1-headless\\temp\\vanilla\\AutoHotkey.exe");
    RegisterCandidateLocked("h-v1-x86", Dialect::HV1, proj + L"\\ahkdll-v1-release\\Win32w\\AutoHotkey.exe");

    // Keysharp (C# AutoHotkey v2): sibling checkout's build output. AnyCPU apphost,
    // so the launcher architecture follows the SDK that built it (x64 here).
    RegisterCandidateLocked("keysharp", Dialect::Keysharp, proj + L"\\Keysharp\\bin\\Debug\\net10.0-windows\\Keysharp.exe");
    RegisterCandidateLocked("keysharp", Dialect::Keysharp, proj + L"\\Keysharp\\bin\\Release\\net10.0-windows\\Keysharp.exe");

    // AutoIt v3 interpreter family (loaded via the same architecture-matched agent).
    std::vector<std::wstring> autoit_roots = {
        L"C:\\Program Files (x86)\\AutoIt3",
        L"C:\\Program Files\\AutoIt3"};
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\AutoIt v3\\AutoIt", 0, KEY_READ, &hk) == ERROR_SUCCESS)
    {
        wchar_t buf[MAX_PATH * 2];
        DWORD cb = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExW(hk, L"InstallDir", nullptr, &type, (BYTE *)buf, &cb) == ERROR_SUCCESS && type == REG_SZ)
            autoit_roots.insert(autoit_roots.begin(), std::wstring(buf));
        RegCloseKey(hk);
    }
    for (const auto &root : autoit_roots)
    {
        RegisterCandidateLocked("autoit", Dialect::AutoIt, root + L"\\AutoIt3_x64.exe");
        RegisterCandidateLocked("autoit-x86", Dialect::AutoIt, root + L"\\AutoIt3.exe");
        // AutoItX: the DLL automation library (hosted by the launcher, not a script exe).
        RegisterCandidateLocked("autoitx", Dialect::AutoItX, root + L"\\AutoItX\\AutoItX3_x64.dll");
        RegisterCandidateLocked("autoitx-x86", Dialect::AutoItX, root + L"\\AutoItX\\AutoItX3.dll");
    }
}

bool OracleRouter::Resolve(const std::string &name_or_path, Oracle &out, std::string &err) const
{
    std::string canon = CanonicalOracleName(name_or_path);
    bool locked = false;
    {
        std::shared_lock<std::shared_mutex> lock(mu_);
        locked = lock_config_;
        for (const auto &o : oracles_)
        {
            if (o.name == canon || o.name == name_or_path)
            {
                out = o;
                return true;
            }
        }
    }

    if (name_or_path.find('\\') != std::string::npos ||
        name_or_path.find('/') != std::string::npos ||
        name_or_path.find(".exe") != std::string::npos ||
        name_or_path.find(".EXE") != std::string::npos)
    {
        if (locked)
        {
            err = "ad-hoc oracle executable paths are disabled under lock_config";
            return false;
        }
        std::wstring path = NormalizeFull(enc::Utf8ToWide(name_or_path));
        if (!FileExistsW(path))
        {
            err = "oracle binary not found: " + name_or_path;
            return false;
        }
        pe::Info info;
        if (!pe::InspectFile(path, info))
        {
            err = "oracle is not a valid x64/x86 PE binary: " + name_or_path;
            return false;
        }
        out = Oracle{};
        out.name = name_or_path;
        out.path = path;
        out.pe = info;
        std::string lpath = enc::ToLowerAscii(name_or_path);
        bool h_hint = (lpath.find("ahkdll") != std::string::npos || lpath.find("ahk_h") != std::string::npos);
        out.dialect = InferDialectFromVersion(info.file_version, h_hint);
        out.available = true;
        std::shared_lock<std::shared_mutex> lock(mu_);
        ApplyProfileMatchLocked(out);
        return true;
    }

    err = "unknown oracle '" + name_or_path + "'";
    return false;
}

std::vector<Oracle> OracleRouter::PrimaryAutoOrder() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    static const char *kOrder[] = {"v2", "v2.1", "v1", "h-v2", "h-v1"};
    std::vector<Oracle> res;
    for (const char *name : kOrder)
    {
        for (const auto &o : oracles_)
        {
            if (o.name == name)
            {
                res.push_back(o);
                break;
            }
        }
    }
    return res;
}

RequiresSpec OracleRouter::ParseRequires(const std::string &source)
{
    RequiresSpec spec;
    size_t pos = 0;
    if (source.size() >= 3 &&
        (unsigned char)source[0] == 0xEF &&
        (unsigned char)source[1] == 0xBB &&
        (unsigned char)source[2] == 0xBF)
    {
        pos = 3;
    }
    bool in_block_comment = false;
    while (pos < source.size())
    {
        size_t nl = source.find('\n', pos);
        size_t end = (nl == std::string::npos) ? source.size() : nl;
        std::string line = source.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        size_t s = 0;
        while (s < line.size() && (line[s] == ' ' || line[s] == '\t'))
            ++s;
        std::string trimmed = line.substr(s);
        if (in_block_comment)
        {
            if (trimmed.find("*/") != std::string::npos)
                in_block_comment = false;
            if (nl == std::string::npos) break;
            pos = nl + 1;
            continue;
        }
        if (trimmed.rfind("/*", 0) == 0)
        {
            if (trimmed.find("*/", 2) == std::string::npos)
                in_block_comment = true;
            if (nl == std::string::npos) break;
            pos = nl + 1;
            continue;
        }
        if (!trimmed.empty() && trimmed[0] == ';')
        {
            if (nl == std::string::npos) break;
            pos = nl + 1;
            continue;
        }
        // Strip trailing inline ; comment preceded by whitespace
        for (size_t k = 1; k < trimmed.size(); ++k)
        {
            if (trimmed[k] == ';' && (trimmed[k - 1] == ' ' || trimmed[k - 1] == '\t'))
            {
                trimmed = TrimAscii(trimmed.substr(0, k));
                break;
            }
        }
        std::string low = enc::ToLowerAscii(trimmed);
        if (low.rfind("#requires", 0) == 0 &&
            (low.size() == 9 || low[9] == ' ' || low[9] == '\t'))
        {
            spec.found = true;
            spec.raw_line = trimmed;
            if (low.find("v1") != std::string::npos || low.find("autohotkey 1") != std::string::npos)
                spec.is_v1 = true;
            else if (low.find("v2.1") != std::string::npos || low.find("2.1-") != std::string::npos)
                spec.is_v21_alpha = true;
            else if (low.find("v2") != std::string::npos || low.find("autohotkey 2") != std::string::npos)
                spec.is_v2 = true;
            return spec;
        }
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
    return spec;
}

} // namespace hub
