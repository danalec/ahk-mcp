// Multi-oracle registry and auto-dialect router for ahk-mcp-hub.exe.

#include "router.h"
#include "../common/encoding.h"

#include <windows.h>
#include <algorithm>

namespace hub {

namespace {

bool FileExistsW(const std::wstring &p)
{
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring NormalizeFull(const std::wstring &p)
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(p.c_str(), (DWORD)_countof(buf), buf, nullptr);
    return n ? std::wstring(buf, (size_t)n) : p;
}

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

} // namespace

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

void OracleRouter::RegisterCandidate(const std::string &name, Dialect d, const std::wstring &raw_path)
{
    if (raw_path.empty())
        return;
    std::wstring path = NormalizeFull(raw_path);
    if (!FileExistsW(path))
        return;
    for (const auto &existing : oracles_)
    {
        if (existing.name == name)
            return;
    }
    pe::Info info;
    if (!pe::InspectFile(path, info))
        return;
    Oracle o;
    o.name = name;
    o.path = path;
    o.dialect = (d == Dialect::Unknown) ? InferDialectFromVersion(info.file_version) : d;
    o.pe = info;
    o.available = true;
    oracles_.push_back(std::move(o));
}

void OracleRouter::AddOverride(const std::string &name, const std::wstring &raw_path)
{
    std::wstring path = NormalizeFull(raw_path);
    pe::Info info;
    if (!pe::InspectFile(path, info))
        return;
    Dialect d = Dialect::Unknown;
    std::string lname = enc::ToLowerAscii(name);
    if (lname == "v1" || lname == "v1-x86") d = Dialect::V1;
    else if (lname == "v2" || lname == "v2-x86") d = Dialect::V2;
    else if (lname == "v2.1" || lname == "v2.1-x86") d = Dialect::V21;
    else if (lname == "h-v1" || lname == "h-v1-x86") d = Dialect::HV1;
    else if (lname == "h-v2" || lname == "h-v2-x86") d = Dialect::HV2;
    else d = InferDialectFromVersion(info.file_version);

    for (auto &existing : oracles_)
    {
        if (existing.name == name)
        {
            existing.path = path;
            existing.dialect = d;
            existing.pe = info;
            existing.available = true;
            return;
        }
    }
    Oracle o;
    o.name = name;
    o.path = path;
    o.dialect = d;
    o.pe = info;
    o.available = true;
    oracles_.push_back(std::move(o));
}

void OracleRouter::DiscoverDefaults(const std::wstring &hub_dir)
{
    // Environment overrides take priority
    struct EnvMap {
        const wchar_t *env;
        const char *name;
        Dialect dialect;
    } env_maps[] = {
        {L"AHK_MCP_ORACLE_V1", "v1", Dialect::V1},
        {L"AHK_MCP_ORACLE_V2", "v2", Dialect::V2},
        {L"AHK_MCP_ORACLE_V21", "v2.1", Dialect::V21},
        {L"AHK_MCP_ORACLE_HV1", "h-v1", Dialect::HV1},
        {L"AHK_MCP_ORACLE_HV2", "h-v2", Dialect::HV2},
    };
    for (const auto &em : env_maps)
    {
        std::wstring v = EnvW(em.env);
        if (!v.empty() && FileExistsW(v))
            RegisterCandidate(em.name, em.dialect, v);
    }

    // Sibling trees relative to ahk-mcp-injector\bin\ (..) -> ahk-project
    std::wstring proj = hub_dir + L"\\..\\..";

    // Inspect Program Files\AutoHotkey\v2\AutoHotkey64.exe (could be 2.0.x or 2.1-alpha)
    std::wstring pf_v2_64 = L"C:\\Program Files\\AutoHotkey\\v2\\AutoHotkey64.exe";
    if (FileExistsW(pf_v2_64))
    {
        std::string ver = pe::FileVersionOf(pf_v2_64);
        if (ver.rfind("2.0.", 0) == 0)
            RegisterCandidate("v2", Dialect::V2, pf_v2_64);
    }

    RegisterCandidate("v2", Dialect::V2, proj + L"\\refs\\AutoHotkey-2.0.33\\AutoHotkey64.exe");
    RegisterCandidate("v2", Dialect::V2, proj + L"\\ahk-v2-headless\\temp\\vanilla\\AutoHotkey64.exe");

    RegisterCandidate("v2.1", Dialect::V21, proj + L"\\refs\\ahk-v2.1-alpha.39\\extracted\\AutoHotkey64.exe");
    RegisterCandidate("v2.1", Dialect::V21, proj + L"\\ahk-v2.1-headless\\temp\\vanilla\\AutoHotkey64.exe");
    RegisterCandidate("v2.1", Dialect::V21, pf_v2_64);

    RegisterCandidate("v1", Dialect::V1, proj + L"\\refs\\ahk-v1.1.37.02\\AutoHotkeyU64.exe");
    RegisterCandidate("v1", Dialect::V1, proj + L"\\ahk-v1-headless\\temp\\vanilla\\AutoHotkeyU64.exe");
    RegisterCandidate("v1", Dialect::V1, L"C:\\Program Files\\AutoHotkey\\v1.1.37.02\\AutoHotkeyU64.exe");

    RegisterCandidate("h-v2", Dialect::HV2, proj + L"\\ahkdll-v2-release\\x64w\\AutoHotkey.exe");
    RegisterCandidate("h-v2", Dialect::HV2, proj + L"\\ahk_H-v2-headless\\temp\\vanilla\\AutoHotkey.exe");

    RegisterCandidate("h-v1", Dialect::HV1, proj + L"\\ahkdll-v1-release\\x64w\\AutoHotkey.exe");
    RegisterCandidate("h-v1", Dialect::HV1, proj + L"\\ahk_H-v1-headless\\temp\\vanilla\\AutoHotkey.exe");

    // 32-bit siblings
    RegisterCandidate("v2.1-x86", Dialect::V21, proj + L"\\refs\\ahk-v2.1-alpha.39\\extracted\\AutoHotkey32.exe");
    RegisterCandidate("v2.1-x86", Dialect::V21, L"C:\\Program Files\\AutoHotkey\\v2\\AutoHotkey32.exe");
    RegisterCandidate("v1-x86", Dialect::V1, proj + L"\\refs\\ahk-v1.1.37.02\\AutoHotkeyU32.exe");
    RegisterCandidate("h-v2-x86", Dialect::HV2, proj + L"\\ahkdll-v2-release\\Win32w\\AutoHotkey.exe");
    RegisterCandidate("h-v1-x86", Dialect::HV1, proj + L"\\ahkdll-v1-release\\Win32w\\AutoHotkey.exe");
}

bool OracleRouter::Resolve(const std::string &name_or_path, Oracle &out, std::string &err) const
{
    for (const auto &o : oracles_)
    {
        if (o.name == name_or_path)
        {
            out = o;
            return true;
        }
    }

    if (name_or_path.find('\\') != std::string::npos ||
        name_or_path.find('/') != std::string::npos ||
        name_or_path.find(".exe") != std::string::npos ||
        name_or_path.find(".EXE") != std::string::npos)
    {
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
        return true;
    }

    err = "unknown oracle '" + name_or_path + "'";
    return false;
}

std::vector<Oracle> OracleRouter::PrimaryAutoOrder() const
{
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
        std::string low = enc::ToLowerAscii(trimmed);
        if (low.rfind("#requires", 0) == 0)
        {
            spec.found = true;
            spec.raw_line = trimmed;
            if (low.find("v1") != std::string::npos)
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
