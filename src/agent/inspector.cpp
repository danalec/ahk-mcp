// In-process runtime & symbol inspector and main-thread safepoint dispatcher.

#include "inspector.h"
#include "iat_shield.h"
#include "key_tracker.h"
#include "trampoline.h"
#include "../common/encoding.h"

#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace inspector {

namespace {

constexpr UINT WM_MCP_SAFEPOINT = WM_APP + 0x4A1;

discovery::TargetLayout g_layout;
hook::InlineHook g_status_hook;
void *g_orig_status = nullptr;

std::mutex g_wnd_mu;
HWND g_main_hwnd = nullptr;
DWORD g_main_tid = 0;
WNDPROC g_orig_wndproc = nullptr;

// Synchronized single-shot dispatch guard for main-thread execution.
// Heap-owned via shared_ptr so timeouts never leave dangling stack references or closed handles.
struct MainDispatchTask {
    enum : int { kPending = 0, kRunning = 1, kDone = 2, kCancelled = 3 };
    tracer::SafepointFn fn = nullptr;
    void *ctx = nullptr;
    std::atomic<int> state{kPending};
    HANDLE done_ev = nullptr;
    ~MainDispatchTask() {
        if (done_ev)
            CloseHandle(done_ev);
    }
};

std::mutex g_dispatch_mu;
std::shared_ptr<MainDispatchTask> g_active_task;

// Deferred ticket store (used when paused in DBGp so Hub can trigger "status")
struct DeferredSlot {
    tracer::SafepointFn fn = nullptr;
    void *ctx = nullptr;
    bool completed = false;
};
std::mutex g_ticket_mu;
int64_t g_next_ticket = 1;
std::unordered_map<int64_t, DeferredSlot> g_tickets;

void RunTaskIfPending(const std::shared_ptr<MainDispatchTask> &t)
{
    if (!t)
        return;
    int expected = MainDispatchTask::kPending;
    if (!t->state.compare_exchange_strong(expected, MainDispatchTask::kRunning, std::memory_order_acq_rel))
        return;
    if (t->fn)
        t->fn(t->ctx);
    t->state.store(MainDispatchTask::kDone, std::memory_order_release);
    if (t->done_ev)
        SetEvent(t->done_ev);
}

void MainSafepointTrampoline(void *ctx)
{
    auto *sp_holder = (std::shared_ptr<MainDispatchTask> *)ctx;
    if (!sp_holder)
        return;
    std::shared_ptr<MainDispatchTask> task = *sp_holder;
    delete sp_holder;
    RunTaskIfPending(task);
}

LRESULT CALLBACK HookedAhkWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_MCP_SAFEPOINT)
    {
        auto *sp_holder = (std::shared_ptr<MainDispatchTask> *)lParam;
        if (sp_holder)
        {
            std::shared_ptr<MainDispatchTask> task = *sp_holder;
            delete sp_holder;
            RunTaskIfPending(task);
        }
        return 1;
    }
    WNDPROC orig = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_wnd_mu);
        orig = g_orig_wndproc;
    }
    return orig ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Intercepts DBGp `status` (which always executes on the script's main thread inside ProcessCommands)
// so safepoint eval/call work even while stopped on a breakpoint!
#ifdef _WIN64
int Detour_DbgpStatus(void *rcx, void *rdx, void *r8, void *r9)
#else
int __fastcall Detour_DbgpStatus(void *ecx, void *edx, void *a1, void *a2, void *a3)
#endif
{
    tracer::PollAndRunSafepoint();

    std::shared_ptr<MainDispatchTask> active;
    {
        std::lock_guard<std::mutex> lock(g_dispatch_mu);
        active = g_active_task;
    }
    if (active)
        RunTaskIfPending(active);

    if (g_orig_status)
    {
#ifdef _WIN64
        typedef int (*StatusFn)(void *, void *, void *, void *);
        return ((StatusFn)g_orig_status)(rcx, rdx, r8, r9);
#else
        typedef int(__fastcall *StatusFn)(void *, void *, void *, void *, void *);
        return ((StatusFn)g_orig_status)(ecx, edx, a1, a2, a3);
#endif
    }
    return 0;
}

struct EnumThreadCtx {
    DWORD pid = 0;
    DWORD tid = 0;
    HWND main_hwnd = nullptr;
    DWORD main_tid = 0;
    std::vector<json::Value> *guis = nullptr;
};

BOOL CALLBACK EnumThreadWndCb(HWND hwnd, LPARAM lParam)
{
    auto *ctx = (EnumThreadCtx *)lParam;
    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, _countof(cls));

    bool is_main = (_wcsicmp(cls, L"AutoHotkey") == 0);
    if (is_main && !ctx->main_hwnd)
    {
        ctx->main_hwnd = hwnd;
        ctx->main_tid = ctx->tid;
    }

    if (ctx->guis)
    {
        wchar_t title[512]{};
        std::wstring title_w;
        if (ctx->tid == GetCurrentThreadId())
        {
            GetWindowTextW(hwnd, title, _countof(title));
            title_w = title;
        }
        else
        {
            DWORD_PTR len = 0;
            if (SendMessageTimeoutW(hwnd, WM_GETTEXT, (WPARAM)_countof(title), (LPARAM)title,
                                    SMTO_ABORTIFHUNG | SMTO_BLOCK, 20, &len))
            {
                title_w = title;
            }
            else
            {
                iat_shield::GetCachedWindowText(hwnd, title_w);
            }
        }
        RECT rc{};
        GetWindowRect(hwnd, &rc);

        json::Value w = json::Value::Object();
        char hex_hwnd[32];
        snprintf(hex_hwnd, sizeof(hex_hwnd), "0x%llX", (unsigned long long)(uintptr_t)hwnd);
        w.Set("hwnd", json::Value::String(hex_hwnd));
        w.Set("tid", json::Value::Int((int64_t)ctx->tid));
        w.Set("class", json::Value::String(enc::WideToUtf8(cls)));
        w.Set("title", json::Value::String(enc::WideToUtf8(title_w)));
        w.Set("visible", json::Value::Bool(IsWindowVisible(hwnd) != FALSE));
        w.Set("suppressedShow", json::Value::Bool(iat_shield::WasShowSuppressed(hwnd)));
        w.Set("enabled", json::Value::Bool(IsWindowEnabled(hwnd) != FALSE));
        w.Set("isMainWindow", json::Value::Bool(is_main));
        json::Value r = json::Value::Object();
        r.Set("left", json::Value::Int(rc.left));
        r.Set("top", json::Value::Int(rc.top));
        r.Set("right", json::Value::Int(rc.right));
        r.Set("bottom", json::Value::Int(rc.bottom));
        w.Set("rect", std::move(r));
        ctx->guis->push_back(std::move(w));
    }
    return TRUE;
}

void EnumerateProcessWindows(EnumThreadCtx &ctx)
{
    ctx.pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te))
    {
        do
        {
            if (te.th32OwnerProcessID == ctx.pid)
            {
                ctx.tid = te.th32ThreadID;
                EnumThreadWindows(te.th32ThreadID, EnumThreadWndCb, (LPARAM)&ctx);
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

void EnsureMainWindowSubclass()
{
    std::lock_guard<std::mutex> lock(g_wnd_mu);
    if (g_main_hwnd && IsWindow(g_main_hwnd) && g_orig_wndproc)
        return;

    EnumThreadCtx ctx;
    EnumerateProcessWindows(ctx);
    if (ctx.main_hwnd)
    {
        g_main_hwnd = ctx.main_hwnd;
        g_main_tid = ctx.main_tid;
        SetLastError(0);
        LONG_PTR prev = SetWindowLongPtrW(g_main_hwnd, GWLP_WNDPROC, (LONG_PTR)&HookedAhkWndProc);
        if (prev || GetLastError() == 0)
            g_orig_wndproc = (WNDPROC)prev;
    }
}

BYTE *ResolveScriptObj(const discovery::TargetLayout &layout)
{
    if (!layout.addr_g_script)
        return nullptr;
    BYTE *obj = (BYTE *)layout.addr_g_script;
    if (layout.g_script_is_ptr)
    {
        BYTE *deref = nullptr;
        if (!tracer::SafeReadBytes(obj, &deref, sizeof(deref)) || !deref)
            return nullptr;
        return deref;
    }
    return obj;
}

struct ParsedVar {
    std::string name;
    std::string type;
    std::string preview;
    bool is_int = false;
    int64_t int_val = 0;
    bool is_float = false;
    double float_val = 0.0;
    bool is_object = false;
    IDispatch *obj_ptr = nullptr;
};

bool TryParseVar(BYTE *v, ParsedVar &out)
{
    if (!v)
        return false;
    for (int hop = 0; hop < 4; ++hop)
    {
        BYTE vtype = 1;
        size_t type_off = (sizeof(void *) == 8) ? 0x23u : 0x17u;
        if (tracer::SafeReadBytes(v + type_off, &vtype, 1) && vtype == 0)
        {
            BYTE *alias = nullptr;
            if (!tracer::SafeReadBytes(v, &alias, sizeof(alias)) || !alias || alias == v)
                break;
            v = alias;
        }
        else
            break;
    }

    const size_t cand_names[] = {(sizeof(void *) == 8) ? 0x28u : 0x18u,
                                 (sizeof(void *) == 8) ? 0x20u : 0x14u};
    for (size_t name_off : cand_names)
    {
        wchar_t *nm = nullptr;
        if (!tracer::SafeReadBytes(v + name_off, &nm, sizeof(nm)) || !nm)
            continue;
        wchar_t nm_buf[128]{};
        if (!tracer::SafeCopyWide(nm, nm_buf, _countof(nm_buf)) || !nm_buf[0])
            continue;
        // Sanity check name chars (identifier or A_*)
        bool plausible = true;
        for (size_t i = 0; nm_buf[i]; ++i)
        {
            wchar_t c = nm_buf[i];
            if (!(iswalnum(c) || c == L'_' || c == L'@' || c == L'#' || c == L'$'))
            {
                plausible = false;
                break;
            }
        }
        if (!plausible)
            continue;

        size_t attrib_off = (sizeof(void *) == 8)
                                ? (name_off >= 0x28u ? 0x21u : 0x19u)
                                : (name_off >= 0x18u ? 0x15u : 0x11u);
        BYTE attrib = 0;
        BYTE vtype = 1;
        if (!tracer::SafeReadBytes(v + attrib_off, &attrib, 1))
            continue;
        tracer::SafeReadBytes(v + attrib_off + 2, &vtype, 1);
        if (vtype > 5)
            continue;

        out = ParsedVar{};
        out.name = enc::WideToUtf8(nm_buf);
        if (attrib & 0x40) // VAR_ATTRIB_IS_OBJECT
        {
            IDispatch *obj = nullptr;
            if (tracer::SafeReadBytes(v + 0x00, &obj, sizeof(obj)) && obj)
            {
                out.is_object = true;
                out.obj_ptr = obj;
                out.type = "Object";
                char buf[32];
                snprintf(buf, sizeof(buf), "<Object@0x%llX>", (unsigned long long)(uintptr_t)obj);
                out.preview = buf;
                return true;
            }
        }
        if (attrib & 0x10) // VAR_ATTRIB_IS_INT64
        {
            int64_t iv = 0;
            if (tracer::SafeReadBytes(v + 0x00, &iv, sizeof(iv)))
            {
                out.is_int = true;
                out.int_val = iv;
                out.type = "Integer";
                out.preview = std::to_string(iv);
                return true;
            }
        }
        if (attrib & 0x20) // VAR_ATTRIB_IS_DOUBLE
        {
            double dv = 0.0;
            if (tracer::SafeReadBytes(v + 0x00, &dv, sizeof(dv)))
            {
                out.is_float = true;
                out.float_val = dv;
                out.type = "Float";
                char buf[64];
                snprintf(buf, sizeof(buf), "%.15g", dv);
                out.preview = buf;
                return true;
            }
        }
        wchar_t *ch = nullptr;
        if (tracer::SafeReadBytes(v + 0x08, &ch, sizeof(ch)) && ch)
        {
            wchar_t tmp[512]{};
            if (tracer::SafeCopyWide(ch, tmp, _countof(tmp)))
            {
                out.type = "String";
                out.preview = enc::WideToUtf8(tmp);
                return true;
            }
        }
        out.type = (attrib & 0x02) ? "Unset" : "String";
        return true;
    }
    return false;
}

void CollectScriptVars(const discovery::TargetLayout &layout, std::vector<ParsedVar> &out)
{
    BYTE *script_obj = ResolveScriptObj(layout);
    if (!script_obj)
        return;

    std::unordered_set<std::string> seen;
    const size_t scan_lo = (sizeof(void *) == 8) ? 0x38u : 0x20u;
    const size_t scan_hi = (sizeof(void *) == 8) ? 0x480u : 0x280u;
    const size_t step = sizeof(void *);

    for (size_t off = scan_lo; off <= scan_hi; off += step)
    {
        BYTE **items = nullptr;
        int count = 0;
        if (!tracer::SafeReadBytes(script_obj + off, &items, sizeof(items)) || !items)
            continue;
        if (!tracer::SafeReadBytes(script_obj + off + sizeof(void *), &count, sizeof(count)))
            continue;
        if (count <= 0 || count > 10000)
            continue;
        bool list_ok = false;
        for (int p = 0; p < count && p < 8 && !list_ok; ++p)
        {
            BYTE *probe_v = nullptr;
            if (!tracer::SafeReadBytes(items + p, &probe_v, sizeof(probe_v)) || !probe_v)
                continue;
            ParsedVar probe;
            if (TryParseVar(probe_v, probe))
                list_ok = true;
        }
        if (!list_ok)
            continue;
        for (int idx = 0; idx < count && idx < 1024; ++idx)
        {
            BYTE *vp = nullptr;
            if (!tracer::SafeReadBytes(items + idx, &vp, sizeof(vp)))
                break;
            ParsedVar pv;
            if (TryParseVar(vp, pv))
            {
                std::string low = enc::ToLowerAscii(pv.name);
                if (seen.insert(low).second)
                    out.push_back(std::move(pv));
            }
        }
    }
}

struct ParsedFunc {
    std::string name;
    int min_params = 0;
    int max_params = 0;
    bool is_variadic = false;
    IDispatch *disp = nullptr;
};

void CollectScriptFuncs(const discovery::TargetLayout &layout, std::vector<ParsedFunc> &out)
{
    BYTE *script_obj = ResolveScriptObj(layout);
    if (!script_obj)
        return;

    std::unordered_set<std::string> seen;
    const size_t scan_lo = 0x08u;
    const size_t scan_hi = (sizeof(void *) == 8) ? 0x200u : 0x160u;
    const size_t ptr_sz = sizeof(void *);

    for (size_t off = scan_lo; off <= scan_hi; off += ptr_sz)
    {
        BYTE **items = nullptr;
        int count = 0;
        int count_max = 0;
        if (!tracer::SafeReadBytes(script_obj + off, &items, sizeof(items)) || !items)
            continue;
        if (!tracer::SafeReadBytes(script_obj + off + ptr_sz, &count, sizeof(count)))
            continue;
        if (!tracer::SafeReadBytes(script_obj + off + ptr_sz + 4, &count_max, sizeof(count_max)))
            continue;
        if (count <= 0 || count > 4096 || count_max < count || count_max > 65536)
            continue;

        // Check if items[0] looks like a Func* (has vtable + mName ptr + sensible min/max params)
        BYTE *f0 = nullptr;
        if (!tracer::SafeReadBytes(items, &f0, sizeof(f0)) || !f0)
            continue;

        // Candidate mName offsets inside Func (v1 vs v2.1):
        const size_t name_offs[] = {(ptr_sz == 8) ? 0x18u : 0x0Cu,
                                    (ptr_sz == 8) ? 0x10u : 0x08u,
                                    (ptr_sz == 8) ? 0x20u : 0x10u};
        size_t matched_off = 0;
        for (size_t noff : name_offs)
        {
            wchar_t *fnm = nullptr;
            if (!tracer::SafeReadBytes(f0 + noff, &fnm, sizeof(fnm)) || !fnm)
                continue;
            wchar_t buf[128]{};
            if (!tracer::SafeCopyWide(fnm, buf, _countof(buf)) || !buf[0])
                continue;
            if (iswalpha(buf[0]) || buf[0] == L'_')
            {
                matched_off = noff;
                break;
            }
        }
        if (!matched_off)
            continue;

        for (int i = 0; i < count && i < 1024; ++i)
        {
            BYTE *fp = nullptr;
            if (!tracer::SafeReadBytes(items + i, &fp, sizeof(fp)) || !fp)
                continue;
            wchar_t *fnm = nullptr;
            if (!tracer::SafeReadBytes(fp + matched_off, &fnm, sizeof(fnm)) || !fnm)
                continue;
            wchar_t buf[128]{};
            if (!tracer::SafeCopyWide(fnm, buf, _countof(buf)) || !buf[0])
                continue;
            if (!(iswalpha(buf[0]) || buf[0] == L'_'))
                continue;

            int pmax = 0, pmin = 0;
            BYTE variadic = 0;
            tracer::SafeReadBytes(fp + matched_off + ptr_sz, &pmax, sizeof(pmax));
            tracer::SafeReadBytes(fp + matched_off + ptr_sz + 4, &pmin, sizeof(pmin));
            tracer::SafeReadBytes(fp + matched_off + ptr_sz + 8, &variadic, 1);
            if (pmax < 0 || pmax > 255 || pmin < 0 || pmin > pmax)
            {
                pmax = 0;
                pmin = 0;
            }

            ParsedFunc pf;
            pf.name = enc::WideToUtf8(buf);
            pf.max_params = pmax;
            pf.min_params = pmin;
            pf.is_variadic = (variadic != 0);
            pf.disp = (IDispatch *)(void *)fp;
            std::string low = enc::ToLowerAscii(pf.name);
            if (seen.insert(low).second)
                out.push_back(std::move(pf));
        }
    }
}

} // namespace

bool Initialize(const discovery::TargetLayout &layout)
{
    g_layout = layout;
    auto it = layout.dbgp_commands.find("status");
    if (it != layout.dbgp_commands.end() && it->second)
        hook::Install(it->second, (void *)&Detour_DbgpStatus, &g_orig_status, g_status_hook);
    EnsureMainWindowSubclass();
    return true;
}

void Shutdown()
{
    if (g_status_hook.active)
        hook::Remove(g_status_hook);

    std::lock_guard<std::mutex> lock(g_wnd_mu);
    if (g_main_hwnd && g_orig_wndproc && IsWindow(g_main_hwnd))
    {
        SetWindowLongPtrW(g_main_hwnd, GWLP_WNDPROC, (LONG_PTR)g_orig_wndproc);
    }
    g_orig_wndproc = nullptr;
    g_main_hwnd = nullptr;
}

HWND FindMainWindow(DWORD *out_main_tid)
{
    EnsureMainWindowSubclass();
    std::lock_guard<std::mutex> lock(g_wnd_mu);
    if (out_main_tid)
        *out_main_tid = g_main_tid;
    return g_main_hwnd;
}

bool RunOnMainThread(tracer::SafepointFn fn, void *ctx, DWORD timeout_ms)
{
    if (!fn)
        return false;

    DWORD main_tid = 0;
    HWND hwnd = FindMainWindow(&main_tid);
    if (main_tid != 0 && GetCurrentThreadId() == main_tid)
    {
        fn(ctx);
        return true;
    }

    auto task = std::make_shared<MainDispatchTask>();
    task->fn = fn;
    task->ctx = ctx;
    task->done_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    {
        std::lock_guard<std::mutex> lock(g_dispatch_mu);
        g_active_task = task;
    }

    bool done = false;
    // 1. If the window belongs to main thread and pumps messages, try SendMessageTimeoutW
    if (hwnd && IsWindow(hwnd))
    {
        auto *wnd_holder = new std::shared_ptr<MainDispatchTask>(task);
        DWORD_PTR res = 0;
        if (!SendMessageTimeoutW(hwnd, WM_MCP_SAFEPOINT, 0, (LPARAM)wnd_holder,
                                 SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                 timeout_ms < 250 ? timeout_ms : 250, &res))
        {
            // Note: queued message (if SMTO timed out) may still arrive later; HookedAhkWndProc
            // takes ownership and deletes wnd_holder, seeing kCancelled and no-oping safely.
        }
        done = (task->state.load(std::memory_order_acquire) == MainDispatchTask::kDone);
    }

    // 2. Otherwise dispatch via PreExecLine safepoint (when script is executing code)
    if (!done)
    {
        auto *sp_holder = new std::shared_ptr<MainDispatchTask>(task);
        if (!tracer::RequestSafepoint(MainSafepointTrampoline, sp_holder, timeout_ms))
        {
            int expected = MainDispatchTask::kPending;
            if (task->state.compare_exchange_strong(expected, MainDispatchTask::kCancelled, std::memory_order_acq_rel))
            {
                // Safepoint cancelled before claiming; wait briefly or let MainSafepointTrampoline delete if fired later
            }
            else if (task->state.load(std::memory_order_acquire) == MainDispatchTask::kRunning && task->done_ev)
            {
                WaitForSingleObject(task->done_ev, 500);
            }
        }
        done = (task->state.load(std::memory_order_acquire) == MainDispatchTask::kDone);
    }

    // Cancel if still pending so any late WndProc/Status delivery cannot touch expired caller `ctx`
    if (!done)
    {
        int expected = MainDispatchTask::kPending;
        task->state.compare_exchange_strong(expected, MainDispatchTask::kCancelled, std::memory_order_acq_rel);
        if (task->state.load(std::memory_order_acquire) == MainDispatchTask::kRunning && task->done_ev)
            WaitForSingleObject(task->done_ev, 500);
        done = (task->state.load(std::memory_order_acquire) == MainDispatchTask::kDone);
    }

    {
        std::lock_guard<std::mutex> lock(g_dispatch_mu);
        if (g_active_task == task)
            g_active_task.reset();
    }
    return done;
}

namespace {
void DeferredTicketRunner(void *p)
{
    int64_t tid = (int64_t)(intptr_t)p;
    tracer::SafepointFn f = nullptr;
    void *c = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ticket_mu);
        auto it = g_tickets.find(tid);
        if (it == g_tickets.end() || it->second.completed)
            return;
        f = it->second.fn;
        c = it->second.ctx;
    }
    if (f)
        f(c);
    {
        std::lock_guard<std::mutex> lk(g_ticket_mu);
        auto it = g_tickets.find(tid);
        if (it != g_tickets.end())
            it->second.completed = true;
    }
}
} // namespace

int64_t AllocateSafepointTicket()
{
    std::lock_guard<std::mutex> lock(g_ticket_mu);
    int64_t id = g_next_ticket++;
    g_tickets[id] = DeferredSlot{nullptr, nullptr, false};
    return id;
}

void EnqueueAllocatedSafepoint(int64_t id, tracer::SafepointFn fn, void *ctx)
{
    {
        std::lock_guard<std::mutex> lock(g_ticket_mu);
        auto it = g_tickets.find(id);
        if (it == g_tickets.end())
            return;
        it->second.fn = fn;
        it->second.ctx = ctx;
    }
    tracer::QueueAsyncSafepoint(DeferredTicketRunner, (void *)(intptr_t)id);
}

int64_t QueueDeferredSafepoint(tracer::SafepointFn fn, void *ctx)
{
    int64_t id = AllocateSafepointTicket();
    EnqueueAllocatedSafepoint(id, fn, ctx);
    return id;
}

bool TryCollectDeferredSafepoint(int64_t ticket, json::Value &)
{
    std::lock_guard<std::mutex> lock(g_ticket_mu);
    auto it = g_tickets.find(ticket);
    if (it == g_tickets.end())
        return false;
    bool done = it->second.completed;
    if (done)
        g_tickets.erase(it);
    return done;
}

json::Value LiveAttachConnect(uint16_t port)
{
    json::Value out = json::Value::Object();
    if (port == 0)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("port must be nonzero"));
        return out;
    }

    HWND hwnd = nullptr;
    for (int i = 0; i < 20; ++i)
    {
        hwnd = FindMainWindow();
        if (hwnd)
            break;
        Sleep(25);
    }
    if (!hwnd)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("target AutoHotkey main window not found"));
        return out;
    }

    UINT msg = RegisterWindowMessageW(L"AHK_ATTACH_DEBUGGER");
    // WPARAM = 127.0.0.1 in network byte order (0x0100007F), LPARAM = TCP port
    BOOL posted = PostMessageW(hwnd, msg, (WPARAM)0x0100007Fu, (LPARAM)port);
    out.Set("ok", json::Value::Bool(posted != FALSE));
    out.Set("method", json::Value::String("AHK_ATTACH_DEBUGGER"));
    if (!posted)
        out.Set("error", json::Value::String("PostMessageW(AHK_ATTACH_DEBUGGER) failed"));
    return out;
}

json::Value EnumerateSymbols(const discovery::TargetLayout &layout)
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));

    std::vector<std::string> files = tracer::GetAllSourceFiles();
    json::Value files_arr = json::Value::Array();
    for (const auto &f : files)
        files_arr.Push(json::Value::String(f));
    out.Set("files", std::move(files_arr));

    std::vector<ParsedVar> vars;
    CollectScriptVars(layout, vars);

    std::vector<ParsedFunc> funcs;
    CollectScriptFuncs(layout, funcs);
    std::unordered_set<std::string> func_names;
    json::Value funcs_arr = json::Value::Array();
    for (const auto &pf : funcs)
    {
        func_names.insert(enc::ToLowerAscii(pf.name));
        json::Value fo = json::Value::Object();
        fo.Set("name", json::Value::String(pf.name));
        fo.Set("minParams", json::Value::Int(pf.min_params));
        fo.Set("maxParams", json::Value::Int(pf.max_params));
        fo.Set("isVariadic", json::Value::Bool(pf.is_variadic));
        fo.Set("source", json::Value::String("mFuncs"));
        funcs_arr.Push(std::move(fo));
    }

    json::Value vars_arr = json::Value::Array();
    for (const auto &pv : vars)
    {
        if (pv.is_object && func_names.find(enc::ToLowerAscii(pv.name)) == func_names.end())
        {
            // AHK v2+ functions/classes are stored as global objects in ScriptModule::mVars;
            // keep in globals too, and surface callable user/built-in funcs if identifiable.
        }
        json::Value vo = json::Value::Object();
        vo.Set("name", json::Value::String(pv.name));
        vo.Set("type", json::Value::String(pv.type));
        vo.Set("value", json::Value::String(pv.preview));
        vars_arr.Push(std::move(vo));
    }

    json::Value prof = tracer::GetProfileJson();
    if (const json::Value *cov = prof.find("coveredLinesByFile"))
        out.Set("executedLinesByFile", *cov);

    out.Set("functions", std::move(funcs_arr));
    out.Set("globals", std::move(vars_arr));
    return out;
}

json::Value InspectRuntime(const discovery::TargetLayout &layout,
                           const std::string &aspect_in,
                           const std::vector<json::Value> &dialogs)
{
    std::string aspect = aspect_in.empty() ? "all" : enc::ToLowerAscii(aspect_in);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("aspect", json::Value::String(aspect));

    DWORD main_tid = 0;
    FindMainWindow(&main_tid);

    if (aspect == "all" || aspect == "threads" || aspect == "guis" || aspect == "messages")
    {
        EnumThreadCtx wctx;
        std::vector<json::Value> guis_vec;
        wctx.guis = &guis_vec;
        EnumerateProcessWindows(wctx);

        if (aspect == "all" || aspect == "guis")
        {
            json::Value guis = json::Value::Array();
            guis.items = std::move(guis_vec);
            out.Set("guis", std::move(guis));
        }

        if (aspect == "all" || aspect == "threads")
        {
            json::Value threads_arr = json::Value::Array();
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap != INVALID_HANDLE_VALUE)
            {
                DWORD pid = GetCurrentProcessId();
                THREADENTRY32 te{};
                te.dwSize = sizeof(te);
                if (Thread32First(snap, &te))
                {
                    do
                    {
                        if (te.th32OwnerProcessID != pid)
                            continue;
                        json::Value to = json::Value::Object();
                        to.Set("tid", json::Value::Int((int64_t)te.th32ThreadID));
                        to.Set("priority", json::Value::Int((int64_t)te.tpBasePri));
                        to.Set("isMainAhkThread", json::Value::Bool(main_tid && te.th32ThreadID == main_tid));
                        threads_arr.Push(std::move(to));
                    } while (Thread32Next(snap, &te));
                }
                CloseHandle(snap);
            }
            uint32_t fidx = 0, lnum = 0;
            uint16_t depth = 0;
            tracer::GetCurrentLocation(fidx, lnum, depth);
            json::Value cur = json::Value::Object();
            cur.Set("fileIndex", json::Value::Int((int64_t)fidx));
            cur.Set("file", json::Value::String(tracer::GetSourceFilePath(fidx)));
            cur.Set("line", json::Value::Int((int64_t)lnum));
            cur.Set("ahkStackDepth", json::Value::Int((int64_t)depth));
            out.Set("currentLocation", std::move(cur));
            out.Set("osThreads", std::move(threads_arr));
        }

        if (aspect == "all" || aspect == "messages")
        {
            json::Value msg = json::Value::Object();
            char hex_hwnd[32];
            snprintf(hex_hwnd, sizeof(hex_hwnd), "0x%llX", (unsigned long long)(uintptr_t)wctx.main_hwnd);
            msg.Set("mainWindowHwnd", json::Value::String(hex_hwnd));
            msg.Set("mainThreadId", json::Value::Int((int64_t)wctx.main_tid));
            msg.Set("attachMsgId", json::Value::Int((int64_t)RegisterWindowMessageW(L"AHK_ATTACH_DEBUGGER")));
            msg.Set("safepointHooked", json::Value::Bool(g_orig_wndproc != nullptr));
            out.Set("messages", std::move(msg));
        }
    }

    if (aspect == "all" || aspect == "list_lines")
    {
        json::Value tr = tracer::ReadTraceJson(0, 100, std::string(), 1);
        if (const json::Value *evs = tr.find("events"))
            out.Set("listLines", *evs);
    }

    if (aspect == "all" || aspect == "timers")
    {
        json::Value timers_arr = json::Value::Array();
        BYTE *script_obj = ResolveScriptObj(layout);
        if (script_obj)
        {
            // Script::mFirstTimer is paired with mLastTimer + UINT mTimerCount
            // Scan high Script offsets cautiously for mFirstTimer linked list
            for (size_t off = (sizeof(void *) == 8 ? 0x180 : 0x100);
                 off <= (sizeof(void *) == 8 ? 0x400 : 0x260);
                 off += sizeof(void *))
            {
                UINT cnt = 0, en_cnt = 0;
                if (tracer::SafeReadBytes(script_obj + off + sizeof(void *) * 2, &cnt, sizeof(cnt)) &&
                    tracer::SafeReadBytes(script_obj + off + sizeof(void *) * 2 + 4, &en_cnt, sizeof(en_cnt)) &&
                    cnt > 0 && cnt < 256 && en_cnt <= cnt)
                {
                    out.Set("timerCount", json::Value::Int((int64_t)cnt));
                    out.Set("timerEnabledCount", json::Value::Int((int64_t)en_cnt));
                    break;
                }
            }
        }
        out.Set("timers", std::move(timers_arr));
    }

    if (aspect == "all" || aspect == "hotkeys")
    {
        json::Value hk = key_tracker::ListHotkeysJson();
        json::Value hl = key_tracker::ListHooksJson();
        if (const json::Value *arr = hk.find("hotkeys"))
            out.Set("hotkeys", *arr);
        else
            out.Set("hotkeys", json::Value::Array());
        if (const json::Value *ha = hl.find("hooks"))
            out.Set("hooks", *ha);
        if (const json::Value *cf = hk.find("conflicts"))
            out.Set("hotkeyConflicts", *cf);
    }

    if (aspect == "all" || aspect == "key_history")
    {
        json::Value kh = key_tracker::ReadHistoryJson(0, 100, std::string(), std::string());
        if (const json::Value *evs = kh.find("events"))
            out.Set("keyHistory", *evs);
        else
            out.Set("keyHistory", json::Value::Array());
    }

    if (aspect == "all" || aspect == "dialogs")
    {
        json::Value dlgs = json::Value::Array();
        dlgs.items = dialogs;
        out.Set("dialogs", std::move(dlgs));
    }

    return out;
}

struct EnumChildCtrlCtx {
    DWORD owner_tid = 0;
    std::vector<json::Value> *controls = nullptr;
};

BOOL CALLBACK EnumChildCtrlCb(HWND child, LPARAM lParam)
{
    auto *cctx = (EnumChildCtrlCtx *)lParam;
    if (!cctx || !cctx->controls)
        return FALSE;

    wchar_t cls[128]{};
    GetClassNameW(child, cls, _countof(cls));

    wchar_t text[1024]{};
    std::wstring text_w;
    if (cctx->owner_tid == GetCurrentThreadId())
    {
        GetWindowTextW(child, text, _countof(text));
        text_w = text;
    }
    else
    {
        DWORD_PTR copied = 0;
        if (SendMessageTimeoutW(child, WM_GETTEXT, (WPARAM)_countof(text), (LPARAM)text,
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 20, &copied))
        {
            text_w = text;
        }
        else
        {
            iat_shield::GetCachedWindowText(child, text_w);
        }
    }

    RECT rc{};
    GetWindowRect(child, &rc);

    char hex_hwnd[32];
    snprintf(hex_hwnd, sizeof(hex_hwnd), "0x%llX", (unsigned long long)(uintptr_t)child);

    json::Value ctrl = json::Value::Object();
    ctrl.Set("hwnd", json::Value::String(hex_hwnd));
    ctrl.Set("ctrlId", json::Value::Int((int64_t)GetDlgCtrlID(child)));
    ctrl.Set("class", json::Value::String(enc::WideToUtf8(cls)));
    ctrl.Set("text", json::Value::String(enc::WideToUtf8(text_w)));
    ctrl.Set("visible", json::Value::Bool(IsWindowVisible(child) != FALSE));
    ctrl.Set("enabled", json::Value::Bool(IsWindowEnabled(child) != FALSE));
    json::Value r = json::Value::Object();
    r.Set("left", json::Value::Int(rc.left));
    r.Set("top", json::Value::Int(rc.top));
    r.Set("right", json::Value::Int(rc.right));
    r.Set("bottom", json::Value::Int(rc.bottom));
    ctrl.Set("rect", std::move(r));
    cctx->controls->push_back(std::move(ctrl));
    return TRUE;
}

json::Value InspectGuiWindows(HWND filter_hwnd,
                              bool include_controls,
                              const std::vector<json::Value> &dialogs)
{
    EnumThreadCtx wctx;
    std::vector<json::Value> guis_vec;
    wctx.guis = &guis_vec;
    EnumerateProcessWindows(wctx);

    char filter_hex[32]{};
    if (filter_hwnd)
        snprintf(filter_hex, sizeof(filter_hex), "0x%llX", (unsigned long long)(uintptr_t)filter_hwnd);

    json::Value windows = json::Value::Array();
    for (auto &w : guis_vec)
    {
        const json::Value *hwv = w.find("hwnd");
        std::string hw_str = hwv ? hwv->AsString() : std::string();
        if (filter_hwnd && hw_str != filter_hex)
            continue;
        if (include_controls && !hw_str.empty())
        {
            HWND h = (HWND)(uintptr_t)strtoull(hw_str.c_str(), nullptr, 0);
            DWORD tid = (DWORD)(w.find("tid") ? w.find("tid")->AsInt64(0) : 0);
            std::vector<json::Value> ctrls_vec;
            EnumChildCtrlCtx cctx;
            cctx.owner_tid = tid;
            cctx.controls = &ctrls_vec;
            if (h && IsWindow(h))
                EnumChildWindows(h, EnumChildCtrlCb, (LPARAM)&cctx);
            json::Value ctrls = json::Value::Array();
            ctrls.items = std::move(ctrls_vec);
            w.Set("controls", std::move(ctrls));
        }
        windows.Push(std::move(w));
    }

    json::Value dlgs = json::Value::Array();
    dlgs.items = dialogs;

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("renderGui", json::Value::Bool(iat_shield::GetRenderGui()));
    out.Set("suppressDialogs", json::Value::Bool(iat_shield::GetSuppressAll()));
    out.Set("windows", std::move(windows));
    out.Set("dialogs", std::move(dlgs));
    return out;
}

IDispatch *FindCallableByName(const discovery::TargetLayout &layout, const std::string &name)
{
    std::string low = enc::ToLowerAscii(name);
    std::vector<ParsedVar> vars;
    CollectScriptVars(layout, vars);
    for (const auto &pv : vars)
    {
        if (pv.is_object && pv.obj_ptr && enc::ToLowerAscii(pv.name) == low)
            return pv.obj_ptr;
    }

    std::vector<ParsedFunc> funcs;
    CollectScriptFuncs(layout, funcs);
    for (const auto &pf : funcs)
    {
        if (pf.disp && enc::ToLowerAscii(pf.name) == low)
            return pf.disp;
    }
    return nullptr;
}

bool ReadVariableValue(const discovery::TargetLayout &layout, const std::string &name,
                       json::Value &out_val)
{
    IDispatch *unused = nullptr;
    return ReadVariableOrObject(layout, name, out_val, unused);
}

bool ReadVariableOrObject(const discovery::TargetLayout &layout, const std::string &name,
                          json::Value &out_val, IDispatch *&out_disp)
{
    out_disp = nullptr;
    std::string low = enc::ToLowerAscii(name);
    std::vector<ParsedVar> vars;
    CollectScriptVars(layout, vars);
    for (const auto &pv : vars)
    {
        if (enc::ToLowerAscii(pv.name) == low)
        {
            if (pv.is_int)
                out_val = json::Value::Int(pv.int_val);
            else if (pv.is_float)
                out_val = json::Value::Double(pv.float_val);
            else
                out_val = json::Value::String(pv.preview);
            if (pv.is_object && pv.obj_ptr)
                out_disp = pv.obj_ptr;
            return true;
        }
    }
    return false;
}

json::Value ReadMemory(uint64_t address, size_t size, const std::string &format)
{
    json::Value out = json::Value::Object();
    if (address < 0x10000ULL)
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("address must be >= 0x10000"));
        return out;
    }
    if (size == 0)
        size = 64;
    if (size > 65536)
        size = 65536;

    const void *ptr = (const void *)(uintptr_t)address;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("memory region is not committed/readable"));
        return out;
    }

    std::vector<uint8_t> buf(size, 0);
    if (!tracer::SafeReadBytes(ptr, buf.data(), size))
    {
        out.Set("ok", json::Value::Bool(false));
        out.Set("error", json::Value::String("memory read faulted at requested address"));
        return out;
    }

    static const char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(size * 2);
    for (uint8_t b : buf)
    {
        hex.push_back(kHex[(b >> 4) & 0xF]);
        hex.push_back(kHex[b & 0xF]);
    }

    auto fmt_hex = [](uint64_t v) -> std::string {
        char b[32];
        snprintf(b, sizeof(b), "0x%llX", (unsigned long long)v);
        return b;
    };

    out.Set("ok", json::Value::Bool(true));
    out.Set("address", json::Value::String(fmt_hex(address)));
    out.Set("size", json::Value::Int((int64_t)size));
    out.Set("hex", json::Value::String(hex));
    out.Set("regionBase", json::Value::String(fmt_hex((uint64_t)(uintptr_t)mbi.BaseAddress)));
    out.Set("regionSize", json::Value::Int((int64_t)mbi.RegionSize));
    out.Set("protect", json::Value::String(fmt_hex((uint64_t)mbi.Protect)));

    std::string fl = enc::ToLowerAscii(format);
    if (fl == "ascii")
    {
        std::string asc;
        asc.reserve(size);
        for (uint8_t b : buf)
            asc.push_back((b >= 0x20 && b < 0x7F) ? (char)b : '.');
        out.Set("ascii", json::Value::String(asc));
    }
    else if (fl == "utf16" && size >= 2)
    {
        std::wstring ws;
        size_t wcnt = size / 2;
        ws.reserve(wcnt);
        for (size_t i = 0; i < wcnt; ++i)
        {
            wchar_t wc = (wchar_t)(buf[i * 2] | ((uint16_t)buf[i * 2 + 1] << 8));
            if (wc == 0)
                break;
            ws.push_back(wc);
        }
        out.Set("utf16", json::Value::String(enc::WideToUtf8(ws)));
    }
    else if (fl == "u32" && size >= 4)
    {
        json::Value arr = json::Value::Array();
        for (size_t i = 0; i + 4 <= size; i += 4)
        {
            uint32_t v = 0;
            memcpy(&v, buf.data() + i, 4);
            arr.Push(json::Value::Int((int64_t)v));
        }
        out.Set("u32", std::move(arr));
    }
    else if (fl == "u64" && size >= 8)
    {
        json::Value arr = json::Value::Array();
        for (size_t i = 0; i + 8 <= size; i += 8)
        {
            uint64_t v = 0;
            memcpy(&v, buf.data() + i, 8);
            arr.Push(json::Value::String(fmt_hex(v)));
        }
        out.Set("u64", std::move(arr));
    }
    return out;
}

json::Value ListModules(const discovery::TargetLayout &layout)
{
    auto fmt_hex = [](uint64_t v) -> std::string {
        char b[32];
        snprintf(b, sizeof(b), "0x%llX", (unsigned long long)v);
        return b;
    };

    json::Value mods = json::Value::Array();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE)
    {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me))
        {
            do
            {
                json::Value m = json::Value::Object();
                m.Set("name", json::Value::String(enc::WideToUtf8(me.szModule)));
                m.Set("path", json::Value::String(enc::WideToUtf8(me.szExePath)));
                m.Set("base", json::Value::String(fmt_hex((uint64_t)(uintptr_t)me.modBaseAddr)));
                m.Set("size", json::Value::Int((int64_t)me.modBaseSize));
                mods.Push(std::move(m));
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }

    uintptr_t base = (uintptr_t)layout.module_base;
    auto add_sym = [&](json::Value &obj, const char *k, const void *ptr) {
        if (!ptr) return;
        uintptr_t va = (uintptr_t)ptr;
        json::Value s = json::Value::Object();
        s.Set("address", json::Value::String(fmt_hex((uint64_t)va)));
        if (base && va >= base)
            s.Set("rva", json::Value::String(fmt_hex((uint64_t)(va - base))));
        obj.Set(k, std::move(s));
    };

    json::Value lay = json::Value::Object();
    lay.Set("moduleBase", json::Value::String(fmt_hex((uint64_t)base)));
    lay.Set("bits", json::Value::Int(layout.bits));
    lay.Set("profileMatched", json::Value::Bool(layout.profile_matched));
    if (!layout.profile_name.empty())
        lay.Set("profileName", json::Value::String(layout.profile_name));
    add_sym(lay, "preExecLine", layout.fn_pre_exec_line);
    add_sym(lay, "enterBreakState", layout.fn_enter_break_state);
    add_sym(lay, "leaveFunction", layout.fn_leave_function);
    add_sym(lay, "preThrow", layout.fn_pre_throw);
    add_sym(lay, "connect", layout.fn_connect);
    add_sym(lay, "g_script", layout.addr_g_script);
    add_sym(lay, "mSocket", layout.addr_m_socket);
    add_sym(lay, "mCurrLine", layout.addr_m_curr_line);
    add_sym(lay, "sSourceFile", layout.addr_s_source_file);

    json::Value cmds = json::Value::Object();
    for (const auto &kv : layout.dbgp_commands)
        add_sym(cmds, kv.first.c_str(), kv.second);
    if (!cmds.members.empty())
        lay.Set("dbgpCommands", std::move(cmds));

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("modules", std::move(mods));
    out.Set("discoveredLayout", std::move(lay));
    return out;
}

} // namespace inspector
