// Multi-oracle registry and auto-dialect router for ahk-mcp.exe.

#pragma once

#include "../common/desktop.h"
#include "../common/pe_info.h"
#include "../common/json.h"
#include <map>
#include <shared_mutex>
#include <string>
#include <vector>

namespace hub {

enum class Dialect {
    Unknown,
    V1,
    V2,
    V21,
    HV1,
    HV2,
    Keysharp,
    AutoIt,
    AutoItX
};

struct Oracle {
    std::string name;       // e.g. "v1", "v2", "v2.1", "h-v1", "h-v2"
    std::wstring path;      // full path to unmodified AutoHotkey*.exe
    Dialect dialect = Dialect::Unknown;
    pe::Info pe;
    bool available = false;
    std::string profile_name;
    std::string profile_version;
    std::vector<std::string> quirks;
    bool checksum_matched = false;
    bool is_latest_checksum = false;
    bool hash_overridden = false;
    bool pinned = false;

    bool IsV1() const { return dialect == Dialect::V1 || dialect == Dialect::HV1; }
    bool IsH() const { return dialect == Dialect::HV1 || dialect == Dialect::HV2; }
    bool IsKeysharp() const { return dialect == Dialect::Keysharp; }
    bool IsAutoIt() const { return dialect == Dialect::AutoIt; }
    bool IsAutoItX() const { return dialect == Dialect::AutoItX; }
    bool IsAutoItFamily() const { return IsAutoIt() || IsAutoItX(); }
    bool HasQuirk(const std::string &q) const {
        for (const auto &item : quirks)
            if (item == q) return true;
        return false;
    }
};

struct HashOverride {
    std::string sha256;       // normalized lowercase 64-hex
    std::string version;      // optional user version label
    std::string upstream_url; // optional URL/note
};

struct SecurityPolicy {
    isolation::JobPolicy job;
    bool lock_config = false;
    bool sanitize_env = true;
    bool low_integrity = false;
    bool isolate_rust_desktop = true;
    std::string rust_ahk_sha256;
    size_t max_frame_bytes = 16ULL * 1024 * 1024;
};

struct ConfigExtras {
    std::string rust_ahk;
    std::string rust_ahk_tcp;
    std::string rust_ahk_token;
    std::string tool_profile; // "full" | "compact"
    json::Value upstreams; // `upstreams` (or `mcpServers` alias) object: {name: spec}
    json::Value rag;
    json::Value artifacts;
    json::Value pipelines;
    json::Value security;  // optional `security` policy object
};

struct ProfileEntry {
    std::string name;
    std::string oracle;
    Dialect dialect = Dialect::Unknown;
    std::string version;
    std::string sha256;
    int bits = 0;
    bool is_latest = false;
    std::string upstream_url;
    std::vector<std::string> quirks;
};

struct RequiresSpec {
    bool found = false;
    bool is_v1 = false;
    bool is_v2 = false;
    bool is_v21_alpha = false;
    std::string raw_line;
};

class OracleRouter {
public:
    void LoadProfiles(const std::wstring &profiles_dir);
    void ReloadProfiles();
    void LoadEnvOverrides();
    void DiscoverDefaults(const std::wstring &hub_dir);
    void RediscoverDefaults();

    bool LoadConfigFile(const std::wstring &config_path, ConfigExtras *extras,
                        std::string &out_err, bool strict = false);
    bool SaveConfigFile(const std::wstring &config_path, const std::string &rust_ahk_override,
                        std::string &out_err) const;

    void AddOverride(const std::string &name, const std::wstring &path);
    bool SetOraclePath(const std::string &name, const std::wstring &raw_path, std::string &out_err);
    bool ClearOraclePath(const std::string &name);
    void ClearAllOraclePaths();

    bool SetHashOverride(const std::string &name, const std::string &sha256,
                         const std::string &version, const std::string &upstream_url,
                         std::string &out_err);
    bool ClearHashOverride(const std::string &name);
    void ClearAllHashOverrides();

    void ReevaluateAll();
    std::string ExpectedLatestSha256(const std::string &oracle_name, bool *out_overridden = nullptr) const;
    std::map<std::string, HashOverride> HashOverrides() const;
    std::wstring ProfilesDir() const;
    std::wstring HubDir() const;
    std::wstring ConfigPath() const;
    void SetConfigPath(const std::wstring &p);
    std::vector<std::string> ConfigWarnings() const;
    void AddWarning(const std::string &w);

    bool Resolve(const std::string &name_or_path, Oracle &out, std::string &err) const;
    void SetLockConfig(bool locked) { std::unique_lock<std::shared_mutex> lock(mu_); lock_config_ = locked; }
    bool LockConfig() const { std::shared_lock<std::shared_mutex> lock(mu_); return lock_config_; }
    std::vector<Oracle> All() const;
    std::vector<Oracle> PrimaryAutoOrder() const;

    bool FindProfileBySha256(const std::string &sha256, ProfileEntry &out) const;
    bool FindLatestProfileForOracle(const std::string &oracle_name, ProfileEntry &out) const;
    std::vector<ProfileEntry> Profiles() const;

    static bool NormalizeSha256(const std::string &raw, std::string &out_lower);
    static std::string CanonicalOracleName(const std::string &name);
    static RequiresSpec ParseRequires(const std::string &source);
    static Dialect InferDialectFromVersion(const std::string &ver, bool is_h_hint = false);

private:
    void LoadProfilesLocked(const std::wstring &profiles_dir);
    void DiscoverDefaultsLocked(const std::wstring &hub_dir);
    void RediscoverDefaultsLocked();
    void ReevaluateAllLocked();
    bool SetOraclePathLocked(const std::string &name, const std::wstring &raw_path, std::string &out_err);
    bool SetHashOverrideLocked(const std::string &name, const std::string &sha256,
                               const std::string &version, const std::string &upstream_url,
                               std::string &out_err);
    void RegisterCandidateLocked(const std::string &name, Dialect d, const std::wstring &path, bool pinned = false);
    void ApplyProfileMatchLocked(Oracle &o) const;
    const ProfileEntry *FindProfileBySha256Locked(const std::string &sha256) const;
    const ProfileEntry *FindLatestProfileForOracleLocked(const std::string &oracle_name) const;
    std::string ExpectedLatestSha256Locked(const std::string &oracle_name, bool *out_overridden = nullptr) const;

    mutable std::shared_mutex mu_;
    std::wstring profiles_dir_;
    std::wstring hub_dir_;
    std::wstring config_path_;
    std::vector<ProfileEntry> profiles_;
    std::vector<Oracle> oracles_;
    std::map<std::string, HashOverride> hash_overrides_;
    std::vector<std::string> config_warnings_;
    bool lock_config_ = false;
};

} // namespace hub
