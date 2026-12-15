// Keysharp in-process backend. See keysharp.h for the contract and the verified
// hosting recipe. The native side owns a framed pipe server; the managed bridge
// (keysharp-bridge/Bridge.cs) connects back once Script.TheScript exists and
// serves ping/inspect/symbols. Eval/call are an explicit, reported gap.

#include "keysharp.h"
#include "trampoline.h"
#include "iat_shield.h"

#include "../common/encoding.h"

#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

namespace keysharp {

namespace {

// hostfxr contract (hostfxr.h). Status 1 is Success_HostAlreadyInitialized and
// 2 Success_DifferentRuntimeProperties; both yield a usable context.
typedef int32_t (*hostfxr_init_fn)(const wchar_t *, const void *, void **);
typedef int32_t (*hostfxr_delegate_fn)(void *, int32_t, void **);
typedef int32_t (*load_assembly_fn)(const wchar_t *, const wchar_t *, const wchar_t *,
                                    const wchar_t *, void *, void **);
typedef int32_t (*bridge_entry_fn)(const wchar_t *);
constexpr int32_t HDT_LOAD_ASSEMBLY_AND_GET_FUNCTION_POINTER = 5;

constexpr wchar_t kBridgeDll[] = L"ahk-mcp-keysharp-bridge.dll";
constexpr wchar_t kBridgeType[] = L"AkhMcp.KeysharpBridge.Entry, ahk-mcp-keysharp-bridge";
constexpr wchar_t kBridgeMethod[] = L"Bootstrap";
constexpr wchar_t kBridgeDelegate[] = L"AkhMcp.KeysharpBridge.NativeEntry, ahk-mcp-keysharp-bridge";

Layout g_layout;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_stopping{false};

HANDLE g_bridge_pipe = INVALID_HANDLE_VALUE;  // server end; the bridge is the client
std::wstring g_pipe_name;
HANDLE g_init_thread = nullptr;
std::mutex g_rpc_mu;

std::wstring SelfDir()
{
    HMODULE mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&Initialize, &mod);
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(mod, buf, (DWORD)_countof(buf));
    std::wstring p(buf, (size_t)n);
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

std::wstring ExePath()
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)_countof(buf));
    return std::wstring(buf, (size_t)n);
}

// Load the bridge assembly into the running CLR and call Bootstrap(pipeName).
bool StartBridge(std::string &err)
{
    HMODULE hostfxr = GetModuleHandleW(L"hostfxr.dll");
    if (!hostfxr)
    {
        err = "hostfxr.dll not loaded (target is not a .NET process)";
        return false;
    }
    auto init = (hostfxr_init_fn)GetProcAddress(hostfxr, "hostfxr_initialize_for_runtime_config");
    auto get_delegate = (hostfxr_delegate_fn)GetProcAddress(hostfxr, "hostfxr_get_runtime_delegate");
    if (!init || !get_delegate)
    {
        err = "hostfxr hosting entry points missing";
        return false;
    }
    std::wstring exe = ExePath();
    std::wstring config = exe.substr(0, exe.size() - 4) + L".runtimeconfig.json";
    void *ctx = nullptr;
    int32_t rc = init(config.c_str(), nullptr, &ctx);
    if ((rc != 0 && rc != 1 && rc != 2) || !ctx)
    {
        err = "hostfxr_initialize_for_runtime_config failed (rc=" + std::to_string(rc) + ")";
        return false;
    }
    void *loader = nullptr;
    rc = get_delegate(ctx, HDT_LOAD_ASSEMBLY_AND_GET_FUNCTION_POINTER, &loader);
    if (rc != 0 || !loader)
    {
        err = "hostfxr_get_runtime_delegate(load_assembly) failed (rc=" + std::to_string(rc) + ")";
        return false;
    }
    std::wstring bridge = SelfDir() + L"\\" + kBridgeDll;
    if (GetFileAttributesW(bridge.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        err = "bridge DLL not found beside the agent: " + enc::WideToUtf8(bridge);
        return false;
    }
    void *entry = nullptr;
    rc = ((load_assembly_fn)loader)(bridge.c_str(), kBridgeType, kBridgeMethod,
                                    kBridgeDelegate, nullptr, &entry);
    if (rc != 0 || !entry)
    {
        err = "load_assembly_and_get_function_pointer failed (rc=" + std::to_string(rc) + ")";
        return false;
    }
    int32_t ret = ((bridge_entry_fn)entry)(g_pipe_name.c_str());
    if (ret != 0)
    {
        err = "bridge Bootstrap returned " + std::to_string(ret);
        return false;
    }
    return true;
}

// One framed JSON round-trip to the bridge. Caller holds no locks.
bool BridgeRpc(const json::Value &req, json::Value &out, DWORD timeout_ms)
{
    std::lock_guard<std::mutex> lock(g_rpc_mu);
    if (g_bridge_pipe == INVALID_HANDLE_VALUE)
        return false;
    if (!ipc::WritePipeFrame(g_bridge_pipe, json::Dump(req), timeout_ms))
        return false;
    std::string frame;
    if (!ipc::ReadPipeFrame(g_bridge_pipe, frame))
        return false;
    return json::Parse(frame, out) && out.IsObject();
}

void InstallTraceHook();
void InstallDialogHook();

DWORD WINAPI InitThreadProc(LPVOID)
{
    // Launch-suspended injection: wait for the apphost to bring the CLR up.
    for (int i = 0; i < 300 && !g_stopping.load(); ++i)
    {
        if (GetModuleHandleW(L"coreclr.dll"))
            break;
        Sleep(100);
    }
    if (g_stopping.load())
        return 0;

    std::string err;
    if (!StartBridge(err))
    {
        g_layout.bridge_error = err;
        return 0;
    }
    g_layout.bridge_loaded = true;

    // The bridge waits for Script.TheScript (post-compile) before connecting.
    if (!ipc::AcceptPipeClient(g_bridge_pipe, 90000))
    {
        g_layout.bridge_error = "bridge did not connect within 90s (script never started?)";
        return 0;
    }
    json::Value ping = json::Value::Object();
    ping.Set("cmd", json::Value::String("ping"));
    json::Value rep;
    if (BridgeRpc(ping, rep, 5000) && rep.find("ok") && rep.find("ok")->AsBool(false))
    {
        g_layout.bridge_ready = true;
        InstallTraceHook();
        InstallDialogHook();
    }
    else
        g_layout.bridge_error = "bridge ping self-test failed";
    return 0;
}

json::Value NotReady()
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(false));
    out.Set("error", json::Value::String(
        g_layout.bridge_error.empty()
            ? "Keysharp bridge not ready (runtime still starting)"
            : "Keysharp bridge unavailable: " + g_layout.bridge_error));
    return out;
}

// ---- Independent low-level key recorder ----
// A global WH_KEYBOARD_LL hook feeds a ring buffer; unlike the AHK key_tracker (which
// proxies the runtime's IAT-hooked SetWindowsHookEx), this does not depend on the target
// importing user32 through its IAT, so it works for .NET P/Invoke.
struct KeyEvt {
    uint64_t seq;
    DWORD vk;
    DWORD scan;
    DWORD flags;
    DWORD time;
    bool down;
};
std::mutex g_keys_mu;
std::deque<KeyEvt> g_keys;
std::atomic<uint64_t> g_key_seq{0};
HHOOK g_kb_hook = nullptr;
HANDLE g_kb_thread = nullptr;
DWORD g_kb_tid = 0;
constexpr size_t kKeyCap = 4096;

LRESULT CALLBACK KeysharpKbProc(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && lp)
    {
        auto *k = (KBDLLHOOKSTRUCT *)lp;
        bool down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
        bool up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
        if (down || up)
        {
            KeyEvt e{g_key_seq.fetch_add(1) + 1, k->vkCode, k->scanCode, k->flags, k->time, down};
            std::lock_guard<std::mutex> lock(g_keys_mu);
            g_keys.push_back(e);
            if (g_keys.size() > kKeyCap)
                g_keys.pop_front();
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// A low-level hook is called on the thread that installed it, which must pump messages;
// the injector's Start thread does not, so the hook lives on its own message-loop thread.
DWORD WINAPI KeyHookThread(LPVOID)
{
    g_kb_tid = GetCurrentThreadId();
    HMODULE mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&KeysharpKbProc, &mod);
    g_kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeysharpKbProc, mod, 0);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_kb_hook)
    {
        UnhookWindowsHookEx(g_kb_hook);
        g_kb_hook = nullptr;
    }
    return 0;
}

void InstallKeyHook()
{
    if (g_kb_thread)
        return;
    g_kb_thread = CreateThread(nullptr, 0, KeyHookThread, nullptr, 0, nullptr);
}

void UninstallKeyHook()
{
    if (g_kb_thread)
    {
        if (g_kb_tid)
            PostThreadMessageW(g_kb_tid, WM_QUIT, 0, 0);
        WaitForSingleObject(g_kb_thread, 2000);
        CloseHandle(g_kb_thread);
        g_kb_thread = nullptr;
        g_kb_tid = 0;
    }
}

std::string VkName(DWORD vk)
{
    if (vk >= 0x30 && vk <= 0x5A)
        return std::string(1, (char)vk);
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%02X", (unsigned)vk);
    return buf;
}

// ---- Managed line trace via inline hook of the JITted DebugCheckpoint.Hit body ----
// GetFunctionPointer returns a precode (jmp [rip+disp]) that direct call sites bypass;
// the bridge follows it to the real JITted body, which is what gets called. The agent
// inline-hooks that body with its trampoline engine (as the AHK tracer hooks PreExecLine).
struct TraceEvt {
    uint64_t seq;
    int location;
    int column;
    DWORD thread;
};
std::mutex g_trace_mu;
std::deque<TraceEvt> g_trace;
std::atomic<uint64_t> g_trace_seq{0};
hook::InlineHook g_hit_hook;
void *g_orig_hit = nullptr;
constexpr size_t kTraceCap = 16384;

typedef void (*HitFn)(void *, int, int);

// .NET x64 static calling convention: rcx=frame, rdx=location, r8=column.
void Detour_Hit(void *frame, int location, int column)
{
    TraceEvt e{g_trace_seq.fetch_add(1) + 1, location, column, GetCurrentThreadId()};
    {
        std::lock_guard<std::mutex> lock(g_trace_mu);
        g_trace.push_back(e);
        if (g_trace.size() > kTraceCap)
            g_trace.pop_front();
    }
    if (g_orig_hit)
        ((HitFn)g_orig_hit)(frame, location, column);
}

void InstallTraceHook()
{
    if (g_hit_hook.active || !g_layout.bridge_ready)
        return;
    json::Value req = json::Value::Object();
    req.Set("cmd", json::Value::String("trace_addr"));
    json::Value rep;
    if (!BridgeRpc(req, rep, 5000) || !rep.find("ok") || !rep.find("ok")->AsBool(false))
        return;
    int64_t body = rep.find("body") ? rep.find("body")->AsInt64(0) : 0;
    if (!body)
        return;
    hook::Install((void *)(uintptr_t)body, (void *)&Detour_Hit, &g_orig_hit, g_hit_hook);
}

void UninstallTraceHook()
{
    if (g_hit_hook.active)
    {
        hook::Remove(g_hit_hook);
        g_orig_hit = nullptr;
    }
}

// ---- Error/warning dialog shield via hook of the JITted Errors.Run body ----
// Errors.Run shows the custom WinForms error dialog (not MessageBox, so the user32
// hook misses it). Headless, the detour returns ErrorDialogResult.Continue (1) without
// showing the dialog, mirroring the AHK shield returning a continue button.
hook::InlineHook g_dialog_hook;
void *g_orig_dialog = nullptr;
typedef int (*RunFn)(void *);

int Detour_Run(void *dlg)
{
    if (iat_shield::GetSuppressAll())
        return 1; // ErrorDialogResult.Continue
    if (g_orig_dialog)
        return ((RunFn)g_orig_dialog)(dlg);
    return 1;
}

void InstallDialogHook()
{
    if (g_dialog_hook.active || !g_layout.bridge_ready)
        return;
    json::Value req = json::Value::Object();
    req.Set("cmd", json::Value::String("dialog_addr"));
    json::Value rep;
    if (!BridgeRpc(req, rep, 5000) || !rep.find("ok") || !rep.find("ok")->AsBool(false))
        return;
    int64_t body = rep.find("body") ? rep.find("body")->AsInt64(0) : 0;
    if (!body)
        return;
    hook::Install((void *)(uintptr_t)body, (void *)&Detour_Run, &g_orig_dialog, g_dialog_hook);
}

void UninstallDialogHook()
{
    if (g_dialog_hook.active)
    {
        hook::Remove(g_dialog_hook);
        g_orig_dialog = nullptr;
    }
}

} // namespace

bool Detect(const pe::Info &pe, const std::wstring &exe_path)
{
    (void)pe;
    size_t slash = exe_path.find_last_of(L"\\/");
    std::wstring base = (slash != std::wstring::npos) ? exe_path.substr(slash + 1) : exe_path;
    return _wcsnicmp(base.c_str(), L"Keysharp", 8) == 0;
}

bool Initialize(const ipc::InjectConfig &cfg, const pe::Info &pe, discovery::Capabilities &caps)
{
    (void)cfg;
    g_layout = Layout{};
    g_layout.base = (BYTE *)GetModuleHandleW(nullptr);
    g_layout.image_size = pe.size_of_image;
    g_layout.version = pe.file_version;

    wchar_t pipe_buf[128];
    swprintf_s(pipe_buf, L"ahk-mcp-ks-%lu-%lu",
               (unsigned long)GetCurrentProcessId(), (unsigned long)GetTickCount());
    g_pipe_name = pipe_buf;
    g_bridge_pipe = ipc::CreateNamedPipeServer(L"\\\\.\\pipe\\" + g_pipe_name);

    g_initialized.store(true);
    InstallKeyHook();
    if (g_bridge_pipe != INVALID_HANDLE_VALUE)
        g_init_thread = CreateThread(nullptr, 0, InitThreadProc, nullptr, 0, nullptr);
    else
        g_layout.bridge_error = "could not create bridge pipe server";

    // eval/call are served by the bridge (runtime-import of an expression thunk that
    // reads the script's live globals); readiness is reported by runtime_inspect.
    caps.eval = true;
    caps.mem_symbols = true; // bridge symbols; readiness is reported by runtime_inspect
    caps.mem_trace = true;   // line trace via the JITted-body hook; readiness via runtime_inspect
    return true;
}

void Shutdown()
{
    g_stopping.store(true);
    UninstallDialogHook();
    UninstallTraceHook();
    UninstallKeyHook();
    if (g_layout.bridge_ready)
    {
        json::Value bye = json::Value::Object();
        bye.Set("cmd", json::Value::String("shutdown"));
        json::Value rep;
        BridgeRpc(bye, rep, 1000);
    }
    if (g_init_thread)
    {
        WaitForSingleObject(g_init_thread, 2000);
        CloseHandle(g_init_thread);
        g_init_thread = nullptr;
    }
    if (g_bridge_pipe != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_bridge_pipe);
        g_bridge_pipe = INVALID_HANDLE_VALUE;
    }
    g_layout.bridge_ready = false;
    g_layout.bridge_loaded = false;
    g_initialized.store(false);
}

const Layout &GetLayout() { return g_layout; }
bool IsInitialized() { return g_initialized.load(); }

json::Value Eval(const std::string &expr, bool defer)
{
    (void)defer;
    if (!g_layout.bridge_ready)
        return NotReady();
    json::Value req = json::Value::Object();
    req.Set("cmd", json::Value::String("eval"));
    req.Set("expr", json::Value::String(expr));
    json::Value out;
    if (!BridgeRpc(req, out, 10000))
        return NotReady();
    return out;
}

json::Value Call(const std::string &func, const std::vector<json::Value> &args, bool defer)
{
    (void)defer;
    if (!g_layout.bridge_ready)
        return NotReady();
    json::Value req = json::Value::Object();
    req.Set("cmd", json::Value::String("call"));
    req.Set("func", json::Value::String(func));
    json::Value arr = json::Value::Array();
    for (const auto &a : args)
        arr.items.push_back(a);
    req.Set("args", std::move(arr));
    json::Value out;
    if (!BridgeRpc(req, out, 10000))
        return NotReady();
    return out;
}

bool CollectDeferred(int64_t ticket, json::Value &out)
{
    (void)ticket;
    (void)out;
    return false; // synchronous bridge RPC only in this increment
}

json::Value RuntimeInspect(const std::string &aspect)
{
    if (aspect == "trace_addr" && g_layout.bridge_ready)
    {
        json::Value req = json::Value::Object();
        req.Set("cmd", json::Value::String("trace_addr"));
        json::Value rep;
        if (BridgeRpc(req, rep, 5000))
            return rep;
    }
    if (aspect == "trace")
        return LineTraceJson(0, 1000);
    if (aspect == "guis")
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("renderGui", json::Value::Bool(iat_shield::GetRenderGui()));
        json::Value arr = json::Value::Array();
        for (const auto &w : iat_shield::SnapshotTrackedWindows())
        {
            json::Value g = json::Value::Object();
            char hb[32];
            snprintf(hb, sizeof(hb), "0x%llX", (unsigned long long)(uintptr_t)w.hwnd);
            g.Set("hwnd", json::Value::String(hb));
            g.Set("class", json::Value::String(enc::WideToUtf8(w.cls)));
            g.Set("title", json::Value::String(enc::WideToUtf8(w.title)));
            g.Set("suppressedShow", json::Value::Bool(w.suppressed_show));
            arr.Push(std::move(g));
        }
        out.Set("guis", std::move(arr));
        return out;
    }
    if (aspect == "dialog_status")
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("dialogHookActive", json::Value::Bool(g_dialog_hook.active));
        out.Set("suppressAll", json::Value::Bool(iat_shield::GetSuppressAll()));
        json::Value req = json::Value::Object();
        req.Set("cmd", json::Value::String("dialog_addr"));
        json::Value rep;
        if (g_layout.bridge_ready && BridgeRpc(req, rep, 5000))
            out.Set("dialogAddr", rep);
        return out;
    }
    if (aspect == "trace_clear")
    {
        ClearLineTrace();
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        return out;
    }
    json::Value out = json::Value::Object();
    out.Set("runtime", json::Value::String("Keysharp"));
    out.Set("version", json::Value::String(g_layout.version));
    out.Set("imageBase", json::Value::Int((int64_t)(uintptr_t)g_layout.base));
    out.Set("bridgeLoaded", json::Value::Bool(g_layout.bridge_loaded));
    out.Set("bridgeReady", json::Value::Bool(g_layout.bridge_ready));
    out.Set("evalReady", json::Value::Bool(g_layout.bridge_ready));
    if (!g_layout.bridge_error.empty())
        out.Set("bridgeError", json::Value::String(g_layout.bridge_error));

    if (g_layout.bridge_ready)
    {
        json::Value req = json::Value::Object();
        req.Set("cmd", json::Value::String("inspect"));
        json::Value rep;
        if (BridgeRpc(req, rep, 5000))
        {
            for (const auto &kv : rep.members)
                out.Set(kv.first, kv.second);
        }
    }
    out.Set("ok", json::Value::Bool(true));
    return out;
}

json::Value SymbolsList()
{
    if (!g_layout.bridge_ready)
        return NotReady();
    json::Value req = json::Value::Object();
    req.Set("cmd", json::Value::String("symbols"));
    json::Value out;
    if (!BridgeRpc(req, out, 5000))
        return NotReady();
    return out;
}

json::Value KeyHistoryJson(uint64_t since_seq, size_t max_events,
                           const std::string &filter_key, const std::string &filter_type)
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("runtime", json::Value::String("Keysharp"));
    out.Set("hookInstalled", json::Value::Bool(g_kb_hook != nullptr));
    json::Value arr = json::Value::Array();
    std::lock_guard<std::mutex> lock(g_keys_mu);
    size_t emitted = 0;
    for (const auto &e : g_keys)
    {
        if (e.seq <= since_seq)
            continue;
        std::string kn = VkName(e.vk);
        std::string ty = e.down ? "down" : "up";
        if (!filter_key.empty() && _stricmp(kn.c_str(), filter_key.c_str()) != 0)
            continue;
        if (!filter_type.empty() && _stricmp(ty.c_str(), filter_type.c_str()) != 0)
            continue;
        json::Value ev = json::Value::Object();
        ev.Set("seq", json::Value::Int((int64_t)e.seq));
        ev.Set("vk", json::Value::Int((int64_t)e.vk));
        ev.Set("scan", json::Value::Int((int64_t)e.scan));
        ev.Set("flags", json::Value::Int((int64_t)e.flags));
        ev.Set("time", json::Value::Int((int64_t)e.time));
        ev.Set("type", json::Value::String(ty));
        ev.Set("key", json::Value::String(kn));
        arr.items.push_back(std::move(ev));
        if (++emitted >= max_events)
            break;
    }
    out.Set("events", std::move(arr));
    out.Set("count", json::Value::Int((int64_t)emitted));
    return out;
}

void ClearKeyHistory()
{
    std::lock_guard<std::mutex> lock(g_keys_mu);
    g_keys.clear();
}

json::Value LineTraceJson(uint64_t since_seq, size_t max_events)
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("runtime", json::Value::String("Keysharp"));
    out.Set("hookInstalled", json::Value::Bool(g_hit_hook.active));

    std::vector<TraceEvt> evs;
    {
        std::lock_guard<std::mutex> lock(g_trace_mu);
        for (const auto &e : g_trace)
        {
            if (e.seq <= since_seq)
                continue;
            evs.push_back(e);
            if (evs.size() >= max_events)
                break;
        }
    }

    std::map<int, std::pair<int64_t, std::string>> resolved;
    if (!evs.empty() && g_layout.bridge_ready)
    {
        json::Value req = json::Value::Object();
        req.Set("cmd", json::Value::String("trace_resolve"));
        json::Value locs = json::Value::Array();
        for (const auto &e : evs)
            locs.items.push_back(json::Value::Int(e.location));
        req.Set("locations", std::move(locs));
        json::Value rep;
        if (BridgeRpc(req, rep, 5000) && rep.find("resolved") && rep.find("resolved")->IsArray())
        {
            for (const auto &r : rep.find("resolved")->items)
            {
                int loc = r.find("location") ? (int)r.find("location")->AsInt64(0) : 0;
                int64_t line = r.find("line") ? r.find("line")->AsInt64(0) : 0;
                std::string file = r.find("file") ? r.find("file")->AsString() : std::string();
                resolved[loc] = {line, file};
            }
        }
    }

    json::Value arr = json::Value::Array();
    for (const auto &e : evs)
    {
        json::Value ev = json::Value::Object();
        ev.Set("seq", json::Value::Int((int64_t)e.seq));
        ev.Set("kind", json::Value::Int(1)); // line checkpoint
        ev.Set("location", json::Value::Int(e.location));
        ev.Set("column", json::Value::Int(e.column));
        ev.Set("thread", json::Value::Int((int64_t)e.thread));
        auto it = resolved.find(e.location);
        if (it != resolved.end())
        {
            ev.Set("line", json::Value::Int(it->second.first));
            ev.Set("file", json::Value::String(it->second.second));
        }
        arr.items.push_back(std::move(ev));
    }
    out.Set("events", std::move(arr));
    out.Set("count", json::Value::Int((int64_t)evs.size()));
    return out;
}

void ClearLineTrace()
{
    std::lock_guard<std::mutex> lock(g_trace_mu);
    g_trace.clear();
}

json::Value ModulesList()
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

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("runtime", json::Value::String("Keysharp"));
    out.Set("modules", std::move(mods));
    if (g_layout.bridge_ready)
    {
        json::Value req = json::Value::Object();
        req.Set("cmd", json::Value::String("modules"));
        json::Value rep;
        if (BridgeRpc(req, rep, 5000) && rep.find("assemblies"))
            out.Set("assemblies", *rep.find("assemblies"));
    }
    return out;
}

json::Value ProfileJson()
{
    // Aggregate the line trace into per-location hit counts (hotspots).
    std::map<int, uint64_t> counts;
    {
        std::lock_guard<std::mutex> lock(g_trace_mu);
        for (const auto &e : g_trace)
            counts[e.location]++;
    }
    std::map<int, std::pair<int64_t, std::string>> resolved;
    if (!counts.empty() && g_layout.bridge_ready)
    {
        json::Value req = json::Value::Object();
        req.Set("cmd", json::Value::String("trace_resolve"));
        json::Value locs = json::Value::Array();
        for (const auto &kv : counts)
            locs.items.push_back(json::Value::Int(kv.first));
        req.Set("locations", std::move(locs));
        json::Value rep;
        if (BridgeRpc(req, rep, 5000) && rep.find("resolved") && rep.find("resolved")->IsArray())
        {
            for (const auto &r : rep.find("resolved")->items)
            {
                int loc = r.find("location") ? (int)r.find("location")->AsInt64(0) : 0;
                int64_t line = r.find("line") ? r.find("line")->AsInt64(0) : 0;
                std::string file = r.find("file") ? r.find("file")->AsString() : std::string();
                resolved[loc] = {line, file};
            }
        }
    }
    std::vector<std::pair<int, uint64_t>> sorted(counts.begin(), counts.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const auto &a, const auto &b) { return a.second > b.second; });
    json::Value hot = json::Value::Array();
    for (const auto &kv : sorted)
    {
        json::Value h = json::Value::Object();
        h.Set("location", json::Value::Int(kv.first));
        h.Set("hits", json::Value::Int((int64_t)kv.second));
        auto it = resolved.find(kv.first);
        if (it != resolved.end())
        {
            h.Set("line", json::Value::Int(it->second.first));
            h.Set("file", json::Value::String(it->second.second));
        }
        hot.Push(std::move(h));
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("runtime", json::Value::String("Keysharp"));
    out.Set("hotspots", std::move(hot));
    return out;
}

bool ResolveWatchpointAddr(const std::string &var, uint64_t &addr, int &size)
{
    if (!g_layout.bridge_ready)
        return false;
    json::Value req = json::Value::Object();
    req.Set("cmd", json::Value::String("watchpoint_addr"));
    req.Set("var", json::Value::String(var));
    json::Value rep;
    if (!BridgeRpc(req, rep, 5000) || !rep.find("ok") || !rep.find("ok")->AsBool(false))
        return false;
    addr = rep.find("addr") ? (uint64_t)rep.find("addr")->AsInt64(0) : 0;
    if (rep.find("size"))
        size = (int)rep.find("size")->AsInt64(0);
    return addr != 0;
}

} // namespace keysharp
