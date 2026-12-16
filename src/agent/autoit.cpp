// AutoIt v3 in-process backend. See autoit.h for the contract.
//
// Clean-room layout for AutoIt 3.3.18.0 x64 (SHA-256 pinned). The interpreter's
// `Execute` built-in parses a string into a line object and runs it through the
// same expression executor used for normal script lines; we reuse that path for
// eval, dispatched on the main thread via the hidden "AutoIt v3" window safepoint.

#include "autoit.h"

#include "../common/encoding.h"
#include "iat_shield.h"
#include "inspector.h"

#include <windows.h>
#include <atomic>
#include <cstring>
#include <mutex>

namespace autoit {

namespace {

// SHA-256 of the verified AutoIt 3.3.18.0 x64 interpreter (AutoIt3_x64.exe).
constexpr const char *kSha256_33180_x64 =
    "5d69a932a077fee044b193c28e84564143f5c7e51079ab48e88fef74ab0b77b7";
// SHA-256 of the verified AutoIt 3.3.18.0 x86 interpreter (AutoIt3.exe).
constexpr const char *kSha256_33180_x86 =
    "bdd2b7236a110b04c288380ad56e8d7909411da93eed2921301206de0cb0dda1";

// Relative virtual addresses (image base 0x140000000) for 3.3.18.0 x64.
constexpr uintptr_t kRvaGScript      = 0x000fa2a0; // global AutoIt_Script object
constexpr uintptr_t kRvaHiddenHwnd   = 0x000f8470; // &global hidden "AutoIt v3" HWND
constexpr uintptr_t kRvaFnParse      = 0x00007ad0; // int(script,0,wstr,out_line)
constexpr uintptr_t kRvaFnExec       = 0x00013710; // int(script,line,&index,result_var,-1)
constexpr uintptr_t kRvaFnExecute    = 0x000994b4; // built-in Execute handler
constexpr uintptr_t kRvaFnVarCoerce  = 0x0000a698; // coerce Var to string in place
constexpr uintptr_t kRvaLineMarker   = 0x000bd5f0; // empty-line sentinel
constexpr uintptr_t kRvaEmptyString  = 0x000bd5a0; // empty-string sentinel

// Relative virtual addresses (image base 0x400000) for 3.3.18.0 x86. The x86 Var
// packs the type at +0xc and the line's token array at +4 (32-bit pointers). Parse,
// executor and coerce-to-string are all thiscall (a0 in ECX): parse/exec take the
// script object, coerce takes the result Var (prologue MOV ESI,ECX at 0x407932).
constexpr uintptr_t kRva32HiddenHwnd  = 0x000d946c;
constexpr uintptr_t kRva32GScript     = 0x000da470; // global AutoIt_Script object (x86)
constexpr uintptr_t kRva32FnParse     = 0x0000a430; // thiscall(script,0,wstr,out_line)
constexpr uintptr_t kRva32FnExec      = 0x0000f290; // thiscall(script,line,&index,result,-1)
constexpr uintptr_t kRva32FnVarCoerce = 0x00007928;
constexpr uintptr_t kRva32LineMarker  = 0x000a3c2c;
constexpr uintptr_t kRva32EmptyString = 0x000a3bd8;

constexpr UINT WM_MCP_SAFEPOINT = WM_APP + 0x4D;

Layout g_layout;
bool g_is_x86 = false;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_eval_ok{false};
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_safepoint_ok{false};
std::atomic<uint64_t> g_fault_addr{0};

HWND g_hidden = nullptr;
WNDPROC g_orig_wndproc = nullptr;
HANDLE g_init_thread = nullptr;
std::mutex g_subclass_mu;

struct SafepointTask {
    void (*fn)(void *);
    void *ctx;
    HANDLE done;
};

LRESULT CALLBACK HiddenWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_MCP_SAFEPOINT && wp)
    {
        SafepointTask *task = (SafepointTask *)wp;
        if (task->fn)
            task->fn(task->ctx);
        if (task->done)
            SetEvent(task->done);
        return 0;
    }
    WNDPROC orig = g_orig_wndproc;
    if (orig)
        return CallWindowProcW(orig, hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool RunOnMainThread(void (*fn)(void *), void *ctx, DWORD timeout_ms)
{
    HWND hwnd = g_hidden;
    if (!hwnd || !IsWindow(hwnd))
        return false;
    SafepointTask task{fn, ctx, CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!task.done)
        return false;
    if (!PostMessageW(hwnd, WM_MCP_SAFEPOINT, (WPARAM)&task, 0))
    {
        CloseHandle(task.done);
        return false;
    }
    DWORD wr = WaitForSingleObject(task.done, timeout_ms);
    CloseHandle(task.done);
    return wr == WAIT_OBJECT_0;
}

struct EvalCtx {
    std::wstring wexpr;
    std::string result;
    std::string error;
    bool ok = false;
    void *exec_ctx = nullptr; // execution context for exec a0 (null -> g_script)
};

// --- DR0 per-line execution safepoint -------------------------------------
// The per-line interpreter function (and the expression executor) use RSP-relative
// prologues, so inline detours are unsafe. A DR0 execute breakpoint on the per-line
// function gives a main-thread safepoint with a live current-line context (RCX),
// which builtin function dispatch requires. It fires once per executed script line
// (including each iteration of a Sleep loop).
constexpr uintptr_t kRvaPerLine = 0x00012890;

struct PendingEval {
    EvalCtx *ctx;
    HANDLE done;
};

void *g_perline_addr = nullptr;
void *g_pending_eval = nullptr; // PendingEval*, consumed by the VEH handler
std::atomic<bool> g_dr0_active{false};
std::atomic<uint64_t> g_line_hits{0};
std::atomic<void *> g_current_line{nullptr};
void *g_veh_handle = nullptr;
DWORD g_main_tid = 0;

// --- Per-line flight recorder (ring buffer fed by the DR0 executor breakpoint) ---
struct TraceEvent {
    uint64_t seq;
    uint64_t qpc;
    uint64_t ctx;
    uint32_t line;
    uint32_t kind; // 1 = line/expression execution
};
constexpr uint32_t kTraceCap = 8192;
TraceEvent g_trace_ring[kTraceCap];
std::atomic<uint32_t> g_trace_head{0};
std::atomic<uint64_t> g_trace_seq{0};
std::atomic<bool> g_trace_enabled{false};

void ReadCtxFields(void *ctx, uint64_t *out, int n)
{
    __try
    {
        for (int i = 0; i < n; ++i)
            out[i] = *((uint64_t *)ctx + i);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        for (int i = 0; i < n; ++i)
            out[i] = 0;
    }
}

// The executor's a1 (RDX) is the line object: line[1] = token array; a2 (R8) points
// at the current token index; each token stores its source line number at +10 (u16).
uint32_t ExtractLineNumber(void *line, void *pindex)
{
    __try
    {
#ifndef _WIN64
        if (g_is_x86)
        {
            uint32_t token_array = *(uint32_t *)((unsigned char *)line + 4);
            uint32_t index = *(uint32_t *)pindex;
            uint32_t token = *(uint32_t *)(uintptr_t)(token_array + index * 4);
            return *(uint16_t *)(uintptr_t)(token + 10);
        }
#endif
        uint64_t token_array = *(uint64_t *)((unsigned char *)line + 8);
        uint32_t index = *(uint32_t *)pindex;
        uint64_t token = *(uint64_t *)(token_array + (uint64_t)index * 8);
        return *(uint16_t *)(token + 10);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

void RecordTrace(void *ctx, void *line, void *pindex)
{
    if (!g_trace_enabled.load())
        return;
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    uint32_t line_no = ExtractLineNumber(line, pindex);
    uint32_t h = g_trace_head.fetch_add(1) % kTraceCap;
    g_trace_ring[h].seq = g_trace_seq.fetch_add(1);
    g_trace_ring[h].qpc = (uint64_t)qpc.QuadPart;
    g_trace_ring[h].ctx = (uint64_t)ctx;
    g_trace_ring[h].line = line_no;
    g_trace_ring[h].kind = 1;
}

// --- Interactive debugger: breakpoints / pause / step / continue -------------
// The DR0 executor breakpoint is the line boundary. On a breakpoint/pause/step the
// script thread parks in a pause loop (inside the VEH context) that services eval
// requests until resumed. g_in_eval guards re-entrancy: eval calls the executor,
// which re-triggers DR0; the nested handler must skip the pause logic.
std::atomic<bool> g_paused{false};
std::atomic<bool> g_pause_requested{false};
std::atomic<bool> g_step_requested{false};
std::atomic<bool> g_resume_requested{false};
std::atomic<bool> g_in_eval{false};
std::atomic<uint32_t> g_paused_line{0};
std::mutex g_bp_mu;
uint32_t g_breakpoints[64];
int g_bp_count = 0;

bool IsBreakpoint(uint32_t line)
{
    std::lock_guard<std::mutex> lock(g_bp_mu);
    for (int i = 0; i < g_bp_count; ++i)
        if (g_breakpoints[i] == line)
            return true;
    return false;
}

// --- Data watchpoints on DR1..DR3 -------------------------------------------
std::mutex g_watch_mu;
uint64_t g_watch_addr[3] = {0, 0, 0};
int g_watch_size[3] = {0, 0, 0};
int g_watch_mode[3] = {0, 0, 0}; // 1=write, 3=readwrite
std::atomic<uint64_t> g_watch_hits{0};
std::atomic<uint64_t> g_watch_last_addr{0};

bool ApplyWatchRegs()
{
    if (!g_main_tid)
        return false;
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                           FALSE, g_main_tid);
    if (!th)
        return false;
    SuspendThread(th);
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    bool ok = false;
    if (GetThreadContext(th, &c))
    {
        uint64_t dr[3] = {c.Dr1, c.Dr2, c.Dr3};
        uint64_t dr7 = c.Dr7;
        for (int i = 0; i < 3; ++i)
        {
            int bit = i + 1;
            if (g_watch_addr[i])
            {
                dr[i] = g_watch_addr[i];
                dr7 |= (1ull << (2 * bit)); // local enable
                uint64_t cond = g_watch_mode[i] == 3 ? 3ull : 1ull;
                uint64_t sz = g_watch_size[i] == 8 ? 2ull
                            : g_watch_size[i] == 4 ? 3ull
                            : g_watch_size[i] == 2 ? 1ull : 0ull;
                dr7 &= ~(3ull << (16 + 4 * bit));
                dr7 |= (cond << (16 + 4 * bit));
                dr7 &= ~(3ull << (18 + 4 * bit));
                dr7 |= (sz << (18 + 4 * bit));
            }
            else
            {
                dr7 &= ~(1ull << (2 * bit));
            }
        }
#ifdef _WIN64
        c.Dr1 = dr[0];
        c.Dr2 = dr[1];
        c.Dr3 = dr[2];
        c.Dr7 = dr7;
#else
        c.Dr1 = (DWORD)dr[0];
        c.Dr2 = (DWORD)dr[1];
        c.Dr3 = (DWORD)dr[2];
        c.Dr7 = (DWORD)dr7;
#endif
        ok = SetThreadContext(th, &c) != 0;
    }
    ResumeThread(th);
    CloseHandle(th);
    return ok;
}

void EvalTask(void *p); // defined below; runs an EvalCtx at a safepoint

bool SetDr0(void *addr, bool enable)
{
    if (!g_main_tid)
        return false;
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                           FALSE, g_main_tid);
    if (!th)
        return false;
    SuspendThread(th);
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    bool ok = false;
    if (GetThreadContext(th, &c))
    {
        uint64_t dr7 = c.Dr7;
        if (enable)
        {
#ifdef _WIN64
            c.Dr0 = (DWORD64)addr;
#else
            c.Dr0 = (DWORD)(uintptr_t)addr;
#endif
            dr7 |= 1ull;          // local enable DR0
            dr7 &= ~(3ull << 16); // DR0 condition = execution
            dr7 &= ~(3ull << 18); // DR0 size = 1 byte
        }
        else
        {
            dr7 &= ~1ull;
        }
#ifdef _WIN64
        c.Dr7 = dr7;
#else
        c.Dr7 = (DWORD)dr7;
#endif
        ok = SetThreadContext(th, &c) != 0;
    }
    ResumeThread(th);
    CloseHandle(th);
    return ok;
}

LONG WINAPI AutoitVeh(PEXCEPTION_POINTERS ep)
{
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord)
        return EXCEPTION_CONTINUE_SEARCH;
    if (ep->ExceptionRecord->ExceptionCode != STATUS_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *c = ep->ContextRecord;
    // Data watchpoint hits (DR1..DR3): record and resume.
    if (c->Dr6 & 0xEull)
    {
        for (int i = 0; i < 3; ++i)
        {
            if (c->Dr6 & (1ull << (i + 1)))
            {
                g_watch_hits.fetch_add(1);
                g_watch_last_addr.store(g_watch_addr[i]);
            }
        }
        c->Dr6 = 0;
        c->EFlags |= 0x10000;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!(c->Dr6 & 1ull))
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_perline_addr &&
        (void *)ep->ExceptionRecord->ExceptionAddress != g_perline_addr)
        return EXCEPTION_CONTINUE_SEARCH;
    c->Dr6 = 0;
    // Re-entrancy guard: eval calls the executor, which re-triggers DR0; the nested
    // handler must skip the pause/trace logic and let the executor run.
    if (g_in_eval.load())
    {
        c->EFlags |= 0x10000;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
#ifdef _WIN64
    void *curline = (void *)c->Rcx; // executor a0 = live execution context
    void *lineobj = (void *)c->Rdx; // executor a1 = line object
    void *pindex = (void *)c->R8;   // executor a2 = &token index
#else
    // x86 executor is thiscall: a0 = this in ECX; a1/a2 are stack args at the
    // entry ESP (DR0 faults on the first instruction, before the prologue).
    void *curline = (void *)c->Ecx;
    void *lineobj = nullptr;
    void *pindex = nullptr;
    __try
    {
        lineobj = *(void **)(c->Esp + 4);
        pindex = *(void **)(c->Esp + 8);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
#endif
    g_current_line.store(curline);
    g_line_hits.fetch_add(1);
    RecordTrace(curline, lineobj, pindex);
    uint32_t line_no = ExtractLineNumber(lineobj, pindex);
    bool should_pause = g_pause_requested.load() || g_step_requested.load() || IsBreakpoint(line_no);
    if (should_pause)
    {
        g_pause_requested.store(false);
        g_step_requested.store(false);
        g_paused_line.store(line_no);
        g_paused.store(true);
        // Park the script thread; service eval requests until resumed.
        while (!g_resume_requested.load() && !g_stopping.load())
        {
            void *p = InterlockedExchangePointer(&g_pending_eval, nullptr);
            if (p)
            {
                PendingEval *pe = (PendingEval *)p;
                if (pe->ctx)
                {
                    pe->ctx->exec_ctx = curline;
                    g_in_eval.store(true);
                    EvalTask(pe->ctx);
                    g_in_eval.store(false);
                }
                if (pe->done)
                    SetEvent(pe->done);
            }
            Sleep(5);
        }
        g_resume_requested.store(false);
        g_paused.store(false);
    }
    c->EFlags |= 0x10000; // RF: skip the breakpoint for this instruction
    return EXCEPTION_CONTINUE_EXECUTION;
}

LONG CaptureFault(EXCEPTION_POINTERS *ep)
{
    if (ep && ep->ExceptionRecord)
        g_fault_addr.store((uint64_t)ep->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_EXECUTE_HANDLER;
}

void ReadScriptFields(void *script, uint64_t *p0, uint64_t *ft)
{
    __try
    {
        *p0 = *(uint64_t *)script;
        *ft = *(uint64_t *)((unsigned char *)script + 0x7a4);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *p0 = 0;
        *ft = 0;
    }
}

// POD-only SEH worker (no C++ object unwinding allowed in __try). Returns 0 on
// success and writes the coerced result string into `out`; negative codes map to
// parse/exec failure or a guarded access violation.
int EvalRaw(void *script, void *parse, void *exec, void *coerce, void *marker,
            const wchar_t *expr, wchar_t *out, size_t out_cap, void *exec_ctx)
{
    __try
    {
        unsigned char line[0x40] = {};
        unsigned char result[0x40] = {};
        *(void **)line = marker;
        // Executor convention: a0 = execution context (script object for idle eval;
        // the live current-line for a per-line safepoint, which builtin dispatch
        // requires), a1 = parsed line, a2 = &token_index, a3 = result Var, a4 = -1.
        unsigned int index = 0;
        int pr, er;
#ifndef _WIN64
        if (g_is_x86)
        {
            // x86: Var type at +0xc; parse and executor are thiscall (a0 = script
            // object in ECX), matching the x64 argument order. Leave the result Var
            // zeroed so the executor initializes its own type tag.
            using ParseFn32 = int(__thiscall *)(void *, int, const wchar_t *, void *);
            using ExecFn32 = int(__thiscall *)(void *, void *, unsigned int *, void *, unsigned int);
            // coerce is thiscall too (prologue MOV ESI,ECX): a0 = result Var in ECX.
            using CoerceFn = void(__thiscall *)(void *);
            pr = ((ParseFn32)parse)(script, 0, expr, line);
            if (pr < 0)
                return -1;
            er = ((ExecFn32)exec)(exec_ctx, line, &index, result, 0xffffffffu);
            if (er < 0)
                return -2;
            ((CoerceFn)coerce)(result);
        }
        else
#endif
        {
            *(unsigned int *)(result + 0x10) = 1;
            using ParseFn = int (*)(void *, int, const wchar_t *, void *);
            using ExecFn = int (*)(void *, void *, unsigned int *, void *, unsigned int);
            using CoerceFn = void (*)(void *);
            pr = ((ParseFn)parse)(script, 0, expr, line);
            if (pr < 0)
                return -1;
            er = ((ExecFn)exec)(exec_ctx, line, &index, result, 0xffffffffu);
            if (er < 0)
                return -2;
            ((CoerceFn)coerce)(result);
        }
        void *str_obj = *(void **)(result + 8);
        const wchar_t *s = str_obj ? *(const wchar_t **)str_obj : nullptr;
        if (s)
            wcsncpy_s(out, out_cap, s, _TRUNCATE);
        else
            out[0] = 0;
        return 0;
    }
    __except (CaptureFault(GetExceptionInformation()))
    {
        return -3;
    }
}

void EvalTask(void *p)
{
    EvalCtx *c = (EvalCtx *)p;
    wchar_t buf[4096];
    buf[0] = 0;
    int rc = EvalRaw(g_layout.g_script, g_layout.fn_parse, g_layout.fn_exec,
                     g_layout.fn_var_coerce, g_layout.line_marker,
                     c->wexpr.c_str(), buf, _countof(buf),
                     c->exec_ctx ? c->exec_ctx : g_layout.g_script);
    if (rc == 0)
    {
        c->result = enc::WideToUtf8(buf);
        c->ok = true;
    }
    else if (rc == -1)
        c->error = "AutoIt parse failed";
    else if (rc == -2)
        c->error = "AutoIt execution failed";
    else
        c->error = "access violation during AutoIt eval";
}

bool EvalSelfTest()
{
    EvalCtx c;
    c.wexpr = L"1 + 1";
    // x86 expression eval needs the live current-line context (DR0-captured), not
    // the global script object.
    if (g_is_x86)
        c.exec_ctx = g_current_line.load();
    if (!RunOnMainThread(EvalTask, &c, 3000))
        return false;
    return c.ok && c.result == "2";
}

void PingTask(void *p)
{
    *(bool *)p = true;
}

bool SafepointPing()
{
    bool fired = false;
    if (!RunOnMainThread(PingTask, &fired, 2000))
        return false;
    return fired;
}

void SubclassHiddenWindow()
{
    std::lock_guard<std::mutex> lock(g_subclass_mu);
    if (g_hidden || !g_layout.p_hidden_hwnd)
        return;
    HWND hwnd = (HWND)*g_layout.p_hidden_hwnd;
    if (!hwnd || !IsWindow(hwnd))
        return;
    g_orig_wndproc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)HiddenWndProc);
    g_hidden = hwnd;
}

DWORD WINAPI InitThreadProc(LPVOID)
{
    // For launch-suspended startup the script object / hidden window do not exist
    // yet; wait for the interpreter to create them, then subclass + self-test eval.
    for (int i = 0; i < 500 && !g_stopping.load(); ++i)
    {
        if (g_layout.p_hidden_hwnd && *g_layout.p_hidden_hwnd)
        {
            SubclassHiddenWindow();
            if (g_hidden)
            {
                if (SafepointPing())
                    g_safepoint_ok.store(true);
                // Arm the DR0 per-line safepoint (live current-line context) so
                // builtin function-call eval works, and count line hits for trace.
                g_main_tid = GetWindowThreadProcessId(g_hidden, nullptr);
                g_perline_addr = g_layout.base + (g_is_x86 ? kRva32FnExec : kRvaFnExec);
                if (!g_veh_handle)
                    g_veh_handle = AddVectoredExceptionHandler(1, AutoitVeh);
                if (g_main_tid && SetDr0(g_perline_addr, true))
                    g_dr0_active.store(true);
                // Wait for DR0 to capture a live line context (required for the x86
                // self-test, which has no global script object to fall back on).
                for (int j = 0; j < 150 && !g_current_line.load() && !g_stopping.load(); ++j)
                    Sleep(20);
                if (EvalSelfTest())
                    g_eval_ok.store(true);
                break;
            }
        }
        Sleep(20);
    }
    return 0;
}

} // namespace

bool Detect(const pe::Info &pe, const std::wstring &exe_path)
{
    (void)pe;
    size_t slash = exe_path.find_last_of(L"\\/");
    std::wstring base = (slash != std::wstring::npos) ? exe_path.substr(slash + 1) : exe_path;
    // AutoIt3.exe / AutoIt3_x64.exe (compiled scripts keep the AutoIt stub name).
    return _wcsnicmp(base.c_str(), L"AutoIt3", 7) == 0;
}

bool Initialize(const ipc::AgentConfig &cfg, const pe::Info &pe, discovery::Capabilities &caps)
{
    (void)cfg;
    g_layout = Layout{};
    g_layout.base = (BYTE *)GetModuleHandleW(nullptr);
    g_layout.image_size = pe.size_of_image;
    g_layout.version = pe.file_version;

    std::string sha = pe.sha256;
    for (auto &ch : sha)
        ch = (char)tolower((unsigned char)ch);

    if (pe.bits == 64 && sha == kSha256_33180_x64)
    {
        BYTE *b = g_layout.base;
        g_is_x86 = false;
        g_layout.matched = true;
        g_layout.g_script     = b + kRvaGScript;
        g_layout.p_hidden_hwnd = (void **)(b + kRvaHiddenHwnd);
        g_layout.fn_parse     = b + kRvaFnParse;
        g_layout.fn_exec      = b + kRvaFnExec;
        g_layout.fn_execute   = b + kRvaFnExecute;
        g_layout.fn_var_coerce = b + kRvaFnVarCoerce;
        g_layout.line_marker  = b + kRvaLineMarker;
        g_layout.empty_string = b + kRvaEmptyString;
    }
    else if (pe.bits == 32 && sha == kSha256_33180_x86)
    {
        BYTE *b = g_layout.base;
        g_is_x86 = true;
        g_layout.matched = true;
        g_layout.g_script     = b + kRva32GScript;
        g_layout.p_hidden_hwnd = (void **)(b + kRva32HiddenHwnd);
        g_layout.fn_parse     = b + kRva32FnParse;
        g_layout.fn_exec      = b + kRva32FnExec;
        g_layout.fn_execute   = nullptr;
        g_layout.fn_var_coerce = b + kRva32FnVarCoerce;
        g_layout.line_marker  = b + kRva32LineMarker;
        g_layout.empty_string = b + kRva32EmptyString;
    }

    g_initialized.store(true);

    if (g_layout.matched)
    {
        // Attach mode: the runtime is already up; try an immediate subclass + test.
        SubclassHiddenWindow();
        if (g_hidden && EvalSelfTest())
            g_eval_ok.store(true);
        g_init_thread = CreateThread(nullptr, 0, InitThreadProc, nullptr, 0, nullptr);
    }

    caps.eval = g_eval_ok.load();
    caps.mem_symbols = g_layout.matched;
    return true;
}

void Shutdown()
{
    g_stopping.store(true);
    if (g_dr0_active.load())
    {
        SetDr0(nullptr, false);
        g_dr0_active.store(false);
    }
    if (g_veh_handle)
    {
        RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
    if (g_init_thread)
    {
        WaitForSingleObject(g_init_thread, 1500);
        CloseHandle(g_init_thread);
        g_init_thread = nullptr;
    }
    std::lock_guard<std::mutex> lock(g_subclass_mu);
    if (g_hidden && g_orig_wndproc && IsWindow(g_hidden))
        SetWindowLongPtrW(g_hidden, GWLP_WNDPROC, (LONG_PTR)g_orig_wndproc);
    g_hidden = nullptr;
    g_orig_wndproc = nullptr;
    g_eval_ok.store(false);
    g_initialized.store(false);
}

const Layout &GetLayout() { return g_layout; }
bool IsInitialized() { return g_initialized.load(); }

json::Value Eval(const std::string &expr, bool defer)
{
    (void)defer;
    json::Value out = json::Value::Object();
    if (!g_layout.matched)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("AutoIt layout not recognised for this build"));
        return out;
    }
    if (!g_eval_ok.load())
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("AutoIt eval unavailable (runtime not ready or self-test failed)"));
        return out;
    }
    // Run eval on the window safepoint (main thread). Use the live current-line
    // context captured by the DR0 per-line breakpoint so builtin function dispatch
    // works; fall back to the script object (expressions only) when not armed.
    static std::mutex eval_mu;
    static EvalCtx sc;
    static PendingEval spe;
    std::lock_guard<std::mutex> lock(eval_mu);
    sc = EvalCtx{};
    sc.wexpr = enc::Utf8ToWide(expr);
    if (g_dr0_active.load())
        sc.exec_ctx = g_current_line.load();
    bool ran = false;
    if (g_paused.load())
    {
        // Paused: the window safepoint cannot run (the main thread is parked in the
        // VEH pause loop). Hand the eval to the pause loop via the pending slot.
        spe.ctx = &sc;
        spe.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (spe.done)
        {
            InterlockedExchangePointer(&g_pending_eval, &spe);
            ran = WaitForSingleObject(spe.done, 5000) == WAIT_OBJECT_0;
            CloseHandle(spe.done);
            spe.done = nullptr;
        }
    }
    else
    {
        ran = RunOnMainThread(EvalTask, &sc, 5000);
    }
    if (!ran)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("AutoIt main-thread safepoint timed out"));
        return out;
    }
    out.Set("ok", json::Value::Bool(sc.ok));
    if (sc.ok)
        out.Set("result", json::Value::String(sc.result));
    else
        out.Set("error", json::Value::String(sc.error.empty() ? "eval failed" : sc.error));
    return out;
}

json::Value Call(const std::string &func, const std::vector<json::Value> &args, bool defer)
{
    // Express the call as an AutoIt expression and evaluate it at the DR0 per-line
    // safepoint (live current-line context), which builtin dispatch requires.
    std::string expr = func + "(";
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (i)
            expr += ", ";
        const json::Value &a = args[i];
        if (a.IsString())
        {
            std::string esc;
            for (char ch : a.AsString())
            {
                if (ch == '"')
                    esc += "\"\"";
                else
                    esc += ch;
            }
            expr += "\"" + esc + "\"";
        }
        else if (a.IsNumber())
            expr += std::to_string(a.AsInt64(0));
        else if (a.IsBool())
            expr += a.AsBool(false) ? "True" : "False";
        else
            expr += "Null";
    }
    expr += ")";
    return Eval(expr, defer);
}

bool CollectDeferred(int64_t ticket, json::Value &out)
{
    (void)ticket;
    (void)out;
    return false; // synchronous eval only in this increment
}

json::Value RuntimeInspect(const std::string &aspect)
{
    (void)aspect;
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("runtime", json::Value::String("AutoIt v3"));
    out.Set("version", json::Value::String(g_layout.version));
    out.Set("layoutMatched", json::Value::Bool(g_layout.matched));
    out.Set("evalReady", json::Value::Bool(g_eval_ok.load()));
    out.Set("safepointOk", json::Value::Bool(g_safepoint_ok.load()));
    out.Set("dr0Active", json::Value::Bool(g_dr0_active.load()));
    out.Set("lineHits", json::Value::Int((int64_t)g_line_hits.load()));
    out.Set("watchHits", json::Value::Int((int64_t)g_watch_hits.load()));
    out.Set("paused", json::Value::Bool(g_paused.load()));
    out.Set("pausedLine", json::Value::Int((int64_t)g_paused_line.load()));
    out.Set("subclassOk", json::Value::Bool(g_hidden != nullptr));
    out.Set("imageBase", json::Value::Int((int64_t)(uintptr_t)g_layout.base));
    {
        uint64_t fa = g_fault_addr.load();
        uint64_t rva = (fa && g_layout.base && fa >= (uint64_t)(uintptr_t)g_layout.base)
                           ? fa - (uint64_t)(uintptr_t)g_layout.base : 0;
        out.Set("faultRva", json::Value::Int((int64_t)rva));
    }
    if (g_layout.g_script)
    {
        uint64_t p0 = 0, ft = 0;
        ReadScriptFields(g_layout.g_script, &p0, &ft);
        out.Set("scriptP0", json::Value::Int((int64_t)p0));
        out.Set("scriptFuncTable", json::Value::Int((int64_t)ft));
    }
    {
        uint64_t fields[8] = {};
        ReadCtxFields(g_current_line.load(), fields, 8);
        json::Value arr = json::Value::Array();
        for (int i = 0; i < 8; ++i)
            arr.items.push_back(json::Value::Int((int64_t)fields[i]));
        out.Set("ctxFields", std::move(arr));
    }
    HWND hwnd = g_layout.p_hidden_hwnd ? (HWND)*g_layout.p_hidden_hwnd : nullptr;
    out.Set("hiddenWindow", json::Value::Int((int64_t)(uintptr_t)hwnd));
    return out;
}

json::Value SymbolsList()
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(g_layout.matched));
    json::Value fns = json::Value::Array();
    if (g_layout.matched)
    {
        const char *names[] = {"Execute", "Eval", "Assign", "IsDeclared", "AdlibRegister"};
        for (const char *nm : names)
        {
            json::Value f = json::Value::Object();
            f.Set("name", json::Value::String(nm));
            f.Set("kind", json::Value::String("builtin"));
            fns.items.push_back(std::move(f));
        }
    }
    out.Set("symbols", std::move(fns));
    return out;
}

json::Value TraceControl(bool enabled, bool clear)
{
    if (clear)
    {
        g_trace_head.store(0);
        g_trace_seq.store(0);
    }
    g_trace_enabled.store(enabled);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("enabled", json::Value::Bool(enabled));
    return out;
}

json::Value TraceRead(uint64_t since_seq, size_t max_events)
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    json::Value arr = json::Value::Array();
    uint32_t head = g_trace_head.load();
    uint32_t count = head < kTraceCap ? head : kTraceCap;
    uint32_t start = head >= kTraceCap ? head % kTraceCap : 0;
    size_t emitted = 0;
    for (uint32_t i = 0; i < count && emitted < max_events; ++i)
    {
        uint32_t idx = (start + i) % kTraceCap;
        TraceEvent ev = g_trace_ring[idx];
        if (ev.seq < since_seq)
            continue;
        json::Value e = json::Value::Object();
        e.Set("seq", json::Value::Int((int64_t)ev.seq));
        e.Set("line", json::Value::Int((int64_t)ev.line));
        e.Set("kind", json::Value::Int((int64_t)ev.kind));
        arr.items.push_back(std::move(e));
        ++emitted;
    }
    out.Set("events", std::move(arr));
    out.Set("totalHits", json::Value::Int((int64_t)g_line_hits.load()));
    return out;
}

json::Value BreakpointSet(uint32_t line)
{
    std::lock_guard<std::mutex> lock(g_bp_mu);
    int id = 0;
    if (g_bp_count < 64)
    {
        g_breakpoints[g_bp_count] = line;
        id = ++g_bp_count;
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(id > 0));
    out.Set("id", json::Value::Int(id));
    out.Set("line", json::Value::Int((int64_t)line));
    return out;
}

json::Value BreakpointRemove(int id)
{
    std::lock_guard<std::mutex> lock(g_bp_mu);
    bool removed = false;
    if (id >= 1 && id <= g_bp_count)
    {
        for (int i = id - 1; i < g_bp_count - 1; ++i)
            g_breakpoints[i] = g_breakpoints[i + 1];
        --g_bp_count;
        removed = true;
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(removed));
    return out;
}

json::Value BreakpointList()
{
    std::lock_guard<std::mutex> lock(g_bp_mu);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    json::Value arr = json::Value::Array();
    for (int i = 0; i < g_bp_count; ++i)
    {
        json::Value b = json::Value::Object();
        b.Set("id", json::Value::Int(i + 1));
        b.Set("line", json::Value::Int((int64_t)g_breakpoints[i]));
        arr.items.push_back(std::move(b));
    }
    out.Set("breakpoints", std::move(arr));
    return out;
}

json::Value Pause()
{
    g_pause_requested.store(true);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    return out;
}

json::Value Continue()
{
    g_resume_requested.store(true);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    return out;
}

json::Value Step()
{
    g_step_requested.store(true);
    g_resume_requested.store(true);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    return out;
}

bool IsPaused()
{
    return g_paused.load();
}

uint32_t PausedLine()
{
    return g_paused_line.load();
}

json::Value WatchpointSet(uint64_t address, int size, const std::string &mode)
{
    std::lock_guard<std::mutex> lock(g_watch_mu);
    int slot = -1;
    for (int i = 0; i < 3; ++i)
        if (!g_watch_addr[i])
        {
            slot = i;
            break;
        }
    json::Value out = json::Value::Object();
    if (slot < 0 || !address)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("no free watchpoint slot (DR1-DR3) or bad address"));
        return out;
    }
    g_watch_addr[slot] = address;
    g_watch_size[slot] = size ? size : 8;
    g_watch_mode[slot] = mode == "readwrite" ? 3 : 1;
    bool ok = ApplyWatchRegs();
    out.Set("ok", json::Value::Bool(ok));
    out.Set("slot", json::Value::Int(slot));
    out.Set("address", json::Value::Int((int64_t)address));
    return out;
}

json::Value WatchpointRemove(int slot)
{
    std::lock_guard<std::mutex> lock(g_watch_mu);
    bool ok = false;
    if (slot >= 0 && slot < 3)
    {
        g_watch_addr[slot] = 0;
        ok = ApplyWatchRegs();
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(ok));
    return out;
}

json::Value WatchpointStatus()
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("hits", json::Value::Int((int64_t)g_watch_hits.load()));
    out.Set("lastAddress", json::Value::Int((int64_t)g_watch_last_addr.load()));
    return out;
}

} // namespace autoit
