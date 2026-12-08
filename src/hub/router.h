// Multi-oracle registry and auto-dialect router for ahk-mcp-hub.exe.

#pragma once

#include "../common/pe_info.h"
#include <string>
#include <vector>

namespace hub {

enum class Dialect {
    Unknown,
    V1,
    V2,
    V21,
    HV1,
    HV2
};

struct Oracle {
    std::string name;       // e.g. "v1", "v2", "v2.1", "h-v1", "h-v2"
    std::wstring path;      // full path to unmodified AutoHotkey*.exe
    Dialect dialect = Dialect::Unknown;
    pe::Info pe;
    bool available = false;
    std::string profile_name;
    std::string profile_version;
    bool checksum_matched = false;
    bool is_latest_checksum = false;
    bool pinned = false;

    bool IsV1() const { return dialect == Dialect::V1 || dialect == Dialect::HV1; }
    bool IsH() const { return dialect == Dialect::HV1 || dialect == Dialect::HV2; }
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
    void DiscoverDefaults(const std::wstring &hub_dir);
    void AddOverride(const std::string &name, const std::wstring &path);

    bool Resolve(const std::string &name_or_path, Oracle &out, std::string &err) const;
    std::vector<Oracle> All() const { return oracles_; }
    std::vector<Oracle> PrimaryAutoOrder() const;

    const ProfileEntry *FindProfileBySha256(const std::string &sha256) const;
    const ProfileEntry *FindLatestProfileForOracle(const std::string &oracle_name) const;
    const std::vector<ProfileEntry> &Profiles() const { return profiles_; }

    static RequiresSpec ParseRequires(const std::string &source);
    static Dialect InferDialectFromVersion(const std::string &ver, bool is_h_hint = false);

private:
    void RegisterCandidate(const std::string &name, Dialect d, const std::wstring &path, bool pinned = false);
    void ApplyProfileMatch(Oracle &o) const;
    std::vector<ProfileEntry> profiles_;
    std::vector<Oracle> oracles_;
};

} // namespace hub
