// ahk-mcp-launch-{x64|x86}.exe
//
// Clean-room launcher and live-attacher for unmodified AutoHotkey binaries.
// Compiled separately for x64 and x86 so pointer-width and LoadLibraryW
// addresses always match the target process architecture.
//
// Usage:
//   ahk-mcp-launch-{x64|x86}.exe --spec <spec.json>

#include "../common/desktop.h"
#include "../common/encoding.h"
#include "../common/ipc.h"
#include "../common/json.h"
#include "../common/pe_info.h"

#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::wstring SelfExe()
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return std::wstring(buf, (size_t)n);
}

bool ReadFileBytes(const std::wstring &path, std::string &out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > 16 * 1024 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)size.QuadPart);
    DWORD read = 0;
    bool ok = out.empty() || ReadFile(h, &out[0], (DWORD)out.size(), &read, nullptr);
    CloseHandle(h);
    if (ok)
        out.resize((size_t)read);
    return ok;
}

void WriteResult(const json::Value &v)
{
    std::string line = json::Dump(v) + "\n";
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(h, line.data(), (DWORD)line.size(), &written, nullptr);
        FlushFileBuffers(h);
    }
}

void WriteError(const std::string &msg, DWORD win32_err = 0)
{
    json::Value v = json::Value::Object();
    v.Set("ok", json::Value::Bool(false));
    v.Set("error", json::Value::String(msg));
    if (win32_err != 0)
        v.Set("win32Error", json::Value::Int((int64_t)win32_err));
    WriteResult(v);
}

HMODULE RemoteModule(DWORD pid, const std::wstring &path)
{
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 10; ++attempt)
    {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
        if (snap != INVALID_HANDLE_VALUE)
            break;
        if (GetLastError() != ERROR_BAD_LENGTH)
            return nullptr;
        Sleep(5);
    }
    if (snap == INVALID_HANDLE_VALUE)
        return nullptr;
    std::wstring name = path;
    size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        name = name.substr(slash + 1);

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    HMODULE found = nullptr;
    if (Module32FirstW(snap, &entry))
    {
        do
        {
            if (_wcsicmp(entry.szModule, name.c_str()) == 0 ||
                _wcsicmp(entry.szExePath, path.c_str()) == 0)
            {
                found = (HMODULE)entry.modBaseAddr;
                break;
            }
        } while (Module32NextW(snap, &entry));
    }
    CloseHandle(snap);
    return found;
}

void CopyWStr(wchar_t *dst, size_t dst_count, const std::wstring &src)
{
    if (!dst || dst_count == 0)
        return;
    size_t n = src.size();
    if (n >= dst_count)
        n = dst_count - 1;
    if (n > 0)
        wmemcpy(dst, src.data(), n);
    dst[n] = L'\0';
}

bool LoadAndStart(HANDLE process, DWORD pid, const std::wstring &payload_path,
                    const ipc::AgentConfig &cfg, std::string &err_msg,
                    DWORD *out_win32_err = nullptr)
{
    if (out_win32_err)
        *out_win32_err = 0;
    auto capture_err = [&]() {
        if (out_win32_err && *out_win32_err == 0)
            *out_win32_err = GetLastError();
    };

    HMODULE local = LoadLibraryW(payload_path.c_str());
    if (!local)
    {
        capture_err();
        err_msg = "failed to load payload DLL locally";
        return false;
    }
    FARPROC local_start = GetProcAddress(local, "Start");
    if (!local_start)
    {
        capture_err();
        FreeLibrary(local);
        err_msg = "payload DLL missing Start export";
        return false;
    }

    size_t path_bytes = (payload_path.size() + 1) * sizeof(wchar_t);
    void *remote_path = VirtualAllocEx(process, nullptr, path_bytes,
                                       MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_path)
    {
        capture_err();
        FreeLibrary(local);
        err_msg = "VirtualAllocEx for payload path failed";
        return false;
    }

    bool ok = false;
    bool safe_free_path = true;
    if (WriteProcessMemory(process, remote_path, payload_path.c_str(), path_bytes, nullptr))
    {
        HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        FARPROC load_lib = GetProcAddress(kernel, "LoadLibraryW");
        HANDLE loader = CreateRemoteThread(process, nullptr, 0,
                                           (LPTHREAD_START_ROUTINE)load_lib,
                                           remote_path, 0, nullptr);
        if (loader)
        {
            DWORD lw = WaitForSingleObject(loader, 20000);
            DWORD load_exit = 0;
            if (lw == WAIT_OBJECT_0)
                GetExitCodeThread(loader, &load_exit);
            else
            {
                capture_err();
                safe_free_path = false; // Do not free remote_path while LoadLibraryW thread is still running
            }
            CloseHandle(loader);

            if (lw != WAIT_OBJECT_0)
            {
                err_msg = "LoadLibraryW remote thread timed out";
            }
            else
            {
                HMODULE remote_mod = RemoteModule(pid, payload_path);
                if (remote_mod)
                {
                    void *remote_cfg = VirtualAllocEx(process, nullptr, sizeof(cfg),
                                                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                    bool safe_free_cfg = true;
                    if (remote_cfg && WriteProcessMemory(process, remote_cfg, &cfg, sizeof(cfg), nullptr))
                    {
                        BYTE *remote_start = (BYTE *)remote_mod + ((BYTE *)local_start - (BYTE *)local);
                        HANDLE starter = CreateRemoteThread(process, nullptr, 0,
                                                            (LPTHREAD_START_ROUTINE)(void *)remote_start,
                                                            remote_cfg, 0, nullptr);
                        if (starter)
                        {
                            DWORD sw = WaitForSingleObject(starter, 20000);
                            if (sw == WAIT_OBJECT_0)
                            {
                                DWORD start_exit = 0;
                                GetExitCodeThread(starter, &start_exit);
                                if (start_exit == 1)
                                    ok = true;
                                else
                                    err_msg = "payload Start() returned " + std::to_string((unsigned long)start_exit);
                            }
                            else
                            {
                                capture_err();
                                safe_free_cfg = false; // Do not free remote_cfg while Start() thread is still reading it
                                err_msg = "payload Start() timed out";
                            }
                            CloseHandle(starter);
                        }
                        else
                        {
                            capture_err();
                            err_msg = "CreateRemoteThread(Start) failed";
                        }
                    }
                    else
                    {
                        capture_err();
                        err_msg = "VirtualAllocEx/WriteProcessMemory for AgentConfig failed";
                    }
                    if (remote_cfg && safe_free_cfg)
                        VirtualFreeEx(process, remote_cfg, 0, MEM_RELEASE);
                }
                else
                {
                    capture_err();
                    err_msg = "payload DLL did not appear in target modules (LoadLibraryW returned " +
                              std::to_string((unsigned long)load_exit) + ")";
                }
            }
        }
        else
        {
            capture_err();
            err_msg = "CreateRemoteThread(LoadLibraryW) failed";
        }
    }
    else
    {
        capture_err();
        err_msg = "WriteProcessMemory for payload path failed";
    }

    if (safe_free_path)
        VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
    FreeLibrary(local);
    return ok;
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
    std::wstring spec_path;
    for (int i = 1; i < argc; ++i)
    {
        std::wstring a = argv[i];
        if (a == L"--spec" && i + 1 < argc)
            spec_path = argv[++i];
    }
    if (spec_path.empty())
    {
        WriteError("usage: ahk-mcp-launch --spec <spec.json>");
        return 2;
    }

    std::string spec_raw;
    if (!ReadFileBytes(spec_path, spec_raw))
    {
        WriteError("could not read spec file", GetLastError());
        return 2;
    }
    json::Value spec;
    if (!json::Parse(spec_raw, spec) || !spec.IsObject())
    {
        WriteError("invalid JSON in spec file");
        return 2;
    }

    std::wstring self = SelfExe();
    std::wstring dir = enc::DirOf(self);
#ifdef _WIN64
    const int kSelfBits = 64;
    std::wstring payload_path = dir + L"\\ahk-mcp-agent-x64.dll";
#else
    const int kSelfBits = 32;
    std::wstring payload_path = dir + L"\\ahk-mcp-agent-x86.dll";
#endif

    auto get_str = [&](const char *k) -> std::string {
        const json::Value *v = spec.find(k);
        return v ? v->AsString() : std::string();
    };
    auto get_int = [&](const char *k, int64_t def = 0) -> int64_t {
        const json::Value *v = spec.find(k);
        return v ? v->AsInt64(def) : def;
    };
    auto get_bool = [&](const char *k, bool def = false) -> bool {
        const json::Value *v = spec.find(k);
        return v ? v->AsBool(def) : def;
    };

    ipc::AgentConfig cfg{};
    cfg.magic = ipc::kAgentMagic;
    cfg.version = ipc::kAgentVersion;
    std::string mode = get_str("mode");
    cfg.attach_mode = (mode == "attach") ? 1u : 0u;
    cfg.suppress_all_dialogs = get_bool("suppressAllDialogs", true) ? 1u : 0u;
    cfg.validate_only = get_bool("validateOnly", false) ? 1u : 0u;
    cfg.trace_enabled = get_bool("traceEnabled", false) ? 1u : 0u;
    cfg.trace_capacity = (uint32_t)get_int("traceCapacity", 0);
    cfg.debug_port = (uint32_t)get_int("debugPort", 0);
    cfg.install_hooks = get_bool("installHooks", true) ? 1u : 0u;
    cfg.fast_trace_bypass = get_bool("fastTraceBypass", false) ? 1u : 0u;
    cfg.win32_categories_mask = (uint32_t)get_int("win32CategoriesMask", 0);
    cfg.render_gui = get_bool("renderGui", false) ? 1u : 0u;
    cfg.block_hooks = get_bool("blockHooks", false) ? 1u : 0u;

    CopyWStr(cfg.pipe_name, _countof(cfg.pipe_name), enc::Utf8ToWide(get_str("pipeName")));
    CopyWStr(cfg.profiles_dir, _countof(cfg.profiles_dir), enc::Utf8ToWide(get_str("profilesDir")));
    CopyWStr(cfg.script_path, _countof(cfg.script_path), enc::Utf8ToWide(get_str("scriptPath")));

    if (mode == "attach")
    {
        DWORD pid = (DWORD)get_int("pid", 0);
        if (!pid)
        {
            WriteError("attach mode requires nonzero pid");
            return 2;
        }
        HANDLE proc = OpenProcess(
            PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE,
            FALSE, pid);
        if (!proc)
        {
            WriteError("OpenProcess failed", GetLastError());
            return 3;
        }
        int target_bits = pe::ProcessBitness(proc);
        if (target_bits != 0 && target_bits != kSelfBits)
        {
            CloseHandle(proc);
            WriteError("architecture mismatch between launcher and target process");
            return 3;
        }
        std::string err;
        DWORD we = 0;
        if (!LoadAndStart(proc, pid, payload_path, cfg, err, &we))
        {
            CloseHandle(proc);
            WriteError(err, we);
            return 4;
        }
        CloseHandle(proc);
        json::Value ok = json::Value::Object();
        ok.Set("ok", json::Value::Bool(true));
        ok.Set("pid", json::Value::Int((int64_t)pid));
        WriteResult(ok);
        return 0;
    }

    // AutoItX host mode: this launcher process loads the AutoItX DLL, calls
    // AU3_Init, then starts the agent in-process (automation bridge). Unlike launch
    // mode the launcher stays alive as the session host; it writes the result,
    // closes its stdout so the hub's launcher read returns, then pumps messages.
    if (mode == "autoitx")
    {
        std::wstring dll = enc::Utf8ToWide(get_str("target"));
        HMODULE ax = LoadLibraryW(dll.c_str());
        if (!ax)
        {
            WriteError("could not load AutoItX DLL", GetLastError());
            return 3;
        }
        auto init_fn = (void(WINAPI *)())GetProcAddress(ax, "AU3_Init");
        if (!init_fn)
        {
            WriteError("AutoItX DLL missing AU3_Init");
            return 3;
        }
        // AU3_Init is called by the agent on its IPC thread (per-thread engine
        // state); the launcher only loads the DLL and hosts the agent.
        cfg.autoitx_host = 1;
        cfg.install_hooks = 1;

        std::string err;
        DWORD we = 0;
        if (!LoadAndStart(GetCurrentProcess(), GetCurrentProcessId(), payload_path, cfg, err, &we))
        {
            WriteError(err, we);
            return 4;
        }

        json::Value ok = json::Value::Object();
        ok.Set("ok", json::Value::Bool(true));
        ok.Set("pid", json::Value::Int((int64_t)GetCurrentProcessId()));
        WriteResult(ok);
        // Close stdout/stderr so the hub's blocking launcher read sees EOF; the
        // agent talks over the named pipe, not these handles.
        HANDLE ho = GetStdHandle(STD_OUTPUT_HANDLE);
        if (ho && ho != INVALID_HANDLE_VALUE) CloseHandle(ho);
        HANDLE he = GetStdHandle(STD_ERROR_HANDLE);
        if (he && he != INVALID_HANDLE_VALUE) CloseHandle(he);

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return 0;
    }

    // Launch mode
    std::wstring target = enc::Utf8ToWide(get_str("target"));
    std::wstring cmd_line = enc::Utf8ToWide(get_str("cmdLine"));
    std::wstring cwd = enc::Utf8ToWide(get_str("cwd"));
    std::wstring desktop = enc::Utf8ToWide(get_str("desktop"));

    pe::Info info;
    if (!pe::InspectFile(target, info) || info.bits != kSelfBits)
    {
        WriteError("target PE missing or architecture mismatch");
        return 3;
    }

    HANDLE h_in = (HANDLE)(uintptr_t)get_int("stdInHandle", 0);
    HANDLE h_out = (HANDLE)(uintptr_t)get_int("stdOutHandle", 0);
    HANDLE h_err = (HANDLE)(uintptr_t)get_int("stdErrHandle", 0);

    if (const json::Value *env_obj = spec.find("env"))
    {
        if (env_obj->IsObject())
        {
            for (const auto &kv : env_obj->members)
            {
                if (kv.second.IsString())
                {
                    std::wstring k = enc::Utf8ToWide(kv.first);
                    std::wstring v = enc::Utf8ToWide(kv.second.AsString());
                    SetEnvironmentVariableW(k.c_str(), v.c_str());
                }
            }
        }
    }

    PROCESS_INFORMATION pi{};
    if (!isolation::SpawnProcessWithHandles(
            target, cmd_line, cwd, desktop,
            CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
            h_in, h_out, h_err, {}, pi))
    {
        WriteError("CreateProcessW failed for target", GetLastError());
        return 4;
    }

    std::string err;
    DWORD we = 0;
    if (!LoadAndStart(pi.hProcess, pi.dwProcessId, payload_path, cfg, err, &we))
    {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        WriteError(err, we);
        return 5;
    }

    if (!get_bool("leaveSuspended", false))
        ResumeThread(pi.hThread);

    DWORD pid = pi.dwProcessId;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    json::Value ok = json::Value::Object();
    ok.Set("ok", json::Value::Bool(true));
    ok.Set("pid", json::Value::Int((int64_t)pid));
    WriteResult(ok);
    return 0;
}
