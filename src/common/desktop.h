// Non-interactive desktop isolation, Win32 Job Object containment,
// elastic RAM limits, env secret sanitization, Low-Integrity token spawning,
// explicit handle-list process spawning, and interactive-leak watchdog.

#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace isolation {

struct JobPolicy {
    std::string memory_spec = "auto"; // "auto" | "<N>%" | "<N>[K|M|G]" | "unlimited"
    uint32_t active_process_limit = 32; // 0 = unlimited
    bool ui_restrictions = true;
    uint64_t min_floor_bytes = 2ULL * 1024 * 1024 * 1024; // 2 GiB
    uint64_t headroom_bytes = 4ULL * 1024 * 1024 * 1024;  // 4 GiB OS headroom
    double auto_avail_ratio = 0.70;
    double auto_total_max_ratio = 0.80;
};

// Validates and canonicalizes a memory limit string ("auto", "70%", "8G", "512M", "unlimited").
bool ParseMemoryLimitSpec(const std::string &spec, std::string &out_canonical, std::string &out_err);

// Resolves `policy.memory_spec` against current host GlobalMemoryStatusEx (0 = unlimited).
uint64_t ResolveElasticMemoryLimitBytes(const JobPolicy &policy,
                                        uint64_t *out_avail_phys = nullptr,
                                        uint64_t *out_total_phys = nullptr);

// Returns true if an environment variable name looks like an API token/secret/credential.
bool IsSensitiveEnvName(const std::wstring &name);

// Builds a double-NUL-terminated UNICODE environment block from current process env,
// optionally stripping sensitive secrets and applying `overrides`.
std::wstring BuildSanitizedEnvBlock(
    bool strip_secrets,
    const std::vector<std::pair<std::wstring, std::wstring>> &overrides = {});

// Duplicates the current primary token lowered to Low Mandatory Integrity (S-1-16-4096).
bool CreateLowIntegrityToken(HANDLE &out_token);

class ScopedDesktop {
public:
    ScopedDesktop() = default;
    ~ScopedDesktop();

    ScopedDesktop(const ScopedDesktop &) = delete;
    ScopedDesktop &operator=(const ScopedDesktop &) = delete;

    bool Create(const wchar_t *prefix = L"ahk-mcp", bool allow_low_integrity = false);
    void Close();

    HDESK handle() const { return desk_; }
    const std::wstring &name() const { return name_; }

private:
    HDESK desk_ = nullptr;
    std::wstring name_;
};

class ScopedJob {
public:
    ScopedJob() = default;
    ~ScopedJob();

    ScopedJob(const ScopedJob &) = delete;
    ScopedJob &operator=(const ScopedJob &) = delete;

    bool Create(const JobPolicy &policy = JobPolicy{});
    bool Assign(HANDLE process);
    void TerminateAll(UINT exit_code = 1);
    void Close();

    bool QueryPeakMemory(uint64_t &out_peak_bytes) const;

    HANDLE handle() const { return job_; }
    uint64_t applied_memory_limit() const { return applied_memory_limit_; }
    uint32_t applied_process_limit() const { return applied_process_limit_; }
    bool ui_restricted() const { return ui_restricted_; }

private:
    HANDLE job_ = nullptr;
    uint64_t applied_memory_limit_ = 0;
    uint32_t applied_process_limit_ = 0;
    bool ui_restricted_ = false;
};

// Spawns a process with ONLY `inherit_handles` inherited via
// PROC_THREAD_ATTRIBUTE_HANDLE_LIST, preventing stdio pipe leaks.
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
    PROCESS_INFORMATION &pi);

// Extended spawn supporting an explicit sanitized UNICODE environment block and
// optional Low-Integrity primary token (CreateProcessAsUserW).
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
    PROCESS_INFORMATION &pi);

// Returns the number of visible top-level windows on the "Default" interactive
// desktop belonging to `pid`. Used by self-checks and tests to enforce 0 leaks.
int CountVisibleWindowsOnInteractiveDesktop(DWORD pid);

} // namespace isolation
