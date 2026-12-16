// Non-interactive desktop isolation, Win32 Job Object containment,
// elastic RAM limits, env secret sanitization, Low-Integrity token spawning,
// explicit handle-list process spawning, and interactive-leak watchdog.

#include "desktop.h"

#include <aclapi.h>
#include <sddl.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace isolation {

namespace {

volatile LONG g_desk_seq = 0;

std::string TrimLowerAscii(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    std::string out = s.substr(a, b - a);
    for (char &c : out)
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
    return out;
}

std::wstring ToUpperWide(std::wstring s)
{
    for (wchar_t &c : s)
        if (c >= L'a' && c <= L'z')
            c = (wchar_t)(c - L'a' + L'A');
    return s;
}

bool StartsWithW(const std::wstring &s, const wchar_t *pfx)
{
    size_t n = wcslen(pfx);
    return s.size() >= n && wcsncmp(s.c_str(), pfx, n) == 0;
}

bool EndsWithW(const std::wstring &s, const wchar_t *sfx)
{
    size_t n = wcslen(sfx);
    return s.size() >= n && wcsncmp(s.c_str() + s.size() - n, sfx, n) == 0;
}

bool ParsePositiveU64(const std::string &s, uint64_t &out)
{
    if (s.empty())
        return false;
    for (char c : s)
        if (c < '0' || c > '9')
            return false;
    errno = 0;
    char *endp = nullptr;
    unsigned long long v = strtoull(s.c_str(), &endp, 10);
    if (errno == ERANGE || endp == s.c_str() || *endp != '\0')
        return false;
    out = (uint64_t)v;
    return true;
}

} // namespace

bool ParseMemoryLimitSpec(const std::string &spec, std::string &out_canonical, std::string &out_err)
{
    std::string low = TrimLowerAscii(spec);
    if (low.empty() || low == "auto")
    {
        out_canonical = "auto";
        return true;
    }
    if (low == "unlimited" || low == "none" || low == "off" || low == "0")
    {
        out_canonical = "unlimited";
        return true;
    }
    if (low.back() == '%')
    {
        uint64_t pct = 0;
        if (!ParsePositiveU64(low.substr(0, low.size() - 1), pct) || pct < 1 || pct > 95)
        {
            out_err = "invalid percentage memory limit '" + spec + "' (expected 1%..95%)";
            return false;
        }
        out_canonical = std::to_string(pct) + "%";
        return true;
    }

    uint64_t mult = 1;
    std::string num_str = low;
    if (low.size() >= 2 && low.compare(low.size() - 2, 2, "gb") == 0)
    {
        mult = 1024ULL * 1024ULL * 1024ULL;
        num_str = low.substr(0, low.size() - 2);
    }
    else if (low.size() >= 2 && low.compare(low.size() - 2, 2, "mb") == 0)
    {
        mult = 1024ULL * 1024ULL;
        num_str = low.substr(0, low.size() - 2);
    }
    else if (low.size() >= 2 && low.compare(low.size() - 2, 2, "kb") == 0)
    {
        mult = 1024ULL;
        num_str = low.substr(0, low.size() - 2);
    }
    else if (low.back() == 'g')
    {
        mult = 1024ULL * 1024ULL * 1024ULL;
        num_str = low.substr(0, low.size() - 1);
    }
    else if (low.back() == 'm')
    {
        mult = 1024ULL * 1024ULL;
        num_str = low.substr(0, low.size() - 1);
    }
    else if (low.back() == 'k')
    {
        mult = 1024ULL;
        num_str = low.substr(0, low.size() - 1);
    }
    else if (low.back() == 'b')
    {
        mult = 1;
        num_str = low.substr(0, low.size() - 1);
    }

    uint64_t val = 0;
    if (!ParsePositiveU64(num_str, val) || val == 0)
    {
        out_err = "invalid memory limit '" + spec + "' (expected auto, unlimited, <1..95>%, or <N>[K|M|G])";
        return false;
    }
    if (val > (std::numeric_limits<uint64_t>::max)() / mult)
    {
        out_err = "memory limit overflows uint64: '" + spec + "'";
        return false;
    }
    out_canonical = low;
    return true;
}

uint64_t ResolveElasticMemoryLimitBytes(const JobPolicy &policy,
                                        uint64_t *out_avail_phys,
                                        uint64_t *out_total_phys)
{
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    uint64_t total_phys = 8ULL * 1024 * 1024 * 1024;
    uint64_t avail_phys = 4ULL * 1024 * 1024 * 1024;
    if (GlobalMemoryStatusEx(&ms))
    {
        total_phys = (uint64_t)ms.ullTotalPhys;
        avail_phys = (uint64_t)ms.ullAvailPhys;
    }
    if (out_avail_phys)
        *out_avail_phys = avail_phys;
    if (out_total_phys)
        *out_total_phys = total_phys;

    std::string low = TrimLowerAscii(policy.memory_spec);
    if (low == "unlimited" || low == "none" || low == "off" || low == "0")
        return 0;

    const uint64_t kMinSafe = 64ULL * 1024 * 1024;

    if (low.empty() || low == "auto")
    {
        double ratio = (policy.auto_avail_ratio > 0.05 && policy.auto_avail_ratio <= 0.95)
                           ? policy.auto_avail_ratio
                           : 0.70;
        double max_ratio = (policy.auto_total_max_ratio > 0.10 && policy.auto_total_max_ratio <= 0.95)
                               ? policy.auto_total_max_ratio
                               : 0.80;
        uint64_t avail_cap = (uint64_t)((double)avail_phys * ratio);
        if (total_phys >= 8ULL * 1024 * 1024 * 1024 && avail_phys > policy.headroom_bytes)
        {
            uint64_t after_headroom = avail_phys - policy.headroom_bytes;
            avail_cap = (std::min)(avail_cap, after_headroom);
        }
        uint64_t floor_b = (std::min)(policy.min_floor_bytes, total_phys / 2);
        if (floor_b < kMinSafe)
            floor_b = (std::min)(kMinSafe, total_phys);
        uint64_t max_cap = (uint64_t)((double)total_phys * max_ratio);
        if (max_cap < floor_b)
            max_cap = floor_b;
        uint64_t resolved = std::clamp(avail_cap, floor_b, max_cap);
        return resolved;
    }

    if (low.back() == '%')
    {
        uint64_t pct = 0;
        if (ParsePositiveU64(low.substr(0, low.size() - 1), pct) && pct >= 1 && pct <= 95)
        {
            uint64_t bytes = (uint64_t)((double)total_phys * ((double)pct / 100.0));
            return (std::max)(bytes, kMinSafe);
        }
        return 0;
    }

    uint64_t mult = 1;
    std::string num_str = low;
    if (low.size() >= 2 && low.compare(low.size() - 2, 2, "gb") == 0)
    {
        mult = 1024ULL * 1024ULL * 1024ULL;
        num_str = low.substr(0, low.size() - 2);
    }
    else if (low.size() >= 2 && low.compare(low.size() - 2, 2, "mb") == 0)
    {
        mult = 1024ULL * 1024ULL;
        num_str = low.substr(0, low.size() - 2);
    }
    else if (low.size() >= 2 && low.compare(low.size() - 2, 2, "kb") == 0)
    {
        mult = 1024ULL;
        num_str = low.substr(0, low.size() - 2);
    }
    else if (low.back() == 'g')
    {
        mult = 1024ULL * 1024ULL * 1024ULL;
        num_str = low.substr(0, low.size() - 1);
    }
    else if (low.back() == 'm')
    {
        mult = 1024ULL * 1024ULL;
        num_str = low.substr(0, low.size() - 1);
    }
    else if (low.back() == 'k')
    {
        mult = 1024ULL;
        num_str = low.substr(0, low.size() - 1);
    }
    else if (low.back() == 'b')
    {
        mult = 1;
        num_str = low.substr(0, low.size() - 1);
    }

    uint64_t val = 0;
    if (ParsePositiveU64(num_str, val) && val > 0)
    {
        if (val > (std::numeric_limits<uint64_t>::max)() / mult)
            return (std::numeric_limits<uint64_t>::max)();
        return (std::max)(val * mult, kMinSafe);
    }
    return 0;
}

bool IsSensitiveEnvName(const std::wstring &name)
{
    std::wstring u = ToUpperWide(name);
    if (u.empty())
        return false;
    if (u == L"AHK_MCP_TOKEN" || u == L"AHK_MCP_RUST_TOKEN" ||
        u == L"GITHUB_TOKEN" || u == L"GH_TOKEN" ||
        u == L"NPM_TOKEN" || u == L"CARGO_REGISTRY_TOKEN" ||
        u == L"HF_TOKEN" || u == L"DATABASE_URL" ||
        u == L"TOKEN" || u == L"SECRET" || u == L"API_KEY" ||
        u == L"PASSWORD" || u == L"PASSWD" || u == L"CREDENTIAL" ||
        u == L"PGPASSWORD" || u == L"MYSQL_PWD" ||
        u == L"SECRET_KEY" || u == L"PRIVATE_KEY" || u == L"ACCESS_KEY")
        return true;

    static const wchar_t *kPrefixes[] = {
        L"AWS_", L"AZURE_", L"GCP_", L"GOOGLE_API", L"OPENAI_", L"ANTHROPIC_", L"GEMINI_", L"STRIPE_"
    };
    for (const wchar_t *p : kPrefixes)
        if (StartsWithW(u, p))
            return true;

    static const wchar_t *kSuffixes[] = {
        L"_TOKEN", L"_SECRET", L"_API_KEY", L"_ACCESS_KEY", L"_PRIVATE_KEY", L"_PASSWORD", L"_PASSWD", L"_KEY"
    };
    for (const wchar_t *s : kSuffixes)
        if (EndsWithW(u, s))
            return true;

    return false;
}

std::wstring BuildSanitizedEnvBlock(
    bool strip_secrets,
    const std::vector<std::pair<std::wstring, std::wstring>> &overrides)
{
    std::vector<std::pair<std::wstring, std::wstring>> vars;
    if (wchar_t *blk = GetEnvironmentStringsW())
    {
        for (const wchar_t *p = blk; *p; p += wcslen(p) + 1)
        {
            std::wstring entry(p);
            size_t eq = entry.find(L'=', 1); // preserve Windows "=C:" drive entries
            if (eq == std::wstring::npos)
                continue;
            std::wstring k = entry.substr(0, eq);
            if (strip_secrets && IsSensitiveEnvName(k))
                continue;
            vars.emplace_back(std::move(k), entry.substr(eq + 1));
        }
        FreeEnvironmentStringsW(blk);
    }

    for (const auto &kv : overrides)
    {
        bool replaced = false;
        for (auto &v : vars)
        {
            if (_wcsicmp(v.first.c_str(), kv.first.c_str()) == 0)
            {
                v.second = kv.second;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            vars.push_back(kv);
    }

    std::wstring block;
    for (const auto &v : vars)
    {
        block += v.first;
        block += L'=';
        block += v.second;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

bool CreateLowIntegrityToken(HANDLE &out_token)
{
    out_token = nullptr;
    HANDLE cur_tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY,
                          &cur_tok))
    {
        return false;
    }

    HANDLE low_tok = nullptr;
    BOOL dup_ok = DuplicateTokenEx(
        cur_tok,
        TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
        nullptr,
        SecurityImpersonation,
        TokenPrimary,
        &low_tok);
    CloseHandle(cur_tok);
    if (!dup_ok || !low_tok)
        return false;

    PSID low_sid = nullptr;
    if (!ConvertStringSidToSidW(L"S-1-16-4096", &low_sid) || !low_sid)
    {
        CloseHandle(low_tok);
        return false;
    }

    DWORD sid_len = GetLengthSid(low_sid);
    std::vector<BYTE> buf(sizeof(TOKEN_MANDATORY_LABEL) + sid_len, 0);
    auto *tml = (TOKEN_MANDATORY_LABEL *)buf.data();
    PSID sid_copy = (PSID)(buf.data() + sizeof(TOKEN_MANDATORY_LABEL));
    memcpy(sid_copy, low_sid, sid_len);
    LocalFree(low_sid);

    tml->Label.Attributes = SE_GROUP_INTEGRITY;
    tml->Label.Sid = sid_copy;

    BOOL set_ok = SetTokenInformation(low_tok, TokenIntegrityLevel, tml, (DWORD)buf.size());
    if (!set_ok)
    {
        CloseHandle(low_tok);
        return false;
    }
    out_token = low_tok;
    return true;
}

ScopedDesktop::~ScopedDesktop()
{
    Close();
}

bool ScopedDesktop::Create(const wchar_t *prefix, bool allow_low_integrity)
{
    Close();
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        LONG seq = InterlockedIncrement(&g_desk_seq);
        wchar_t buf[96];
        swprintf_s(buf, L"%s-%lu-%ld-%lu",
                   prefix ? prefix : L"ahk-mcp",
                   (unsigned long)GetCurrentProcessId(),
                   (long)seq,
                   (unsigned long)GetTickCount());
        // Refuse opening an existing desktop by checking OpenDesktopW first.
        HDESK existing = OpenDesktopW(buf, 0, FALSE, DESKTOP_READOBJECTS);
        if (existing)
        {
            CloseDesktop(existing);
            continue;
        }
        DWORD access = GENERIC_ALL | (allow_low_integrity ? WRITE_OWNER : 0);
        HDESK h = CreateDesktopW(buf, nullptr, nullptr, 0, access, nullptr);
        if (h)
        {
            if (allow_low_integrity)
            {
                bool sacl_ok = false;
                PSECURITY_DESCRIPTOR sd = nullptr;
                if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                        L"S:(ML;;;;;LW)", SDDL_REVISION_1, &sd, nullptr) && sd)
                {
                    BOOL sacl_present = FALSE;
                    BOOL sacl_defaulted = FALSE;
                    PACL sacl = nullptr;
                    if (GetSecurityDescriptorSacl(sd, &sacl_present, &sacl, &sacl_defaulted) && sacl_present)
                    {
                        if (SetSecurityInfo(h, SE_WINDOW_OBJECT, LABEL_SECURITY_INFORMATION,
                                            nullptr, nullptr, nullptr, sacl) == ERROR_SUCCESS)
                            sacl_ok = true;
                    }
                    LocalFree(sd);
                }
                if (!sacl_ok)
                {
                    CloseDesktop(h);
                    continue;
                }
            }
            desk_ = h;
            name_ = buf;
            return true;
        }
    }
    return false;
}

void ScopedDesktop::Close()
{
    if (desk_)
    {
        CloseDesktop(desk_);
        desk_ = nullptr;
    }
    name_.clear();
}

ScopedJob::~ScopedJob()
{
    Close();
}

bool ScopedJob::Create(const JobPolicy &policy)
{
    Close();
    HANDLE h = CreateJobObjectW(nullptr, nullptr);
    if (!h)
        return false;

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;

    if (policy.active_process_limit > 0)
    {
        info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        info.BasicLimitInformation.ActiveProcessLimit = policy.active_process_limit;
    }

    uint64_t mem_limit = ResolveElasticMemoryLimitBytes(policy);
    if (mem_limit > 0)
    {
        uint64_t clamped = (std::min)(mem_limit, (uint64_t)(std::numeric_limits<SIZE_T>::max)());
        info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_JOB_MEMORY;
        info.JobMemoryLimit = (SIZE_T)clamped;
        mem_limit = clamped;
    }

    if (!SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof(info)))
    {
        CloseHandle(h);
        return false;
    }

    bool ui_ok = false;
    if (policy.ui_restrictions)
    {
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
        ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP |
                                 JOB_OBJECT_UILIMIT_READCLIPBOARD |
                                 JOB_OBJECT_UILIMIT_WRITECLIPBOARD |
                                 JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
                                 JOB_OBJECT_UILIMIT_EXITWINDOWS |
                                 JOB_OBJECT_UILIMIT_GLOBALATOMS |
                                 JOB_OBJECT_UILIMIT_DISPLAYSETTINGS;
        if (SetInformationJobObject(h, JobObjectBasicUIRestrictions, &ui, sizeof(ui)))
            ui_ok = true;
    }

    job_ = h;
    applied_memory_limit_ = mem_limit;
    applied_process_limit_ = policy.active_process_limit;
    ui_restricted_ = ui_ok;
    return true;
}

bool ScopedJob::Assign(HANDLE process)
{
    if (!job_ || !process)
        return false;
    return AssignProcessToJobObject(job_, process) != FALSE;
}

void ScopedJob::TerminateAll(UINT exit_code)
{
    if (job_)
        TerminateJobObject(job_, exit_code);
}

bool ScopedJob::QueryPeakMemory(uint64_t &out_peak_bytes) const
{
    out_peak_bytes = 0;
    if (!job_)
        return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    DWORD ret = 0;
    if (!QueryInformationJobObject(job_, JobObjectExtendedLimitInformation, &info, sizeof(info), &ret))
        return false;
    out_peak_bytes = (uint64_t)info.PeakJobMemoryUsed;
    return true;
}

void ScopedJob::Close()
{
    if (job_)
    {
        CloseHandle(job_);
        job_ = nullptr;
    }
    applied_memory_limit_ = 0;
    applied_process_limit_ = 0;
    ui_restricted_ = false;
}

bool SpawnProcessWithHandles(
    const std::wstring &exe,
    const std::wstring &cmd_line,
    const std::wstring &cwd,
    const std::wstring &desktop_name,
    DWORD creation_flags,
    HANDLE std_in,
    HANDLE std_out,
    HANDLE std_err,
    const std::vector<HANDLE> &extra_inherit,
    PROCESS_INFORMATION &pi)
{
    return SpawnProcessWithHandles(
        exe, cmd_line, cwd, desktop_name, creation_flags,
        std_in, std_out, std_err, extra_inherit,
        nullptr, false, pi);
}

bool SpawnProcessWithHandles(
    const std::wstring &exe,
    const std::wstring &cmd_line,
    const std::wstring &cwd,
    const std::wstring &desktop_name,
    DWORD creation_flags,
    HANDLE std_in,
    HANDLE std_out,
    HANDLE std_err,
    const std::vector<HANDLE> &extra_inherit,
    const std::wstring *env_block,
    bool low_integrity,
    PROCESS_INFORMATION &pi)
{
    ZeroMemory(&pi, sizeof(pi));

    std::vector<HANDLE> inherit;
    auto push_unique = [&](HANDLE h) {
        if (!h || h == INVALID_HANDLE_VALUE)
            return;
        for (HANDLE existing : inherit)
            if (existing == h)
                return;
        inherit.push_back(h);
    };
    push_unique(std_in);
    push_unique(std_out);
    push_unique(std_err);
    for (HANDLE h : extra_inherit)
        push_unique(h);

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<BYTE> attr_buf(attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
    bool attrs_init = false;
    bool attrs_ready = false;

    if (!inherit.empty() && attr_size > 0)
    {
        attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attr_buf.data();
        attrs_init = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) != FALSE;
        if (attrs_init)
        {
            attrs_ready = UpdateProcThreadAttribute(
                attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherit.data(), inherit.size() * sizeof(HANDLE), nullptr, nullptr) != FALSE;
        }
    }

    if (!inherit.empty() && !attrs_ready)
    {
        if (attrs_init)
            DeleteProcThreadAttributeList(attrs);
        return false;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    if (!desktop_name.empty())
        si.StartupInfo.lpDesktop = const_cast<wchar_t *>(desktop_name.c_str());
    si.StartupInfo.hStdInput = std_in;
    si.StartupInfo.hStdOutput = std_out;
    si.StartupInfo.hStdError = std_err;
    si.lpAttributeList = attrs_ready ? attrs : nullptr;

    std::vector<wchar_t> mutable_cmd(cmd_line.begin(), cmd_line.end());
    mutable_cmd.push_back(L'\0');

    bool has_env = env_block && !env_block->empty();
    DWORD flags = creation_flags |
                  (attrs_ready ? EXTENDED_STARTUPINFO_PRESENT : 0) |
                  (has_env ? CREATE_UNICODE_ENVIRONMENT : 0);
    BOOL inherit_flag = inherit.empty() ? FALSE : TRUE;
    const wchar_t *cwd_ptr = cwd.empty() ? nullptr : cwd.c_str();
    LPVOID env_ptr = has_env ? (LPVOID)env_block->data() : nullptr;

    BOOL ok = FALSE;
    if (low_integrity)
    {
        HANDLE low_tok = nullptr;
        if (CreateLowIntegrityToken(low_tok))
        {
            ok = CreateProcessAsUserW(
                low_tok,
                exe.empty() ? nullptr : exe.c_str(),
                mutable_cmd.data(),
                nullptr,
                nullptr,
                inherit_flag,
                flags,
                env_ptr,
                cwd_ptr,
                &si.StartupInfo,
                &pi);
            CloseHandle(low_tok);
        }
    }
    else
    {
        ok = CreateProcessW(
            exe.empty() ? nullptr : exe.c_str(),
            mutable_cmd.data(),
            nullptr,
            nullptr,
            inherit_flag,
            flags,
            env_ptr,
            cwd_ptr,
            &si.StartupInfo,
            &pi);
    }

    if (attrs_init)
        DeleteProcThreadAttributeList(attrs);
    return ok != FALSE;
}

namespace {

struct LeakScan {
    DWORD pid = 0;
    int count = 0;
};

BOOL CALLBACK EnumInteractiveProc(HWND hwnd, LPARAM lp)
{
    LeakScan *scan = (LeakScan *)lp;
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid == scan->pid && IsWindowVisible(hwnd))
        ++scan->count;
    return TRUE;
}

} // namespace

int CountVisibleWindowsOnInteractiveDesktop(DWORD pid)
{
    HDESK def = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_ENUMERATE | DESKTOP_READOBJECTS);
    if (!def)
        return 0;
    LeakScan scan{pid, 0};
    EnumDesktopWindows(def, EnumInteractiveProc, (LPARAM)&scan);
    CloseDesktop(def);
    return scan.count;
}

} // namespace isolation
