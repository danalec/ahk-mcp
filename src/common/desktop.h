// Non-interactive desktop isolation, Win32 Job Object containment,
// explicit handle-list process spawning, and interactive-leak watchdog.

#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace isolation {

class ScopedDesktop {
public:
    ScopedDesktop() = default;
    ~ScopedDesktop();

    ScopedDesktop(const ScopedDesktop &) = delete;
    ScopedDesktop &operator=(const ScopedDesktop &) = delete;

    bool Create(const wchar_t *prefix = L"ahk-mcp");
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

    bool Create();
    bool Assign(HANDLE process);
    void TerminateAll(UINT exit_code = 1);
    void Close();

    HANDLE handle() const { return job_; }

private:
    HANDLE job_ = nullptr;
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

// Returns the number of visible top-level windows on the "Default" interactive
// desktop belonging to `pid`. Used by self-checks and tests to enforce 0 leaks.
int CountVisibleWindowsOnInteractiveDesktop(DWORD pid);

} // namespace isolation
