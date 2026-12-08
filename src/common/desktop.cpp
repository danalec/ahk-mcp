// Non-interactive desktop isolation, Win32 Job Object containment,
// explicit handle-list process spawning, and interactive-leak watchdog.

#include "desktop.h"

#include <cstdio>

namespace isolation {

namespace {
volatile LONG g_desk_seq = 0;
}

ScopedDesktop::~ScopedDesktop()
{
    Close();
}

bool ScopedDesktop::Create(const wchar_t *prefix)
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
        HDESK h = CreateDesktopW(buf, nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (h)
        {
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

bool ScopedJob::Create()
{
    Close();
    HANDLE h = CreateJobObjectW(nullptr, nullptr);
    if (!h)
        return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof(info)))
    {
        CloseHandle(h);
        return false;
    }
    job_ = h;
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

void ScopedJob::Close()
{
    if (job_)
    {
        CloseHandle(job_);
        job_ = nullptr;
    }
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

    DWORD flags = creation_flags | (attrs_ready ? EXTENDED_STARTUPINFO_PRESENT : 0);
    BOOL inherit_flag = inherit.empty() ? FALSE : TRUE;
    const wchar_t *cwd_ptr = cwd.empty() ? nullptr : cwd.c_str();

    BOOL ok = CreateProcessW(
        exe.empty() ? nullptr : exe.c_str(),
        mutable_cmd.data(),
        nullptr,
        nullptr,
        inherit_flag,
        flags,
        nullptr,
        cwd_ptr,
        &si.StartupInfo,
        &pi);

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
