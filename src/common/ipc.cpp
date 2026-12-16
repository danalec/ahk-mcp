// Full-duplex overlapped framed named-pipe IPC helpers.

#include "ipc.h"

namespace ipc {

namespace {

struct ThreadIoEvent {
    HANDLE ev = nullptr;
    ~ThreadIoEvent() {
        if (ev)
            CloseHandle(ev);
    }
};

HANDLE GetThreadIoEvent(bool &out_temporary)
{
    thread_local ThreadIoEvent tls_ev;
    out_temporary = false;
    if (!tls_ev.ev)
        tls_ev.ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (tls_ev.ev)
        return tls_ev.ev;
    out_temporary = true;
    return CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

bool WriteExact(HANDLE h, const void *data, size_t len, DWORD timeout_ms, HANDLE cancel_event)
{
    const BYTE *p = (const BYTE *)data;
    size_t left = len;
    bool temp_ev = false;
    HANDLE ev = GetThreadIoEvent(temp_ev);
    if (!ev)
        return false;

    bool ok = true;
    while (left > 0)
    {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD chunk = left > 0x100000u ? 0x100000u : (DWORD)left;
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, &ov))
        {
            if (GetLastError() != ERROR_IO_PENDING)
            {
                ok = false;
                break;
            }
            HANDLE waits[2] = {ev, cancel_event};
            DWORD wait_cnt = cancel_event ? 2u : 1u;
            DWORD w = WaitForMultipleObjects(wait_cnt, waits, FALSE, timeout_ms);
            if (w != WAIT_OBJECT_0)
            {
                CancelIoEx(h, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(h, &ov, &dummy, TRUE);
                ok = false;
                break;
            }
            if (!GetOverlappedResult(h, &ov, &written, TRUE) || written == 0)
            {
                ok = false;
                break;
            }
        }
        if (written == 0)
        {
            ok = false;
            break;
        }
        p += written;
        left -= written;
    }
    if (temp_ev)
        CloseHandle(ev);
    return ok;
}

bool ReadExact(HANDLE h, void *data, size_t len, HANDLE cancel_event)
{
    BYTE *p = (BYTE *)data;
    size_t left = len;
    bool temp_ev = false;
    HANDLE ev = GetThreadIoEvent(temp_ev);
    if (!ev)
        return false;

    bool ok = true;
    while (left > 0)
    {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD chunk = left > 0x100000u ? 0x100000u : (DWORD)left;
        DWORD got = 0;
        if (!ReadFile(h, p, chunk, &got, &ov))
        {
            if (GetLastError() != ERROR_IO_PENDING)
            {
                ok = false;
                break;
            }
            if (cancel_event)
            {
                HANDLE waits[2] = {ev, cancel_event};
                DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w != WAIT_OBJECT_0)
                {
                    CancelIoEx(h, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(h, &ov, &dummy, TRUE);
                    ok = false;
                    break;
                }
            }
            if (!GetOverlappedResult(h, &ov, &got, TRUE) || got == 0)
            {
                ok = false;
                break;
            }
        }
        if (got == 0)
        {
            ok = false;
            break;
        }
        p += got;
        left -= got;
    }
    if (temp_ev)
        CloseHandle(ev);
    return ok;
}

} // namespace

bool WritePipeFrame(HANDLE pipe, const std::string &payload, DWORD timeout_ms, HANDLE cancel_event)
{
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE)
        return false;
    if (payload.size() > kMaxFrameBytes)
        return false;
    uint32_t len = (uint32_t)payload.size();
    if (!WriteExact(pipe, &len, sizeof(len), timeout_ms, cancel_event))
        return false;
    if (len > 0 && !WriteExact(pipe, payload.data(), len, timeout_ms, cancel_event))
        return false;
    return true;
}

bool ReadPipeFrame(HANDLE pipe, std::string &out, HANDLE cancel_event)
{
    out.clear();
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE)
        return false;
    uint32_t len = 0;
    if (!ReadExact(pipe, &len, sizeof(len), cancel_event))
        return false;
    if (len > kMaxFrameBytes)
        return false;
    out.resize(len);
    if (len > 0 && !ReadExact(pipe, &out[0], len, cancel_event))
    {
        out.clear();
        return false;
    }
    return true;
}

HANDLE CreateNamedPipeServer(const std::wstring &pipe_name)
{
    return CreateNamedPipeW(
        pipe_name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1,
        256 * 1024,
        256 * 1024,
        5000,
        nullptr);
}

bool AcceptPipeClient(HANDLE pipe_server, DWORD timeout_ms)
{
    if (pipe_server == nullptr || pipe_server == INVALID_HANDLE_VALUE)
        return false;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev)
        return false;
    OVERLAPPED ov{};
    ov.hEvent = ev;
    BOOL connected = ConnectNamedPipe(pipe_server, &ov);
    bool ok = false;
    if (connected)
    {
        ok = true;
    }
    else
    {
        DWORD err = GetLastError();
        if (err == ERROR_PIPE_CONNECTED)
        {
            ok = true;
        }
        else if (err == ERROR_IO_PENDING)
        {
            DWORD w = WaitForSingleObject(ev, timeout_ms);
            if (w == WAIT_OBJECT_0)
            {
                DWORD dummy = 0;
                ok = GetOverlappedResult(pipe_server, &ov, &dummy, FALSE) != FALSE;
            }
            else
            {
                CancelIoEx(pipe_server, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(pipe_server, &ov, &dummy, TRUE);
            }
        }
    }
    CloseHandle(ev);
    return ok;
}

HANDLE ConnectNamedPipeClient(const std::wstring &pipe_name, DWORD timeout_ms)
{
    ULONGLONG start = GetTickCount64();
    for (;;)
    {
        HANDLE h = CreateFileW(
            pipe_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (h != INVALID_HANDLE_VALUE)
            return h;
        DWORD err = GetLastError();
        if (err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND)
            return INVALID_HANDLE_VALUE;
        if (GetTickCount64() - start >= timeout_ms)
            return INVALID_HANDLE_VALUE;
        if (err == ERROR_PIPE_BUSY)
            WaitNamedPipeW(pipe_name.c_str(), 100);
        else
            Sleep(5);
    }
}

} // namespace ipc
