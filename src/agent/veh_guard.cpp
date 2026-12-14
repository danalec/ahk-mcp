// In-process Vectored Exception Handler (VEH) crash telemetry & DR0-DR3 hardware watchpoints.

#include "veh_guard.h"
#include "inspector.h"
#include "tracer.h"
#include "../common/encoding.h"

#include <tlhelp32.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace veh_guard {

namespace {

discovery::TargetLayout g_layout;
PVOID g_veh_handle = nullptr;
CrashCallback g_crash_cb = nullptr;
void *g_crash_ctx = nullptr;
volatile LONG g_in_fatal = 0;
thread_local bool t_in_watchpoint_read = false;

struct CrashSnapshot {
    DWORD code = 0;
    DWORD pid = 0;
    DWORD tid = 0;
    uintptr_t ex_va = 0;
    bool has_av = false;
    ULONG_PTR access_op = 0;
    ULONG_PTR access_addr = 0;
    CONTEXT ctx{};
    void *bt[24]{};
    USHORT nframes = 0;
    uint32_t fi = 0;
    uint32_t ln = 0;
    uint16_t dp = 0;
};

CrashSnapshot g_crash_snap{};
HANDLE g_crash_trigger_ev = nullptr;
HANDLE g_crash_done_ev = nullptr;
HANDLE g_wp_trigger_ev = nullptr;
HANDLE g_crash_thread = nullptr;
std::atomic<bool> g_crash_stop{false};

struct WatchNotifItem {
    int slot = 0;
    bool pause = false;
    uint32_t line = 0;
    uint64_t old_val = 0;
    uint64_t new_val = 0;
    char var[96]{};
    char message[256]{};
};

std::mutex g_wp_notif_mu;
WatchNotifItem g_wp_notif_ring[16];
size_t g_wp_notif_count = 0;

struct WatchSlot {
    bool active = false;
    bool pause_on_hit = false;
    DWORD thread_id = 0;
    uintptr_t address = 0;
    int size = 4;
    std::string mode = "write";
    std::string var_name;
    uint64_t last_val = 0;
};

std::mutex g_wp_mu;
WatchSlot g_slots[4];

bool ReadWatchValue(uintptr_t addr, int sz, uint64_t &out_val)
{
    out_val = 0;
    size_t n = (size_t)sz;
    if (n != 1 && n != 2 && n != 4 && n != 8)
        n = sizeof(void *);
    return tracer::SafeReadBytes((const void *)addr, &out_val, n);
}

bool IsFatalFaultCode(DWORD code)
{
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        return true;
    default:
        return false;
    }
}

const char *FaultName(DWORD code)
{
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
    case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
    case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "EXCEPTION_DATATYPE_MISALIGNMENT";
    default: return "FATAL_EXCEPTION";
    }
}

std::string FormatHex64(uint64_t v)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%llX", (unsigned long long)v);
    return buf;
}

std::string FormatHex32(DWORD v)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%08lX", (unsigned long)v);
    return buf;
}

json::Value DescribeModuleAddress(uintptr_t va)
{
    json::Value o = json::Value::Object();
    o.Set("va", json::Value::String(FormatHex64((uint64_t)va)));

    HMODULE hMod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)(const void *)va, &hMod) && hMod)
    {
        wchar_t path[MAX_PATH * 2]{};
        DWORD n = GetModuleFileNameW(hMod, path, _countof(path));
        std::wstring wp(path, (size_t)n);
        size_t sl = wp.find_last_of(L"\\/");
        std::wstring base_name = (sl == std::wstring::npos) ? wp : wp.substr(sl + 1);
        uintptr_t mbase = (uintptr_t)hMod;
        o.Set("module", json::Value::String(enc::WideToUtf8(base_name)));
        o.Set("moduleBase", json::Value::String(FormatHex64((uint64_t)mbase)));
        o.Set("rva", json::Value::String(FormatHex64((uint64_t)(va - mbase))));
        o.Set("rvaInt", json::Value::Int((int64_t)(va - mbase)));
    }
    else
    {
        o.Set("module", json::Value::String("<unmapped>"));
    }
    return o;
}

json::Value CaptureRegisters(const CONTEXT *ctx)
{
    json::Value r = json::Value::Object();
    if (!ctx)
        return r;
#ifdef _WIN64
    r.Set("rip", json::Value::String(FormatHex64(ctx->Rip)));
    r.Set("rsp", json::Value::String(FormatHex64(ctx->Rsp)));
    r.Set("rbp", json::Value::String(FormatHex64(ctx->Rbp)));
    r.Set("rax", json::Value::String(FormatHex64(ctx->Rax)));
    r.Set("rbx", json::Value::String(FormatHex64(ctx->Rbx)));
    r.Set("rcx", json::Value::String(FormatHex64(ctx->Rcx)));
    r.Set("rdx", json::Value::String(FormatHex64(ctx->Rdx)));
    r.Set("rsi", json::Value::String(FormatHex64(ctx->Rsi)));
    r.Set("rdi", json::Value::String(FormatHex64(ctx->Rdi)));
    r.Set("r8", json::Value::String(FormatHex64(ctx->R8)));
    r.Set("r9", json::Value::String(FormatHex64(ctx->R9)));
    r.Set("eflags", json::Value::String(FormatHex32(ctx->EFlags)));
#else
    r.Set("eip", json::Value::String(FormatHex64(ctx->Eip)));
    r.Set("esp", json::Value::String(FormatHex64(ctx->Esp)));
    r.Set("ebp", json::Value::String(FormatHex64(ctx->Ebp)));
    r.Set("eax", json::Value::String(FormatHex64(ctx->Eax)));
    r.Set("ebx", json::Value::String(FormatHex64(ctx->Ebx)));
    r.Set("ecx", json::Value::String(FormatHex64(ctx->Ecx)));
    r.Set("edx", json::Value::String(FormatHex64(ctx->Edx)));
    r.Set("esi", json::Value::String(FormatHex64(ctx->Esi)));
    r.Set("edi", json::Value::String(FormatHex64(ctx->Edi)));
    r.Set("eflags", json::Value::String(FormatHex32(ctx->EFlags)));
#endif
    return r;
}

bool HandleSingleStep(PEXCEPTION_POINTERS ep)
{
    if (!ep || !ep->ContextRecord)
        return false;
    DWORD64 dr6 = (DWORD64)ep->ContextRecord->Dr6;
    if ((dr6 & 0xFULL) == 0)
        return false;

    bool handled = false;
    std::lock_guard<std::mutex> lock(g_wp_mu);
    for (int slot = 0; slot < 4; ++slot)
    {
        if ((dr6 & (1ULL << slot)) && g_slots[slot].active)
        {
            handled = true;
            uint64_t new_val = 0;
            t_in_watchpoint_read = true;
            ReadWatchValue(g_slots[slot].address, g_slots[slot].size, new_val);
            t_in_watchpoint_read = false;
            uint64_t old_val = g_slots[slot].last_val;
            g_slots[slot].last_val = new_val;

            uint32_t fi = 0, ln = 0;
            uint16_t dp = 0;
            tracer::GetCurrentLocation(fi, ln, dp);

            char msg[256];
            if (!g_slots[slot].var_name.empty())
            {
                snprintf(msg, sizeof(msg),
                         "watchpoint dr%d var=%s addr=0x%llX old=%lld new=%lld",
                         slot, g_slots[slot].var_name.c_str(),
                         (unsigned long long)g_slots[slot].address,
                         (long long)old_val, (long long)new_val);
            }
            else
            {
                snprintf(msg, sizeof(msg),
                         "watchpoint dr%d addr=0x%llX old=0x%llX new=0x%llX",
                         slot, (unsigned long long)g_slots[slot].address,
                         (unsigned long long)old_val, (unsigned long long)new_val);
            }
            tracer::RecordExternalEvent(tracer::EventKind::Watchpoint, fi, ln, dp, (uint32_t)slot, msg);
            if (g_wp_trigger_ev)
            {
                std::lock_guard<std::mutex> nlk(g_wp_notif_mu);
                if (g_wp_notif_count < 16)
                {
                    WatchNotifItem &wi = g_wp_notif_ring[g_wp_notif_count++];
                    wi.slot = slot;
                    wi.pause = g_slots[slot].pause_on_hit;
                    wi.line = ln;
                    wi.old_val = old_val;
                    wi.new_val = new_val;
                    snprintf(wi.var, sizeof(wi.var), "%s", g_slots[slot].var_name.c_str());
                    snprintf(wi.message, sizeof(wi.message), "%s", msg);
                }
                SetEvent(g_wp_trigger_ev);
            }
            if (g_slots[slot].mode == "exec")
                ep->ContextRecord->EFlags |= 0x10000u; // RF
        }
    }
    if (handled)
    {
        ep->ContextRecord->Dr6 &= ~0xFULL;
        return true;
    }
    return false;
}

DWORD WINAPI CrashReporterThread(LPVOID)
{
    for (;;)
    {
        if (!g_crash_trigger_ev)
            break;
        HANDLE evs[2] = {g_crash_trigger_ev, g_wp_trigger_ev};
        DWORD n_evs = g_wp_trigger_ev ? 2 : 1;
        DWORD wait_res = WaitForMultipleObjects(n_evs, evs, FALSE, INFINITE);
        if (g_crash_stop.load(std::memory_order_acquire))
            break;

        if (wait_res == WAIT_OBJECT_0 + 1)
        {
            WatchNotifItem local_items[16];
            size_t count = 0;
            {
                std::lock_guard<std::mutex> nlk(g_wp_notif_mu);
                count = g_wp_notif_count;
                for (size_t i = 0; i < count; ++i)
                    local_items[i] = g_wp_notif_ring[i];
                g_wp_notif_count = 0;
            }
            for (size_t i = 0; i < count; ++i)
            {
                const WatchNotifItem &wi = local_items[i];
                json::Value rep = json::Value::Object();
                rep.Set("type", json::Value::String("event"));
                rep.Set("event", json::Value::String("watchpoint"));
                rep.Set("slot", json::Value::Int(wi.slot));
                rep.Set("pause", json::Value::Bool(wi.pause));
                rep.Set("line", json::Value::Int((int64_t)wi.line));
                rep.Set("oldValue", json::Value::Int((int64_t)wi.old_val));
                rep.Set("newValue", json::Value::Int((int64_t)wi.new_val));
                if (wi.var[0])
                    rep.Set("var", json::Value::String(wi.var));
                rep.Set("message", json::Value::String(wi.message));
                if (g_crash_cb)
                    g_crash_cb(rep, g_crash_ctx);
            }
            continue;
        }
        if (wait_res != WAIT_OBJECT_0)
            break;

        const CrashSnapshot &s = g_crash_snap;
        json::Value rep = json::Value::Object();
        rep.Set("type", json::Value::String("event"));
        rep.Set("event", json::Value::String("crash"));
        rep.Set("code", json::Value::String(FormatHex32(s.code)));
        rep.Set("name", json::Value::String(FaultName(s.code)));
        rep.Set("pid", json::Value::Int((int64_t)s.pid));
        rep.Set("tid", json::Value::Int((int64_t)s.tid));
        rep.Set("imageBase", json::Value::String(FormatHex64((uint64_t)(uintptr_t)g_layout.module_base)));
        rep.Set("faultLocation", DescribeModuleAddress(s.ex_va));

        if (s.has_av)
        {
            const char *op_str = (s.access_op == 0) ? "read" : (s.access_op == 1) ? "write" : (s.access_op == 8) ? "execute" : "unknown";
            rep.Set("accessOp", json::Value::String(op_str));
            rep.Set("accessAddress", json::Value::String(FormatHex64((uint64_t)s.access_addr)));
        }

        rep.Set("registers", CaptureRegisters(&s.ctx));

        json::Value bt_arr = json::Value::Array();
        for (USHORT i = 0; i < s.nframes; ++i)
            bt_arr.Push(DescribeModuleAddress((uintptr_t)s.bt[i]));
        rep.Set("nativeBacktrace", std::move(bt_arr));

        json::Value ahk = json::Value::Object();
        ahk.Set("fileIndex", json::Value::Int((int64_t)s.fi));
        ahk.Set("file", json::Value::String(tracer::GetSourceFilePath(s.fi)));
        ahk.Set("line", json::Value::Int((int64_t)s.ln));
        ahk.Set("stackDepth", json::Value::Int((int64_t)s.dp));
        rep.Set("ahkLocation", std::move(ahk));
        rep.Set("recentTrace", tracer::GetLastEventsForCrash(64));

        if (g_crash_cb)
            g_crash_cb(rep, g_crash_ctx);
        if (g_crash_done_ev)
            SetEvent(g_crash_done_ev);
        ResetEvent(g_crash_trigger_ev);
    }
    return 0;
}

LONG CALLBACK VehHandler(PEXCEPTION_POINTERS ep)
{
    if (!ep || !ep->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;

    DWORD code = ep->ExceptionRecord->ExceptionCode;

    if (code == EXCEPTION_SINGLE_STEP && t_in_watchpoint_read)
    {
        if (ep->ContextRecord)
            ep->ContextRecord->Dr6 &= ~0xFULL;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (tracer::IsInsideSafeProbe())
        return EXCEPTION_CONTINUE_SEARCH;

    // 1. Hardware debug register watchpoint trap
    if (code == EXCEPTION_SINGLE_STEP)
    {
        if (HandleSingleStep(ep))
            return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // 2. Explicitly ignore C++ exceptions, thread-naming, OutputDebugString, breakpoints, guard pages
    if (code == 0xE06D7363u || code == 0x406D1388u ||
        code == 0x40010006u || code == 0x4001000Au ||
        code == EXCEPTION_BREAKPOINT || code == EXCEPTION_GUARD_PAGE ||
        !IsFatalFaultCode(code))
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (InterlockedCompareExchange(&g_in_fatal, 1, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    g_crash_snap = CrashSnapshot{};
    g_crash_snap.code = code;
    g_crash_snap.pid = GetCurrentProcessId();
    g_crash_snap.tid = GetCurrentThreadId();
    g_crash_snap.ex_va = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
    {
        g_crash_snap.has_av = true;
        g_crash_snap.access_op = ep->ExceptionRecord->ExceptionInformation[0];
        g_crash_snap.access_addr = ep->ExceptionRecord->ExceptionInformation[1];
    }
    if (ep->ContextRecord)
        g_crash_snap.ctx = *ep->ContextRecord;
    if (code != EXCEPTION_STACK_OVERFLOW)
        g_crash_snap.nframes = CaptureStackBackTrace(0, 24, g_crash_snap.bt, nullptr);
    else
        g_crash_snap.bt[g_crash_snap.nframes++] = (void *)g_crash_snap.ex_va;
    tracer::GetCurrentLocation(g_crash_snap.fi, g_crash_snap.ln, g_crash_snap.dp);

    if (g_crash_trigger_ev && g_crash_thread)
    {
        SetEvent(g_crash_trigger_ev);
        if (g_crash_done_ev)
            WaitForSingleObject(g_crash_done_ev, 3000);
    }

    TerminateProcess(GetCurrentProcess(), code);
    return EXCEPTION_CONTINUE_SEARCH;
}

DWORD PickTargetThreadId()
{
    DWORD main_tid = 0;
    inspector::FindMainWindow(&main_tid);
    if (main_tid)
        return main_tid;

    // Fallback: pick earliest created thread in current PID that isn't current thread
    DWORD pid = GetCurrentProcessId();
    DWORD cur = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    DWORD first_tid = 0;
    if (Thread32First(snap, &te))
    {
        do
        {
            if (te.th32OwnerProcessID == pid && te.th32ThreadID != cur)
            {
                first_tid = te.th32ThreadID;
                break;
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return first_tid;
}

uintptr_t ResolveVarAddress(const discovery::TargetLayout &layout, const std::string &var_name, bool &found)
{
    found = false;
    if (!layout.addr_g_script || var_name.empty())
        return 0;

    BYTE *script_obj = (BYTE *)layout.addr_g_script;
    if (layout.g_script_is_ptr)
    {
        BYTE *deref = nullptr;
        if (!tracer::SafeReadBytes(script_obj, &deref, sizeof(deref)) || !deref)
            return 0;
        script_obj = deref;
    }

    std::wstring wname = enc::Utf8ToWide(var_name);
    const size_t scan_lo = (sizeof(void *) == 8) ? 0x38u : 0x20u;
    const size_t scan_hi = (sizeof(void *) == 8) ? 0x480u : 0x280u;
    const size_t cand_names[] = {(sizeof(void *) == 8) ? 0x28u : 0x18u,
                                 (sizeof(void *) == 8) ? 0x20u : 0x14u};

    for (size_t off = scan_lo; off <= scan_hi; off += sizeof(void *))
    {
        BYTE **items = nullptr;
        int count = 0;
        if (!tracer::SafeReadBytes(script_obj + off, &items, sizeof(items)) || !items)
            continue;
        if (!tracer::SafeReadBytes(script_obj + off + sizeof(void *), &count, sizeof(count)))
            continue;
        if (count <= 0 || count > 10000)
            continue;
        for (int idx = 0; idx < count && idx < 1024; ++idx)
        {
            BYTE *v = nullptr;
            if (!tracer::SafeReadBytes(items + idx, &v, sizeof(v)) || !v)
                continue;
            for (size_t noff : cand_names)
            {
                size_t attrib_off = (sizeof(void *) == 8)
                                        ? (noff >= 0x28u ? 0x21u : 0x19u)
                                        : (noff >= 0x18u ? 0x15u : 0x11u);
                BYTE vtype = 99;
                if (!tracer::SafeReadBytes(v + attrib_off + 2, &vtype, 1) || vtype > 5)
                    continue;
                wchar_t *nm = nullptr;
                if (!tracer::SafeReadBytes(v + noff, &nm, sizeof(nm)) || !nm)
                    continue;
                wchar_t buf[128]{};
                if (tracer::SafeCopyWide(nm, buf, _countof(buf)) && _wcsicmp(buf, wname.c_str()) == 0)
                {
                    // Follow VAR_ALIAS chain (vtype == 0 -> mAliasFor at +0x00)
                    BYTE *cur_var = v;
                    for (int hop = 0; hop < 8; ++hop)
                    {
                        BYTE vt = 99;
                        if (!tracer::SafeReadBytes(cur_var + attrib_off + 2, &vt, 1) || vt != 0)
                            break;
                        BYTE *next_var = nullptr;
                        if (!tracer::SafeReadBytes(cur_var, &next_var, sizeof(next_var)) || !next_var || next_var == cur_var)
                            break;
                        cur_var = next_var;
                    }
                    found = true;
                    return (uintptr_t)cur_var; // Watch Var::mContentsInt64 at +0x00!
                }
            }
        }
    }
    return 0;
}

bool ApplyDebugRegistersToThread(DWORD tid)
{
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, tid);
    if (!th)
        return false;

    bool ok = false;
    if (SuspendThread(th) != (DWORD)-1)
    {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(th, &ctx))
        {
            ctx.Dr0 = ctx.Dr1 = ctx.Dr2 = ctx.Dr3 = 0;
            ctx.Dr6 = 0;
            DWORD64 dr7 = 0x400; // bit 10 reserved=1
            for (int slot = 0; slot < 4; ++slot)
            {
                if (!g_slots[slot].active || (g_slots[slot].thread_id != 0 && g_slots[slot].thread_id != tid))
                    continue;
                if (slot == 0) ctx.Dr0 = g_slots[slot].address;
                else if (slot == 1) ctx.Dr1 = g_slots[slot].address;
                else if (slot == 2) ctx.Dr2 = g_slots[slot].address;
                else if (slot == 3) ctx.Dr3 = g_slots[slot].address;

                // Enable L_slot
                dr7 |= (1ULL << (slot * 2));
                uint64_t rw = 1; // write-only default
                if (g_slots[slot].mode == "readwrite") rw = 3;
                else if (g_slots[slot].mode == "exec") rw = 0;

                uint64_t len = 3; // 4 bytes default
                if (g_slots[slot].size == 1) len = 0;
                else if (g_slots[slot].size == 2) len = 1;
                else if (g_slots[slot].size == 8) len = 2; // x64 8-byte watchpoint

                if (rw == 0)
                    len = 0; // execute breakpoints require len=0

                dr7 |= (rw << (16 + slot * 4));
                dr7 |= (len << (18 + slot * 4));
            }
            ctx.Dr7 = (DWORD_PTR)dr7;
            ok = (SetThreadContext(th, &ctx) != FALSE);
        }
        ResumeThread(th);
    }
    CloseHandle(th);
    return ok;
}

} // namespace

bool Initialize(const discovery::TargetLayout &layout, CrashCallback cb, void *ctx)
{
    g_layout = layout;
    g_crash_cb = cb;
    g_crash_ctx = ctx;
    g_crash_stop.store(false, std::memory_order_release);
    if (!g_crash_trigger_ev)
        g_crash_trigger_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_crash_done_ev)
        g_crash_done_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_wp_trigger_ev)
        g_wp_trigger_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_crash_thread && g_crash_trigger_ev)
        g_crash_thread = CreateThread(nullptr, 0, CrashReporterThread, nullptr, 0, nullptr);
    if (!g_veh_handle)
        g_veh_handle = AddVectoredExceptionHandler(1, VehHandler);
    return g_veh_handle != nullptr;
}

void Shutdown()
{
    std::lock_guard<std::mutex> lock(g_wp_mu);
    for (int slot = 0; slot < 4; ++slot)
    {
        if (g_slots[slot].active)
        {
            DWORD tid = g_slots[slot].thread_id;
            g_slots[slot] = WatchSlot{};
            if (tid)
                ApplyDebugRegistersToThread(tid);
        }
    }
    if (g_veh_handle)
    {
        RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
    g_crash_stop.store(true, std::memory_order_release);
    if (g_crash_trigger_ev)
        SetEvent(g_crash_trigger_ev);
    if (g_crash_thread)
    {
        WaitForSingleObject(g_crash_thread, 1500);
        CloseHandle(g_crash_thread);
        g_crash_thread = nullptr;
    }
    if (g_crash_trigger_ev)
    {
        CloseHandle(g_crash_trigger_ev);
        g_crash_trigger_ev = nullptr;
    }
    if (g_crash_done_ev)
    {
        CloseHandle(g_crash_done_ev);
        g_crash_done_ev = nullptr;
    }
    if (g_wp_trigger_ev)
    {
        CloseHandle(g_wp_trigger_ev);
        g_wp_trigger_ev = nullptr;
    }
    g_crash_cb = nullptr;
    g_crash_ctx = nullptr;
}

json::Value SetWatchpoint(const discovery::TargetLayout &layout,
                          uint64_t address, const std::string &var_name,
                          int size_in, const std::string &mode_in,
                          bool pause_on_hit)
{
    json::Value out = json::Value::Object();
    uintptr_t addr = (uintptr_t)address;
    if (addr == 0 && !var_name.empty())
    {
        bool found = false;
        addr = ResolveVarAddress(layout, var_name, found);
        if (!found || !addr)
        {
            out.Set("ok", json::Value::Bool(false));
            out.Set("error", json::Value::String("variable not found for watchpoint: " + var_name));
            return out;
        }
    }
    if (!addr)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("watchpoint requires nonzero address or valid var name"));
        return out;
    }

    int sz = size_in;
    if (sz != 1 && sz != 2 && sz != 4 && sz != 8)
        sz = (sizeof(void *) == 8) ? 8 : 4;
#ifndef _WIN64
    if (sz == 8) sz = 4;
#endif
    std::string mode = mode_in.empty() ? "write" : enc::ToLowerAscii(mode_in);
    if (mode != "exec" && (addr & ((uintptr_t)sz - 1)) != 0)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("watchpoint address must be aligned to size"));
        return out;
    }
    DWORD tid = PickTargetThreadId();
    if (!tid)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("could not resolve target main thread ID"));
        return out;
    }

    std::lock_guard<std::mutex> lock(g_wp_mu);
    int chosen = -1;
    for (int i = 0; i < 4; ++i)
    {
        if (!g_slots[i].active)
        {
            chosen = i;
            break;
        }
    }
    if (chosen == -1)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("all 4 hardware debug registers (DR0..DR3) are in use"));
        return out;
    }

    WatchSlot ws;
    ws.active = true;
    ws.pause_on_hit = pause_on_hit;
    ws.thread_id = tid;
    ws.address = addr;
    ws.size = sz;
    ws.mode = mode;
    ws.var_name = var_name;
    ReadWatchValue(addr, sz, ws.last_val);

    g_slots[chosen] = ws;
    if (!ApplyDebugRegistersToThread(tid))
    {
        g_slots[chosen] = WatchSlot{};
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("SetThreadContext failed for hardware watchpoint"));
        return out;
    }

    out.Set("ok", json::Value::Bool(true));
    out.Set("slot", json::Value::Int(chosen));
    out.Set("address", json::Value::String(FormatHex64((uint64_t)addr)));
    out.Set("size", json::Value::Int(sz));
    out.Set("mode", json::Value::String(mode));
    out.Set("tid", json::Value::Int((int64_t)tid));
    out.Set("pauseOnHit", json::Value::Bool(pause_on_hit));
    if (!var_name.empty())
        out.Set("var", json::Value::String(var_name));
    return out;
}

json::Value RemoveWatchpoint(int slot)
{
    json::Value out = json::Value::Object();
    if (slot < 0 || slot > 3)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("slot must be 0..3"));
        return out;
    }
    std::lock_guard<std::mutex> lock(g_wp_mu);
    DWORD tid = g_slots[slot].thread_id;
    g_slots[slot] = WatchSlot{};
    if (tid)
        ApplyDebugRegistersToThread(tid);
    out.Set("ok", json::Value::Bool(true));
    out.Set("slot", json::Value::Int(slot));
    return out;
}

} // namespace veh_guard
