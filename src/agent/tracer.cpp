// In-process execution flight recorder, line profiler, and fast breakpoint engine.

#include "tracer.h"
#include "../common/encoding.h"

#include <objbase.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>

namespace tracer {

namespace {

discovery::TargetLayout g_layout;
hook::InlineHook g_pre_exec_hook;
void *g_orig_pre_exec = nullptr;
hook::InlineHook g_pre_throw_hook;
void *g_orig_pre_throw = nullptr;

std::atomic<bool> g_initialized{false};
std::atomic<bool> g_trace_enabled{false};
std::atomic<bool> g_fast_bypass{false};
std::atomic<bool> g_trace_calls{false};
std::atomic<uint64_t> g_seq{0};
std::atomic<uint64_t> g_line_counter{0};

struct Win32CallDetail {
    std::string api;
    std::string args;
    std::string ret_str;
    DWORD last_error = 0;
    double duration_us = 0.0;
};

// Ring buffer (mutex-free single/multi-writer fast path via writer counter + seq release fence)
std::mutex g_ring_mu;
std::vector<TraceEvent> g_ring;
TraceEvent *g_ring_data = nullptr;
uint32_t g_ring_mask = 0;
std::atomic<bool> g_ring_reconfiguring{false};
std::atomic<int32_t> g_ring_writers{0};
std::vector<std::string> g_log_texts;
std::unordered_map<uint32_t, Win32CallDetail> g_win32_details;

// Per-(file_index, line_number) profiler stats: flat O(1) array for file 0 lines < 16384
constexpr size_t kFastProfLines = 16384;
struct LineProf {
    uint64_t hits = 0;
    uint64_t qpc_ticks = 0;
};
struct CallFrame {
    uint32_t file_idx = 0;
    uint32_t entry_line = 0;
    uint64_t enter_qpc = 0;
    uint16_t depth = 0;
};
struct FuncProf {
    uint64_t calls = 0;
    uint64_t inclusive_ticks = 0;
    uint16_t max_depth = 0;
};
std::vector<LineProf> g_fast_prof;
std::mutex g_prof_mu;
std::unordered_map<uint64_t, LineProf> g_prof;
std::unordered_map<uint64_t, FuncProf> g_func_prof;
std::vector<CallFrame> g_call_stack;
std::atomic<uint16_t> g_prev_depth{0};
thread_local uint32_t t_cur_file_idx = 0;
thread_local uint32_t t_cur_line_num = 0;
uint64_t g_last_qpc = 0;
LineProf *g_last_prof_ptr = nullptr;
LARGE_INTEGER g_qpc_freq{};

// Fast breakpoint rules keyed by line_number -> vector of rules + 64-bit line bloom mask
std::mutex g_rules_mu;
std::unordered_map<uint32_t, std::vector<BreakpointRule>> g_rules_by_line;
std::atomic<bool> g_has_any_rules{false};
std::atomic<uint64_t> g_rule_line_mask{0};

// Safepoint synchronization for Phase 4 (FIFO queue, lock-free fast-path empty check)
struct QueuedSafepoint {
    SafepointFn fn = nullptr;
    void *ctx = nullptr;
    HANDLE done_ev = nullptr;
};
std::mutex g_sp_mu;
std::deque<QueuedSafepoint> g_sp_queue;
std::atomic<bool> g_safepoint_req{false};
std::atomic<bool> g_safepoint_bypass{false};
HANDLE g_safepoint_done_ev = nullptr;

inline uint64_t QpcNow()
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return (uint64_t)li.QuadPart;
}

inline uint32_t NextPow2(uint32_t v)
{
    if (v < 1024) return 1024;
    if (v > 4194304u) return 4194304u;
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1;
}

volatile DWORD g_probe_tls_idx = TLS_OUT_OF_INDEXES;

DWORD EnsureProbeTls()
{
    DWORD idx = g_probe_tls_idx;
    if (idx == TLS_OUT_OF_INDEXES)
    {
        DWORD alloc = TlsAlloc();
        if (alloc != TLS_OUT_OF_INDEXES)
        {
            DWORD prev = (DWORD)InterlockedCompareExchange(
                (volatile LONG *)&g_probe_tls_idx, (LONG)alloc, (LONG)TLS_OUT_OF_INDEXES);
            if (prev != TLS_OUT_OF_INDEXES)
            {
                TlsFree(alloc);
                idx = prev;
            }
            else
                idx = alloc;
        }
    }
    return idx;
}

inline intptr_t EnterSafeProbe()
{
    DWORD idx = EnsureProbeTls();
    if (idx == TLS_OUT_OF_INDEXES)
        return 0;
    intptr_t prev = (intptr_t)TlsGetValue(idx);
    TlsSetValue(idx, (LPVOID)(prev + 1));
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return idx + 1;
}

inline void LeaveSafeProbe(intptr_t cookie)
{
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (cookie <= 0)
        return;
    DWORD idx = (DWORD)(cookie - 1);
    intptr_t cur = (intptr_t)TlsGetValue(idx);
    if (cur > 0)
        TlsSetValue(idx, (LPVOID)(cur - 1));
}

__declspec(noinline) bool SafeReadRaw(const void *addr, void *out, size_t sz)
{
    __try
    {
        memcpy(out, addr, sz);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeReadPtr(const void *addr, void *out, size_t sz)
{
    if ((uintptr_t)addr < 0x10000u)
        return false;
    intptr_t c = EnterSafeProbe();
    bool ok = SafeReadRaw(addr, out, sz);
    LeaveSafeProbe(c);
    return ok;
}

__declspec(noinline) bool SafeWriteRaw(void *addr, const void *src, size_t sz)
{
    __try
    {
        memcpy(addr, src, sz);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeWritePtr(void *addr, const void *src, size_t sz)
{
    if ((uintptr_t)addr < 0x10000u)
        return false;
    intptr_t c = EnterSafeProbe();
    bool ok = SafeWriteRaw(addr, src, sz);
    LeaveSafeProbe(c);
    return ok;
}

__declspec(noinline) bool SafeReadLineRaw(const BYTE *aLine,
                                          size_t off_fi, size_t off_ln, size_t off_bp,
                                          uint16_t &out_fi, uint32_t &out_ln, void *&out_bp)
{
    __try
    {
        memcpy(&out_fi, aLine + off_fi, sizeof(out_fi));
        memcpy(&out_ln, aLine + off_ln, sizeof(out_ln));
        memcpy(&out_bp, aLine + off_bp, sizeof(out_bp));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        out_fi = 0;
        out_ln = 0;
        out_bp = nullptr;
        return false;
    }
}

bool SafeReadLineInfo(const BYTE *aLine, uint16_t &out_fi, uint32_t &out_ln, void *&out_bp)
{
    if ((uintptr_t)aLine < 0x10000u)
    {
        out_fi = 0;
        out_ln = 0;
        out_bp = nullptr;
        return false;
    }
    intptr_t c = EnterSafeProbe();
    bool ok = SafeReadLineRaw(aLine, g_layout.off_line_file_index,
                              g_layout.off_line_line_number,
                              g_layout.off_line_breakpoint,
                              out_fi, out_ln, out_bp);
    LeaveSafeProbe(c);
    return ok;
}

uint16_t ReadStackDepthSafe()
{
    if (!g_layout.addr_m_socket || g_layout.is_tls_debugger)
        return 0;
    BYTE *dbg = (BYTE *)g_layout.addr_m_socket - 0x20;
    struct { uintptr_t bot; uintptr_t top; } stk{};
    if (!SafeReadPtr(dbg, &stk, sizeof(stk)))
        return 0;
    if (!stk.bot || stk.top < stk.bot - sizeof(void *) * 3)
        return 0;
    const size_t entry_sz = (sizeof(void *) == 8) ? 24 : 12;
    ptrdiff_t diff = (ptrdiff_t)(stk.top - stk.bot);
    if (diff < -(ptrdiff_t)entry_sz || diff > (ptrdiff_t)(entry_sz * 4096))
        return 0;
    int depth = (int)(diff / (ptrdiff_t)entry_sz) + 1;
    return depth > 0 ? (uint16_t)depth : 0;
}

__declspec(noinline) bool SafeCopyWideRaw(const wchar_t *src, wchar_t *dst, size_t max_chars)
{
    __try
    {
        size_t i = 0;
        for (; i < max_chars - 1; ++i)
        {
            wchar_t ch = src[i];
            dst[i] = ch;
            if (!ch)
                return true;
        }
        dst[max_chars - 1] = L'\0';
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        dst[0] = L'\0';
        return false;
    }
}

bool SafeCopyWideZ(const wchar_t *src, wchar_t *dst, size_t max_chars)
{
    if ((uintptr_t)src < 0x10000u || !dst || max_chars == 0)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(src, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
    {
        dst[0] = L'\0';
        return false;
    }
    intptr_t c = EnterSafeProbe();
    bool ok = SafeCopyWideRaw(src, dst, max_chars);
    LeaveSafeProbe(c);
    return ok;
}

__declspec(noinline) bool SafeCopyAnsiRaw(const char *src, char *dst, size_t max_chars)
{
    __try
    {
        size_t i = 0;
        for (; i < max_chars - 1; ++i)
        {
            char ch = src[i];
            dst[i] = ch;
            if (!ch)
                return true;
        }
        dst[max_chars - 1] = '\0';
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        dst[0] = '\0';
        return false;
    }
}

bool SafeCopyAnsiZ(const char *src, char *dst, size_t max_chars)
{
    if ((uintptr_t)src < 0x10000u || !dst || max_chars == 0)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(src, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
    {
        dst[0] = '\0';
        return false;
    }
    intptr_t c = EnterSafeProbe();
    bool ok = SafeCopyAnsiRaw(src, dst, max_chars);
    LeaveSafeProbe(c);
    return ok;
}

std::string ReadSourceFileSafe(uint32_t file_index)
{
    if (!g_layout.addr_s_source_file)
        return std::string();
    wchar_t **arr = nullptr;
    if (!SafeReadPtr(g_layout.addr_s_source_file, &arr, sizeof(arr)) || !arr)
        return std::string();
    wchar_t *str_ptr = nullptr;
    if (!SafeReadPtr(arr + file_index, &str_ptr, sizeof(str_ptr)) || !str_ptr)
        return std::string();
    wchar_t buf[MAX_PATH * 2]{};
    if (!SafeCopyWideZ(str_ptr, buf, _countof(buf)))
        return std::string();
    return enc::WideToUtf8(buf);
}

// Reads a scalar global/local variable using a direct Var* + attrib offset when cached.
bool ReadVarFast(BYTE *v, size_t attrib_off, bool &out_is_int, int64_t &out_int, std::string &out_str)
{
    if (!v)
        return false;
    BYTE buf[0x30]{};
    size_t read_sz = attrib_off + 3;
    if (read_sz > sizeof(buf))
        read_sz = sizeof(buf);
    if (!SafeReadPtr(v, buf, read_sz))
        return false;

    if (buf[attrib_off + 2] == 0) // VAR_ALIAS
    {
        for (int hop = 0; hop < 4; ++hop)
        {
            BYTE *alias = nullptr;
            size_t alias_off = (sizeof(void *) == 8) ? 0x10u : 0x0Cu;
            memcpy(&alias, buf + alias_off, sizeof(alias));
            if (!alias || !SafeReadPtr(alias, buf, read_sz))
                return false;
            if (buf[attrib_off + 2] != 0)
                break;
        }
    }

    BYTE attrib = buf[attrib_off];
    if (attrib & 0x10) // VAR_ATTRIB_IS_INT64
    {
        memcpy(&out_int, buf + 0x00, sizeof(out_int));
        out_is_int = true;
        return true;
    }
    if (attrib & 0x20) // VAR_ATTRIB_IS_DOUBLE
    {
        double dv = 0.0;
        memcpy(&dv, buf + 0x00, sizeof(dv));
        out_is_int = true;
        out_int = (int64_t)dv;
        return true;
    }
    wchar_t *ch = nullptr;
    memcpy(&ch, buf + 0x08, sizeof(ch));
    if (ch)
    {
        wchar_t tmp[256]{};
        if (SafeCopyWideZ(ch, tmp, _countof(tmp)))
        {
            out_is_int = false;
            out_str = enc::WideToUtf8(tmp);
            return true;
        }
    }
    return false;
}

// Locates a global/module Var* by name (caching pointer + attrib offset for fast loop conditions).
bool FindVarPtr(const std::string &var_name, BYTE *&out_var, size_t &out_attrib_off)
{
    out_var = nullptr;
    out_attrib_off = 0;
    if (!g_layout.addr_g_script || var_name.empty())
        return false;

    BYTE *script_obj = (BYTE *)g_layout.addr_g_script;
    if (g_layout.g_script_is_ptr)
    {
        BYTE *deref = nullptr;
        if (!SafeReadPtr(script_obj, &deref, sizeof(deref)) || !deref)
            return false;
        script_obj = deref;
    }

    std::wstring wname = enc::Utf8ToWide(var_name);

    auto check_var_ptr = [&](BYTE *v) -> bool {
        if (!v) return false;
        BYTE *resolved = v;
        for (int hop = 0; hop < 4; ++hop)
        {
            BYTE vtype = 1;
            size_t type_off = (sizeof(void *) == 8) ? 0x23u : 0x17u;
            if (SafeReadPtr(resolved + type_off, &vtype, 1) && vtype == 0)
            {
                BYTE *alias = nullptr;
                size_t alias_off = (sizeof(void *) == 8) ? 0x10u : 0x0Cu;
                if (!SafeReadPtr(resolved + alias_off, &alias, sizeof(alias)) || !alias)
                    break;
                resolved = alias;
            }
            else
                break;
        }
        const size_t cand_names[] = {(sizeof(void *) == 8) ? 0x28u : 0x18u,
                                     (sizeof(void *) == 8) ? 0x20u : 0x14u};
        for (size_t name_off : cand_names)
        {
            wchar_t *nm = nullptr;
            if (!SafeReadPtr(resolved + name_off, &nm, sizeof(nm)) || !nm)
                continue;
            wchar_t nm_buf[128]{};
            if (!SafeCopyWideZ(nm, nm_buf, _countof(nm_buf)))
                continue;
            if (_wcsicmp(nm_buf, wname.c_str()) == 0)
            {
                out_var = resolved;
                out_attrib_off = (sizeof(void *) == 8)
                                     ? (name_off >= 0x28u ? 0x21u : 0x19u)
                                     : (name_off >= 0x18u ? 0x15u : 0x11u);
                return true;
            }
        }
        return false;
    };

    const size_t scan_lo = (sizeof(void *) == 8) ? 0x38u : 0x20u;
    const size_t scan_hi = (sizeof(void *) == 8) ? 0x480u : 0x280u;
    const size_t scan_step = sizeof(void *);
    for (size_t off = scan_lo; off <= scan_hi; off += scan_step)
    {
        BYTE **items = nullptr;
        int count = 0;
        if (!SafeReadPtr(script_obj + off, &items, sizeof(items)) || !items)
            continue;
        if (!SafeReadPtr(script_obj + off + sizeof(void *), &count, sizeof(count)))
            continue;
        if (count <= 0 || count > 10000)
            continue;
        BYTE *first_v = nullptr;
        if (!SafeReadPtr(items, &first_v, sizeof(first_v)) || !first_v)
            continue;
        for (int idx = 0; idx < count && idx < 512; ++idx)
        {
            BYTE *vp = nullptr;
            if (!SafeReadPtr(items + idx, &vp, sizeof(vp)))
                break;
            if (check_var_ptr(vp))
                return true;
        }
    }
    return false;
}

bool TryEvalSimpleVar(const std::string &var_name, bool &out_is_int, int64_t &out_int, std::string &out_str)
{
    if (!g_layout.addr_g_script || var_name.empty())
        return false;
    if (_stricmp(var_name.c_str(), "A_TickCount") == 0)
    {
        out_is_int = true;
        out_int = (int64_t)GetTickCount64();
        return true;
    }
    BYTE *vp = nullptr;
    size_t aoff = 0;
    if (!FindVarPtr(var_name, vp, aoff))
        return false;
    return ReadVarFast(vp, aoff, out_is_int, out_int, out_str);
}

void CompileRuleCondition(BreakpointRule &rule)
{
    rule.cond_compiled = false;
    rule.cond_fallback = false;
    rule.cond_op = BreakpointRule::CondOp::None;
    rule.cached_var_ptr = nullptr;
    rule.cached_attrib_off = 0;

    if (rule.condition.empty())
    {
        rule.cond_compiled = true;
        return;
    }

    struct OpEnt { const char *sym; BreakpointRule::CondOp op; };
    static const OpEnt kOps[] = {
        {"==", BreakpointRule::CondOp::Eq},
        {"!=", BreakpointRule::CondOp::Ne},
        {">=", BreakpointRule::CondOp::Ge},
        {"<=", BreakpointRule::CondOp::Le},
        {">", BreakpointRule::CondOp::Gt},
        {"<", BreakpointRule::CondOp::Lt},
    };
    size_t op_pos = std::string::npos;
    size_t op_len = 0;
    BreakpointRule::CondOp op_kind = BreakpointRule::CondOp::None;
    for (const auto &o : kOps)
    {
        size_t p = rule.condition.find(o.sym);
        if (p != std::string::npos)
        {
            op_pos = p;
            op_len = strlen(o.sym);
            op_kind = o.op;
            break;
        }
    }
    if (op_pos == std::string::npos)
    {
        rule.cond_fallback = true;
        return;
    }

    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t");
        size_t b = s.find_last_not_of(" \t");
        if (a == std::string::npos) return std::string();
        return s.substr(a, b - a + 1);
    };

    rule.cond_lhs = trim(rule.condition.substr(0, op_pos));
    std::string rhs = trim(rule.condition.substr(op_pos + op_len));
    if (rule.cond_lhs.empty() || rhs.empty())
    {
        rule.cond_fallback = true;
        return;
    }

    rule.cond_op = op_kind;
    if (rhs.size() >= 2 && ((rhs.front() == '"' && rhs.back() == '"') || (rhs.front() == '\'' && rhs.back() == '\'')))
    {
        rule.cond_rhs_is_str = true;
        rule.cond_rhs_str = rhs.substr(1, rhs.size() - 2);
        rule.cond_compiled = true;
        return;
    }

    char *endp = nullptr;
    int64_t rnum = strtoll(rhs.c_str(), &endp, 0);
    if (endp == rhs.c_str())
    {
        rule.cond_fallback = true;
        return;
    }
    rule.cond_rhs_is_str = false;
    rule.cond_rhs_int = rnum;
    rule.cond_compiled = true;
}

bool EvalRuleConditionFast(BreakpointRule &rule, bool &out_evaluated)
{
    if (rule.cond_op == BreakpointRule::CondOp::None)
    {
        out_evaluated = !rule.cond_fallback;
        return true;
    }
    if (!rule.cond_compiled)
    {
        out_evaluated = false;
        return true;
    }

    bool is_int = false;
    int64_t iv = 0;
    std::string sv;
    if (rule.cached_var_ptr)
    {
        if (!ReadVarFast(rule.cached_var_ptr, rule.cached_attrib_off, is_int, iv, sv))
        {
            out_evaluated = false;
            return true;
        }
    }
    else if (_stricmp(rule.cond_lhs.c_str(), "A_TickCount") == 0)
    {
        is_int = true;
        iv = (int64_t)GetTickCount64();
    }
    else
    {
        if (!FindVarPtr(rule.cond_lhs, rule.cached_var_ptr, rule.cached_attrib_off) ||
            !ReadVarFast(rule.cached_var_ptr, rule.cached_attrib_off, is_int, iv, sv))
        {
            out_evaluated = false;
            return true;
        }
    }

    out_evaluated = true;
    if (rule.cond_rhs_is_str)
    {
        std::string actual = is_int ? std::to_string(iv) : sv;
        if (rule.cond_op == BreakpointRule::CondOp::Eq) return actual == rule.cond_rhs_str;
        if (rule.cond_op == BreakpointRule::CondOp::Ne) return actual != rule.cond_rhs_str;
        return false;
    }

    int64_t lnum = is_int ? iv : strtoll(sv.c_str(), nullptr, 0);
    int64_t rnum = rule.cond_rhs_int;
    switch (rule.cond_op)
    {
    case BreakpointRule::CondOp::Eq: return lnum == rnum;
    case BreakpointRule::CondOp::Ne: return lnum != rnum;
    case BreakpointRule::CondOp::Ge: return lnum >= rnum;
    case BreakpointRule::CondOp::Le: return lnum <= rnum;
    case BreakpointRule::CondOp::Gt: return lnum > rnum;
    case BreakpointRule::CondOp::Lt: return lnum < rnum;
    default: return true;
    }
}

std::string FormatLogpointMessage(const std::string &tmpl)
{
    if (tmpl.find('{') == std::string::npos)
        return tmpl;
    std::string out;
    out.reserve(tmpl.size() + 32);
    size_t pos = 0;
    while (pos < tmpl.size())
    {
        size_t ob = tmpl.find('{', pos);
        if (ob == std::string::npos)
        {
            out.append(tmpl, pos, std::string::npos);
            break;
        }
        out.append(tmpl, pos, ob - pos);
        size_t cb = tmpl.find('}', ob + 1);
        if (cb == std::string::npos)
        {
            out.append(tmpl, ob, std::string::npos);
            break;
        }
        std::string var = tmpl.substr(ob + 1, cb - ob - 1);
        bool is_int = false;
        int64_t iv = 0;
        std::string sv;
        if (TryEvalSimpleVar(var, is_int, iv, sv))
            out += is_int ? std::to_string(iv) : sv;
        else
            out += "{" + var + "}";
        pos = cb + 1;
    }
    return out;
}

bool CheckHitCondition(const std::string &hc, int64_t hv, uint64_t actual)
{
    if (hc.empty())
        return true;
    if (hc == "==") return (int64_t)actual == hv;
    if (hc == ">=") return (int64_t)actual >= hv;
    if (hc == "%") return hv > 0 && (actual % (uint64_t)hv) == 0;
    return true;
}

void PushLineEventFast(uint64_t now, uint32_t file_idx, uint32_t line_num, uint16_t depth)
{
    g_ring_writers.fetch_add(1, std::memory_order_seq_cst);
    if (!g_ring_reconfiguring.load(std::memory_order_seq_cst) && g_ring_data)
    {
        uint64_t seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        TraceEvent &slot = g_ring_data[(size_t)(seq - 1) & g_ring_mask];
        slot.qpc_tick = now;
        slot.file_index = file_idx;
        slot.line_number = line_num;
        slot.kind = (uint16_t)EventKind::Line;
        slot.stack_depth = depth;
        slot.aux = 0;
        std::atomic_thread_fence(std::memory_order_release);
        slot.seq = seq;
    }
    g_ring_writers.fetch_sub(1, std::memory_order_seq_cst);
}

void PushRingEvent(EventKind kind, uint32_t file_idx, uint32_t line_num,
                   uint16_t depth, uint32_t aux, const std::string &log_text)
{
    uint64_t now = QpcNow();
    std::lock_guard<std::mutex> lock(g_ring_mu);
    g_ring_writers.fetch_add(1, std::memory_order_seq_cst);
    if (!g_ring_reconfiguring.load(std::memory_order_seq_cst) && g_ring_data)
    {
        uint64_t seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        TraceEvent &slot = g_ring_data[(size_t)(seq - 1) & g_ring_mask];
        slot.qpc_tick = now;
        slot.file_index = file_idx;
        slot.line_number = line_num;
        slot.kind = (uint16_t)kind;
        slot.stack_depth = depth;
        if (!log_text.empty())
        {
            uint32_t lid = (uint32_t)g_log_texts.size();
            if (g_log_texts.size() < 65536)
                g_log_texts.push_back(log_text);
            slot.aux = lid;
        }
        else
        {
            slot.aux = aux;
        }
        std::atomic_thread_fence(std::memory_order_release);
        slot.seq = seq;
    }
    g_ring_writers.fetch_sub(1, std::memory_order_seq_cst);
}

int HandlePreExecLine(BYTE *aLine, bool call_orig, void *arg0, void *arg1)
{
    if (g_safepoint_bypass.load(std::memory_order_acquire))
        return 0;

    // 1. Honor any main-thread safepoint request immediately
    if (g_safepoint_req.load(std::memory_order_acquire))
    {
        PollAndRunSafepoint();
    }

    uint16_t file_idx = 0;
    uint32_t line_num = 0;
    void *bp_ptr = nullptr;
    if (aLine && SafeReadLineInfo(aLine, file_idx, line_num, bp_ptr))
    {
        t_cur_file_idx = file_idx;
        t_cur_line_num = line_num;
    }

    if (g_trace_enabled.load(std::memory_order_relaxed) && aLine)
    {
        uint64_t now = QpcNow();
        uint16_t depth = ReadStackDepthSafe();
        PushLineEventFast(now, file_idx, line_num, depth);

        LineProf *lp = nullptr;
        if (file_idx == 0 && line_num < kFastProfLines && !g_fast_prof.empty())
        {
            std::lock_guard<std::mutex> lock(g_prof_mu);
            lp = &g_fast_prof[line_num];
            lp->hits++;
            if (g_last_prof_ptr && now >= g_last_qpc)
                g_last_prof_ptr->qpc_ticks += (now - g_last_qpc);
            g_last_qpc = now;
            g_last_prof_ptr = lp;
        }
        else
        {
            uint64_t key = ((uint64_t)file_idx << 32) | (uint64_t)line_num;
            std::lock_guard<std::mutex> lock(g_prof_mu);
            lp = &g_prof[key];
            lp->hits++;
            if (g_last_prof_ptr && now >= g_last_qpc)
                g_last_prof_ptr->qpc_ticks += (now - g_last_qpc);
            g_last_qpc = now;
            g_last_prof_ptr = lp;
        }

        uint16_t prev_d = g_prev_depth.load(std::memory_order_relaxed);
        if (depth != prev_d)
        {
            g_prev_depth.store(depth, std::memory_order_relaxed);
            bool log_calls = g_trace_calls.load(std::memory_order_relaxed);
            if (depth > prev_d)
            {
                uint32_t c_cnt = 0;
                {
                    std::lock_guard<std::mutex> lock(g_prof_mu);
                    if (g_call_stack.size() < 256)
                        g_call_stack.push_back(CallFrame{file_idx, line_num, now, depth});
                    uint64_t fkey = ((uint64_t)file_idx << 32) | (uint64_t)line_num;
                    FuncProf &fp = g_func_prof[fkey];
                    fp.calls++;
                    if (depth > fp.max_depth)
                        fp.max_depth = depth;
                    c_cnt = (uint32_t)fp.calls;
                }
                if (log_calls)
                    PushRingEvent(EventKind::CallEnter, file_idx, line_num, depth, c_cnt, std::string());
            }
            else
            {
                std::vector<CallFrame> popped;
                {
                    std::lock_guard<std::mutex> lock(g_prof_mu);
                    while (!g_call_stack.empty() && g_call_stack.back().depth > depth)
                    {
                        CallFrame cf = g_call_stack.back();
                        g_call_stack.pop_back();
                        uint64_t fkey = ((uint64_t)cf.file_idx << 32) | (uint64_t)cf.entry_line;
                        if (now >= cf.enter_qpc)
                            g_func_prof[fkey].inclusive_ticks += (now - cf.enter_qpc);
                        popped.push_back(cf);
                    }
                }
                if (log_calls)
                {
                    for (const auto &cf : popped)
                        PushRingEvent(EventKind::CallLeave, cf.file_idx, cf.entry_line, depth, 0, std::string());
                }
            }
        }
    }

    // 2. Fast in-process breakpoint rule check (bloom-filtered + cached Var*)
    bool suppress_native_bp = false;
    if (g_has_any_rules.load(std::memory_order_acquire) && aLine &&
        (g_rule_line_mask.load(std::memory_order_relaxed) & (1ULL << (line_num & 63u))) != 0)
    {
        std::lock_guard<std::mutex> lock(g_rules_mu);
        auto it = g_rules_by_line.find(line_num);
        if (it != g_rules_by_line.end())
        {
            for (BreakpointRule &rule : it->second)
            {
                if (!rule.match_any_file && rule.file_index != file_idx)
                    continue;
                rule.hit_count++;
                if (rule.is_logpoint)
                {
                    uint16_t depth = ReadStackDepthSafe();
                    PushRingEvent(EventKind::Logpoint, file_idx, line_num, depth,
                                  (uint32_t)rule.bp_id, FormatLogpointMessage(rule.log_message));
                    suppress_native_bp = true;
                }
                else
                {
                    bool hit_ok = CheckHitCondition(rule.hit_condition, rule.hit_value, rule.hit_count);
                    bool cond_eval = false;
                    bool cond_ok = EvalRuleConditionFast(rule, cond_eval);
                    if (!hit_ok || (cond_eval && !cond_ok))
                        suppress_native_bp = true;
                    else
                    {
                        uint16_t depth = ReadStackDepthSafe();
                        PushRingEvent(EventKind::BreakpointHit, file_idx, line_num, depth,
                                      (uint32_t)rule.bp_id, std::string());
                    }
                }
            }
        }
    }

    uint64_t lc = g_line_counter.fetch_add(1, std::memory_order_relaxed);
    if (!call_orig)
    {
        if (g_fast_bypass.load(std::memory_order_relaxed) &&
            !bp_ptr && (lc & 0x3FFu) != 0)
        {
            if (g_layout.addr_m_curr_line && aLine && !g_layout.is_tls_debugger)
                SafeWritePtr(g_layout.addr_m_curr_line, &aLine, sizeof(aLine));
            return 0;
        }
    }

    // Temporarily mask native Breakpoint* if our rule says skip or logpoint
    void *saved_bp = nullptr;
    if (suppress_native_bp && bp_ptr && aLine)
    {
        saved_bp = bp_ptr;
        void *zero = nullptr;
        memcpy(aLine + g_layout.off_line_breakpoint, &zero, sizeof(zero));
    }

    int ret = 0;
    if (g_orig_pre_exec)
    {
#ifdef _WIN64
        typedef int (*OrigFn)(void *, void *);
        ret = ((OrigFn)g_orig_pre_exec)(arg0, arg1);
#else
        if (g_layout.pre_exec_abi == discovery::PreExecAbi::Stdcall1)
        {
            typedef int(__stdcall *OrigStd)(void *);
            ret = ((OrigStd)g_orig_pre_exec)(arg0);
        }
        else
        {
            typedef int(__fastcall *OrigFast)(void *, void *);
            ret = ((OrigFast)g_orig_pre_exec)(arg0, arg1);
        }
#endif
    }

    if (saved_bp && aLine)
    {
        memcpy(aLine + g_layout.off_line_breakpoint, &saved_bp, sizeof(saved_bp));
    }

    return ret;
}

#ifdef _WIN64
int Detour_PreExec_Rdx(void *rcx, void *rdx)
{
    return HandlePreExecLine((BYTE *)rdx, !g_fast_bypass.load(std::memory_order_relaxed), rcx, rdx);
}

int Detour_PreExec_Rcx(void *rcx, void *rdx)
{
    return HandlePreExecLine((BYTE *)rcx, !g_fast_bypass.load(std::memory_order_relaxed), rcx, rdx);
}
#else
int __stdcall Detour_PreExec_Stdcall1(void *aLine)
{
    return HandlePreExecLine((BYTE *)aLine, !g_fast_bypass.load(std::memory_order_relaxed), aLine, nullptr);
}

int __fastcall Detour_PreExec_FastcallRcx(void *ecx, void *edx)
{
    return HandlePreExecLine((BYTE *)ecx, !g_fast_bypass.load(std::memory_order_relaxed), ecx, edx);
}
#endif

// Opt-in Win32 / COM / DllCall boundary IAT tracing
constexpr uint32_t kWin32File = 1u;
constexpr uint32_t kWin32Window = 2u;
constexpr uint32_t kWin32Registry = 4u;
constexpr uint32_t kWin32Dll = 8u;
constexpr uint32_t kWin32Process = 16u;
constexpr uint32_t kWin32Com = 32u;
constexpr uint32_t kWin32All = 0x3Fu;

std::atomic<uint32_t> g_win32_mask{0};
thread_local bool t_in_win32 = false;
struct Win32IatBackup {
    void **slot = nullptr;
    void *orig = nullptr;
};
std::mutex g_win32_mu;
std::vector<Win32IatBackup> g_win32_backups;
bool g_win32_hooks_installed = false;

typedef HANDLE(WINAPI *CreateFileWFn)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef BOOL(WINAPI *DeleteFileWFn)(LPCWSTR);
typedef HWND(WINAPI *FindWindowWFn)(LPCWSTR, LPCWSTR);
typedef LRESULT(WINAPI *SendMessageWFn)(HWND, UINT, WPARAM, LPARAM);
typedef BOOL(WINAPI *PostMessageWFn)(HWND, UINT, WPARAM, LPARAM);
typedef LRESULT(WINAPI *SendMessageTimeoutWFn)(HWND, UINT, WPARAM, LPARAM, UINT, UINT, PDWORD_PTR);
typedef HWND(WINAPI *CreateWindowExWFn)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
typedef BOOL(WINAPI *ShowWindowFn)(HWND, int);
typedef UINT_PTR(WINAPI *SetTimerFn)(HWND, UINT_PTR, UINT, TIMERPROC);
typedef BOOL(WINAPI *KillTimerFn)(HWND, UINT_PTR);
typedef BOOL(WINAPI *RegisterHotKeyFn)(HWND, int, UINT, UINT);
typedef HHOOK(WINAPI *SetWindowsHookExWFn)(int, HOOKPROC, HINSTANCE, DWORD);
typedef UINT(WINAPI *SendInputFn)(UINT, LPINPUT, int);
typedef LSTATUS(APIENTRY *RegOpenKeyExWFn)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
typedef LSTATUS(APIENTRY *RegQueryValueExWFn)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LSTATUS(APIENTRY *RegSetValueExWFn)(HKEY, LPCWSTR, DWORD, DWORD, const BYTE *, DWORD);
typedef HMODULE(WINAPI *LoadLibraryWFn)(LPCWSTR);
typedef HMODULE(WINAPI *LoadLibraryExWFn)(LPCWSTR, HANDLE, DWORD);
typedef FARPROC(WINAPI *GetProcAddressFn)(HMODULE, LPCSTR);
typedef BOOL(WINAPI *CreateProcessWFn)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);
typedef DWORD(WINAPI *GetEnvironmentVariableWFn)(LPCWSTR, LPWSTR, DWORD);
typedef BOOL(WINAPI *SetEnvironmentVariableWFn)(LPCWSTR, LPCWSTR);
typedef BOOL(WINAPI *ShellExecuteExWFn)(SHELLEXECUTEINFOW *);
typedef HRESULT(STDAPICALLTYPE *CLSIDFromProgIDFn)(LPCOLESTR, LPCLSID);
typedef HRESULT(STDAPICALLTYPE *CoCreateInstanceFn)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);

CreateFileWFn g_orig_CreateFileW = nullptr;
DeleteFileWFn g_orig_DeleteFileW = nullptr;
FindWindowWFn g_orig_FindWindowW = nullptr;
SendMessageWFn g_orig_SendMessageW = nullptr;
PostMessageWFn g_orig_PostMessageW = nullptr;
SendMessageTimeoutWFn g_orig_SendMessageTimeoutW = nullptr;
CreateWindowExWFn g_orig_CreateWindowExW = nullptr;
ShowWindowFn g_orig_ShowWindow = nullptr;
SetTimerFn g_orig_SetTimer = nullptr;
KillTimerFn g_orig_KillTimer = nullptr;
RegisterHotKeyFn g_orig_RegisterHotKey = nullptr;
SetWindowsHookExWFn g_orig_SetWindowsHookExW = nullptr;
SendInputFn g_orig_SendInput = nullptr;
RegOpenKeyExWFn g_orig_RegOpenKeyExW = nullptr;
RegQueryValueExWFn g_orig_RegQueryValueExW = nullptr;
RegSetValueExWFn g_orig_RegSetValueExW = nullptr;
LoadLibraryWFn g_orig_LoadLibraryW = nullptr;
LoadLibraryExWFn g_orig_LoadLibraryExW = nullptr;
GetProcAddressFn g_orig_GetProcAddress = nullptr;
CreateProcessWFn g_orig_CreateProcessW = nullptr;
GetEnvironmentVariableWFn g_orig_GetEnvironmentVariableW = nullptr;
SetEnvironmentVariableWFn g_orig_SetEnvironmentVariableW = nullptr;
ShellExecuteExWFn g_orig_ShellExecuteExW = nullptr;
CLSIDFromProgIDFn g_orig_CLSIDFromProgID = nullptr;
CoCreateInstanceFn g_orig_CoCreateInstance = nullptr;

std::string FmtHex64(uint64_t v)
{
    char b[32];
    snprintf(b, sizeof(b), "0x%llX", (unsigned long long)v);
    return b;
}

std::string FmtHex32(uint32_t v)
{
    char b[24];
    snprintf(b, sizeof(b), "0x%X", (unsigned)v);
    return b;
}

std::string SafeWideStr(const wchar_t *p, size_t max_chars = 260)
{
    if ((uintptr_t)p < 0x10000u)
        return p ? ("#" + std::to_string((uintptr_t)p)) : std::string();
    std::vector<wchar_t> buf(max_chars, L'\0');
    if (!SafeCopyWideZ(p, buf.data(), max_chars))
        return std::string();
    return enc::WideToUtf8(buf.data());
}

std::string FmtGuid(const GUID *pg)
{
    GUID g{};
    if (!pg || !SafeReadPtr(pg, &g, sizeof(g)))
        return "{?}";
    char b[64];
    snprintf(b, sizeof(b), "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
             (unsigned long)g.Data1, (unsigned)g.Data2, (unsigned)g.Data3,
             (unsigned)g.Data4[0], (unsigned)g.Data4[1], (unsigned)g.Data4[2], (unsigned)g.Data4[3],
             (unsigned)g.Data4[4], (unsigned)g.Data4[5], (unsigned)g.Data4[6], (unsigned)g.Data4[7]);
    return b;
}

void EmitWin32CallDetail(const std::string &api, const std::string &args,
                         const std::string &ret_str, DWORD gle, uint64_t dt_ticks)
{
    uint32_t fi = 0, ln = 0;
    uint16_t dp = 0;
    GetCurrentLocation(fi, ln, dp);
    double us_scale = g_qpc_freq.QuadPart > 0 ? (1000000.0 / (double)g_qpc_freq.QuadPart) : 0.0;
    double dur_us = (double)dt_ticks * us_scale;

    std::string summary = api + "(" + args + ") -> " + ret_str;
    if (gle != 0)
        summary += " [gle=" + std::to_string((unsigned long)gle) + "]";

    uint64_t now = QpcNow();
    std::lock_guard<std::mutex> lock(g_ring_mu);
    g_ring_writers.fetch_add(1, std::memory_order_seq_cst);
    if (!g_ring_reconfiguring.load(std::memory_order_seq_cst) && g_ring_data)
    {
        uint64_t seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        TraceEvent &slot = g_ring_data[(size_t)(seq - 1) & g_ring_mask];
        slot.qpc_tick = now;
        slot.file_index = fi;
        slot.line_number = ln;
        slot.kind = (uint16_t)EventKind::Win32Call;
        slot.stack_depth = dp;
        uint32_t lid = (uint32_t)g_log_texts.size();
        if (g_log_texts.size() < 65536)
        {
            g_log_texts.push_back(summary);
            g_win32_details[lid] = Win32CallDetail{api, args, ret_str, gle, dur_us};
        }
        slot.aux = lid;
        std::atomic_thread_fence(std::memory_order_release);
        slot.seq = seq;
    }
    g_ring_writers.fetch_sub(1, std::memory_order_seq_cst);
}

struct Win32ReentrancyGuard {
    bool active = false;
    Win32ReentrancyGuard(uint32_t cat_bit)
    {
        if ((g_win32_mask.load(std::memory_order_relaxed) & cat_bit) && !t_in_win32)
        {
            t_in_win32 = true;
            active = true;
        }
    }
    ~Win32ReentrancyGuard()
    {
        if (active)
            t_in_win32 = false;
    }
};

HANDLE WINAPI Hook_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                               LPSECURITY_ATTRIBUTES lpSec, DWORD dwCreation, DWORD dwFlags, HANDLE hTpl)
{
    Win32ReentrancyGuard g(kWin32File);
    std::string args;
    if (g.active)
        args = SafeWideStr(lpFileName) + ", access=" + FmtHex32(dwDesiredAccess) + ", disp=" + std::to_string((unsigned)dwCreation);
    uint64_t t0 = g.active ? QpcNow() : 0;
    HANDLE ret = g_orig_CreateFileW
                     ? g_orig_CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSec, dwCreation, dwFlags, hTpl)
                     : INVALID_HANDLE_VALUE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("CreateFileW", args,
                            (ret == INVALID_HANDLE_VALUE) ? "INVALID_HANDLE_VALUE" : FmtHex64((uintptr_t)ret),
                            gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

BOOL WINAPI Hook_DeleteFileW(LPCWSTR lpFileName)
{
    Win32ReentrancyGuard g(kWin32File);
    std::string args;
    if (g.active)
        args = SafeWideStr(lpFileName);
    uint64_t t0 = g.active ? QpcNow() : 0;
    BOOL ret = g_orig_DeleteFileW ? g_orig_DeleteFileW(lpFileName) : FALSE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("DeleteFileW", args, ret ? "TRUE" : "FALSE", gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

HWND WINAPI Hook_FindWindowW(LPCWSTR cls, LPCWSTR title)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = SafeWideStr(cls, 128) + ", " + SafeWideStr(title, 128);
    uint64_t t0 = g.active ? QpcNow() : 0;
    HWND ret = g_orig_FindWindowW ? g_orig_FindWindowW(cls, title) : nullptr;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("FindWindowW", args, FmtHex64((uintptr_t)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

LRESULT WINAPI Hook_SendMessageW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hwnd) + ", " + FmtHex32(msg) + ", " + FmtHex64((uint64_t)wp) + ", " + FmtHex64((uint64_t)lp);
    uint64_t t0 = g.active ? QpcNow() : 0;
    LRESULT ret = g_orig_SendMessageW ? g_orig_SendMessageW(hwnd, msg, wp, lp) : 0;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("SendMessageW", args, std::to_string((long long)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

BOOL WINAPI Hook_PostMessageW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hwnd) + ", " + FmtHex32(msg) + ", " + FmtHex64((uint64_t)wp);
    uint64_t t0 = g.active ? QpcNow() : 0;
    BOOL ret = g_orig_PostMessageW ? g_orig_PostMessageW(hwnd, msg, wp, lp) : FALSE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("PostMessageW", args, ret ? "TRUE" : "FALSE", gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

LRESULT WINAPI Hook_SendMessageTimeoutW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT flags, UINT to, PDWORD_PTR res)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hwnd) + ", " + FmtHex32(msg) + ", to=" + std::to_string((unsigned)to);
    uint64_t t0 = g.active ? QpcNow() : 0;
    LRESULT ret = g_orig_SendMessageTimeoutW ? g_orig_SendMessageTimeoutW(hwnd, msg, wp, lp, flags, to, res) : 0;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("SendMessageTimeoutW", args, std::to_string((long long)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

HWND WINAPI Hook_CreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR title, DWORD style,
                                  int x, int y, int w, int h, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = SafeWideStr(cls, 96) + ", " + SafeWideStr(title, 128) + ", style=" + FmtHex32(style);
    uint64_t t0 = g.active ? QpcNow() : 0;
    HWND ret = g_orig_CreateWindowExW ? g_orig_CreateWindowExW(ex, cls, title, style, x, y, w, h, parent, menu, inst, param) : nullptr;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("CreateWindowExW", args, FmtHex64((uintptr_t)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

BOOL WINAPI Hook_ShowWindow(HWND hwnd, int cmd)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hwnd) + ", cmd=" + std::to_string(cmd);
    uint64_t t0 = g.active ? QpcNow() : 0;
    BOOL ret = g_orig_ShowWindow ? g_orig_ShowWindow(hwnd, cmd) : FALSE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("ShowWindow", args, ret ? "TRUE" : "FALSE", gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

UINT_PTR WINAPI Hook_SetTimer(HWND hwnd, UINT_PTR id, UINT elapse, TIMERPROC fn)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hwnd) + ", id=" + std::to_string((unsigned long long)id) + ", ms=" + std::to_string((unsigned)elapse);
    uint64_t t0 = g.active ? QpcNow() : 0;
    UINT_PTR ret = g_orig_SetTimer ? g_orig_SetTimer(hwnd, id, elapse, fn) : 0;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("SetTimer", args, std::to_string((unsigned long long)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

BOOL WINAPI Hook_KillTimer(HWND hwnd, UINT_PTR id)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hwnd) + ", id=" + std::to_string((unsigned long long)id);
    uint64_t t0 = g.active ? QpcNow() : 0;
    BOOL ret = g_orig_KillTimer ? g_orig_KillTimer(hwnd, id) : FALSE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("KillTimer", args, ret ? "TRUE" : "FALSE", gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

BOOL WINAPI Hook_RegisterHotKey(HWND hwnd, int id, UINT mod, UINT vk)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = "id=" + std::to_string(id) + ", mod=" + FmtHex32(mod) + ", vk=" + FmtHex32(vk);
    uint64_t t0 = g.active ? QpcNow() : 0;
    BOOL ret = g_orig_RegisterHotKey ? g_orig_RegisterHotKey(hwnd, id, mod, vk) : FALSE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("RegisterHotKey", args, ret ? "TRUE" : "FALSE", gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

HHOOK WINAPI Hook_SetWindowsHookExW(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD tid)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = "idHook=" + std::to_string(idHook) + ", tid=" + std::to_string((unsigned long)tid);
    uint64_t t0 = g.active ? QpcNow() : 0;
    HHOOK ret = g_orig_SetWindowsHookExW ? g_orig_SetWindowsHookExW(idHook, lpfn, hmod, tid) : nullptr;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("SetWindowsHookExW", args, FmtHex64((uintptr_t)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

UINT WINAPI Hook_SendInput(UINT cInputs, LPINPUT pInputs, int cbSize)
{
    Win32ReentrancyGuard g(kWin32Window);
    std::string args;
    if (g.active)
        args = "count=" + std::to_string((unsigned)cInputs);
    uint64_t t0 = g.active ? QpcNow() : 0;
    UINT ret = g_orig_SendInput ? g_orig_SendInput(cInputs, pInputs, cbSize) : 0;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("SendInput", args, std::to_string((unsigned)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

LSTATUS APIENTRY Hook_RegOpenKeyExW(HKEY hk, LPCWSTR subkey, DWORD opts, REGSAM sam, PHKEY res)
{
    Win32ReentrancyGuard g(kWin32Registry);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hk) + ", " + SafeWideStr(subkey) + ", sam=" + FmtHex32((uint32_t)sam);
    uint64_t t0 = g.active ? QpcNow() : 0;
    LSTATUS ret = g_orig_RegOpenKeyExW ? g_orig_RegOpenKeyExW(hk, subkey, opts, sam, res) : ERROR_FILE_NOT_FOUND;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("RegOpenKeyExW", args, std::to_string((long)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

LSTATUS APIENTRY Hook_RegQueryValueExW(HKEY hk, LPCWSTR valName, LPDWORD resv, LPDWORD type, LPBYTE data, LPDWORD cb)
{
    Win32ReentrancyGuard g(kWin32Registry);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hk) + ", " + SafeWideStr(valName, 160);
    uint64_t t0 = g.active ? QpcNow() : 0;
    LSTATUS ret = g_orig_RegQueryValueExW ? g_orig_RegQueryValueExW(hk, valName, resv, type, data, cb) : ERROR_FILE_NOT_FOUND;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("RegQueryValueExW", args, std::to_string((long)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

LSTATUS APIENTRY Hook_RegSetValueExW(HKEY hk, LPCWSTR valName, DWORD resv, DWORD type, const BYTE *data, DWORD cb)
{
    Win32ReentrancyGuard g(kWin32Registry);
    std::string args;
    if (g.active)
        args = FmtHex64((uintptr_t)hk) + ", " + SafeWideStr(valName, 160) + ", type=" + std::to_string((unsigned)type) + ", bytes=" + std::to_string((unsigned)cb);
    uint64_t t0 = g.active ? QpcNow() : 0;
    LSTATUS ret = g_orig_RegSetValueExW ? g_orig_RegSetValueExW(hk, valName, resv, type, data, cb) : ERROR_ACCESS_DENIED;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("RegSetValueExW", args, std::to_string((long)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

HMODULE WINAPI Hook_LoadLibraryW(LPCWSTR name)
{
    Win32ReentrancyGuard g(kWin32Dll);
    std::string args;
    if (g.active)
        args = SafeWideStr(name);
    uint64_t t0 = g.active ? QpcNow() : 0;
    HMODULE ret = g_orig_LoadLibraryW ? g_orig_LoadLibraryW(name) : nullptr;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("LoadLibraryW", args, FmtHex64((uintptr_t)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

HMODULE WINAPI Hook_LoadLibraryExW(LPCWSTR name, HANDLE hf, DWORD flags)
{
    Win32ReentrancyGuard g(kWin32Dll);
    std::string args;
    if (g.active)
        args = SafeWideStr(name) + ", flags=" + FmtHex32(flags);
    uint64_t t0 = g.active ? QpcNow() : 0;
    HMODULE ret = g_orig_LoadLibraryExW ? g_orig_LoadLibraryExW(name, hf, flags) : nullptr;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("LoadLibraryExW", args, FmtHex64((uintptr_t)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

FARPROC WINAPI Hook_GetProcAddress(HMODULE mod, LPCSTR proc)
{
    Win32ReentrancyGuard g(kWin32Dll);
    std::string args;
    if (g.active)
    {
        std::string pname;
        if ((uintptr_t)proc <= 0xFFFFu)
            pname = "#" + std::to_string((unsigned)(uintptr_t)proc);
        else
        {
            char abuf[160]{};
            SafeCopyAnsiZ(proc, abuf, _countof(abuf));
            pname = abuf;
        }
        args = FmtHex64((uintptr_t)mod) + ", " + pname;
    }
    uint64_t t0 = g.active ? QpcNow() : 0;
    FARPROC ret = g_orig_GetProcAddress ? g_orig_GetProcAddress(mod, proc) : nullptr;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("GetProcAddress", args, FmtHex64((uintptr_t)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

BOOL WINAPI Hook_CreateProcessW(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
                                BOOL inh, DWORD flags, LPVOID env, LPCWSTR cwd, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi)
{
    Win32ReentrancyGuard g(kWin32Process);
    std::string args;
    if (g.active)
        args = "app=" + SafeWideStr(app, 180) + ", cmd=" + SafeWideStr(cmd, 240);
    uint64_t t0 = g.active ? QpcNow() : 0;
    BOOL ret = g_orig_CreateProcessW ? g_orig_CreateProcessW(app, cmd, pa, ta, inh, flags, env, cwd, si, pi) : FALSE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("CreateProcessW", args, ret ? "TRUE" : "FALSE", gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

DWORD WINAPI Hook_GetEnvironmentVariableW(LPCWSTR name, LPWSTR buf, DWORD sz)
{
    Win32ReentrancyGuard g(kWin32Process);
    std::string args;
    if (g.active)
        args = SafeWideStr(name, 128);
    uint64_t t0 = g.active ? QpcNow() : 0;
    DWORD ret = g_orig_GetEnvironmentVariableW ? g_orig_GetEnvironmentVariableW(name, buf, sz) : 0;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        std::string rstr = (ret > 0 && buf && ret < sz) ? ("\"" + SafeWideStr(buf, 128) + "\"") : std::to_string((unsigned long)ret);
        EmitWin32CallDetail("GetEnvironmentVariableW", args, rstr, gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

BOOL WINAPI Hook_SetEnvironmentVariableW(LPCWSTR name, LPCWSTR val)
{
    Win32ReentrancyGuard g(kWin32Process);
    std::string args;
    if (g.active)
        args = SafeWideStr(name, 128) + " = " + SafeWideStr(val, 160);
    uint64_t t0 = g.active ? QpcNow() : 0;
    BOOL ret = g_orig_SetEnvironmentVariableW ? g_orig_SetEnvironmentVariableW(name, val) : FALSE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("SetEnvironmentVariableW", args, ret ? "TRUE" : "FALSE", gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

BOOL WINAPI Hook_ShellExecuteExW(SHELLEXECUTEINFOW *sei)
{
    Win32ReentrancyGuard g(kWin32Process);
    std::string args;
    if (g.active && sei)
    {
        SHELLEXECUTEINFOW copy{};
        if (SafeReadPtr(sei, &copy, sizeof(copy)))
            args = SafeWideStr(copy.lpVerb, 32) + " " + SafeWideStr(copy.lpFile, 180) + " " + SafeWideStr(copy.lpParameters, 120);
    }
    uint64_t t0 = g.active ? QpcNow() : 0;
    BOOL ret = g_orig_ShellExecuteExW ? g_orig_ShellExecuteExW(sei) : FALSE;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("ShellExecuteExW", args, ret ? "TRUE" : "FALSE", gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

HRESULT STDAPICALLTYPE Hook_CLSIDFromProgID(LPCOLESTR progid, LPCLSID pclsid)
{
    Win32ReentrancyGuard g(kWin32Com);
    std::string args;
    if (g.active)
        args = SafeWideStr(progid, 160);
    uint64_t t0 = g.active ? QpcNow() : 0;
    HRESULT ret = g_orig_CLSIDFromProgID ? g_orig_CLSIDFromProgID(progid, pclsid) : E_FAIL;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        std::string rstr = FmtHex32((uint32_t)ret);
        if (SUCCEEDED(ret) && pclsid)
            rstr += " " + FmtGuid(pclsid);
        EmitWin32CallDetail("CLSIDFromProgID", args, rstr, gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

HRESULT STDAPICALLTYPE Hook_CoCreateInstance(REFCLSID rclsid, LPUNKNOWN outer, DWORD ctx, REFIID riid, LPVOID *ppv)
{
    Win32ReentrancyGuard g(kWin32Com);
    std::string args;
    if (g.active)
        args = FmtGuid(&rclsid) + ", ctx=" + FmtHex32(ctx) + ", iid=" + FmtGuid(&riid);
    uint64_t t0 = g.active ? QpcNow() : 0;
    HRESULT ret = g_orig_CoCreateInstance ? g_orig_CoCreateInstance(rclsid, outer, ctx, riid, ppv) : E_FAIL;
    if (g.active)
    {
        DWORD gle = GetLastError();
        uint64_t t1 = QpcNow();
        EmitWin32CallDetail("CoCreateInstance", args, FmtHex32((uint32_t)ret), gle, (t1 >= t0 ? t1 - t0 : 0));
        SetLastError(gle);
    }
    return ret;
}

#ifdef _WIN64
void *Detour_PreThrow(void *a, void *b, void *c, void *d)
{
    if (g_trace_enabled.load(std::memory_order_relaxed))
    {
        uint32_t fi = 0, ln = 0;
        uint16_t dp = 0;
        GetCurrentLocation(fi, ln, dp);
        PushRingEvent(EventKind::Throw, fi, ln, dp, 0, "throw");
    }
    typedef void *(*OrigThrowFn)(void *, void *, void *, void *);
    return g_orig_pre_throw ? ((OrigThrowFn)g_orig_pre_throw)(a, b, c, d) : nullptr;
}
#endif

void PatchWin32Slot(void **slot, void *hook_fn, void **orig_out)
{
    if (!slot || !hook_fn)
        return;
    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old_prot))
        return;
    void *prev = *slot;
    if (prev != hook_fn)
    {
        if (orig_out && !*orig_out)
            *orig_out = prev;
        g_win32_backups.push_back(Win32IatBackup{slot, prev});
        *slot = hook_fn;
    }
    VirtualProtect(slot, sizeof(void *), old_prot, &old_prot);
}

void PatchWin32Module(HMODULE mod)
{
    if (!mod)
        return;
    BYTE *base = (BYTE *)mod;
    auto *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return;

    auto *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress);
    for (; imp->Name; ++imp)
    {
        const char *dll = (const char *)(base + imp->Name);
        bool k32 = (_stricmp(dll, "kernel32.dll") == 0 ||
                    _strnicmp(dll, "api-ms-win-core-file-", 21) == 0 ||
                    _strnicmp(dll, "api-ms-win-core-libraryloader-", 30) == 0 ||
                    _strnicmp(dll, "api-ms-win-core-processthreads-", 31) == 0 ||
                    _strnicmp(dll, "api-ms-win-core-processenvironment-", 35) == 0);
        bool u32 = (_stricmp(dll, "user32.dll") == 0);
        bool adv = (_stricmp(dll, "advapi32.dll") == 0 ||
                    _strnicmp(dll, "api-ms-win-core-registry-", 25) == 0);
        bool sh32 = (_stricmp(dll, "shell32.dll") == 0);
        bool ole = (_stricmp(dll, "ole32.dll") == 0 ||
                    _strnicmp(dll, "api-ms-win-core-com-", 20) == 0);
        if (!k32 && !u32 && !adv && !sh32 && !ole)
            continue;
        auto *oft = (IMAGE_THUNK_DATA *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto *ft = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData; ++oft, ++ft)
        {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            const char *fn = (const char *)((IMAGE_IMPORT_BY_NAME *)(base + oft->u1.AddressOfData))->Name;
            void **slot = (void **)&ft->u1.Function;
            if (k32)
            {
                if (strcmp(fn, "CreateFileW") == 0) PatchWin32Slot(slot, (void *)&Hook_CreateFileW, (void **)&g_orig_CreateFileW);
                else if (strcmp(fn, "DeleteFileW") == 0) PatchWin32Slot(slot, (void *)&Hook_DeleteFileW, (void **)&g_orig_DeleteFileW);
                else if (strcmp(fn, "LoadLibraryW") == 0) PatchWin32Slot(slot, (void *)&Hook_LoadLibraryW, (void **)&g_orig_LoadLibraryW);
                else if (strcmp(fn, "LoadLibraryExW") == 0) PatchWin32Slot(slot, (void *)&Hook_LoadLibraryExW, (void **)&g_orig_LoadLibraryExW);
                else if (strcmp(fn, "GetProcAddress") == 0) PatchWin32Slot(slot, (void *)&Hook_GetProcAddress, (void **)&g_orig_GetProcAddress);
                else if (strcmp(fn, "CreateProcessW") == 0) PatchWin32Slot(slot, (void *)&Hook_CreateProcessW, (void **)&g_orig_CreateProcessW);
                else if (strcmp(fn, "GetEnvironmentVariableW") == 0) PatchWin32Slot(slot, (void *)&Hook_GetEnvironmentVariableW, (void **)&g_orig_GetEnvironmentVariableW);
                else if (strcmp(fn, "SetEnvironmentVariableW") == 0) PatchWin32Slot(slot, (void *)&Hook_SetEnvironmentVariableW, (void **)&g_orig_SetEnvironmentVariableW);
            }
            else if (u32)
            {
                if (strcmp(fn, "FindWindowW") == 0) PatchWin32Slot(slot, (void *)&Hook_FindWindowW, (void **)&g_orig_FindWindowW);
                else if (strcmp(fn, "SendMessageW") == 0) PatchWin32Slot(slot, (void *)&Hook_SendMessageW, (void **)&g_orig_SendMessageW);
                else if (strcmp(fn, "PostMessageW") == 0) PatchWin32Slot(slot, (void *)&Hook_PostMessageW, (void **)&g_orig_PostMessageW);
                else if (strcmp(fn, "SendMessageTimeoutW") == 0) PatchWin32Slot(slot, (void *)&Hook_SendMessageTimeoutW, (void **)&g_orig_SendMessageTimeoutW);
                else if (strcmp(fn, "CreateWindowExW") == 0) PatchWin32Slot(slot, (void *)&Hook_CreateWindowExW, (void **)&g_orig_CreateWindowExW);
                else if (strcmp(fn, "ShowWindow") == 0) PatchWin32Slot(slot, (void *)&Hook_ShowWindow, (void **)&g_orig_ShowWindow);
                else if (strcmp(fn, "SetTimer") == 0) PatchWin32Slot(slot, (void *)&Hook_SetTimer, (void **)&g_orig_SetTimer);
                else if (strcmp(fn, "KillTimer") == 0) PatchWin32Slot(slot, (void *)&Hook_KillTimer, (void **)&g_orig_KillTimer);
                else if (strcmp(fn, "RegisterHotKey") == 0) PatchWin32Slot(slot, (void *)&Hook_RegisterHotKey, (void **)&g_orig_RegisterHotKey);
                else if (strcmp(fn, "SetWindowsHookExW") == 0) PatchWin32Slot(slot, (void *)&Hook_SetWindowsHookExW, (void **)&g_orig_SetWindowsHookExW);
                else if (strcmp(fn, "SendInput") == 0) PatchWin32Slot(slot, (void *)&Hook_SendInput, (void **)&g_orig_SendInput);
            }
            else if (adv)
            {
                if (strcmp(fn, "RegOpenKeyExW") == 0) PatchWin32Slot(slot, (void *)&Hook_RegOpenKeyExW, (void **)&g_orig_RegOpenKeyExW);
                else if (strcmp(fn, "RegQueryValueExW") == 0) PatchWin32Slot(slot, (void *)&Hook_RegQueryValueExW, (void **)&g_orig_RegQueryValueExW);
                else if (strcmp(fn, "RegSetValueExW") == 0) PatchWin32Slot(slot, (void *)&Hook_RegSetValueExW, (void **)&g_orig_RegSetValueExW);
            }
            else if (sh32)
            {
                if (strcmp(fn, "ShellExecuteExW") == 0) PatchWin32Slot(slot, (void *)&Hook_ShellExecuteExW, (void **)&g_orig_ShellExecuteExW);
            }
            else if (ole)
            {
                if (strcmp(fn, "CLSIDFromProgID") == 0) PatchWin32Slot(slot, (void *)&Hook_CLSIDFromProgID, (void **)&g_orig_CLSIDFromProgID);
                else if (strcmp(fn, "CoCreateInstance") == 0) PatchWin32Slot(slot, (void *)&Hook_CoCreateInstance, (void **)&g_orig_CoCreateInstance);
            }
        }
    }
}

void EnsureWin32HooksInstalled()
{
    std::lock_guard<std::mutex> lock(g_win32_mu);
    if (g_win32_hooks_installed)
        return;
    PatchWin32Module(GetModuleHandleW(nullptr));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE)
    {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me))
        {
            do
            {
                size_t mlen = wcslen(me.szModule);
                if (mlen >= 14 &&
                    _wcsnicmp(me.szModule, L"AutoHotkey", 10) == 0 &&
                    _wcsicmp(me.szModule + mlen - 4, L".dll") == 0)
                {
                    PatchWin32Module((HMODULE)me.modBaseAddr);
                }
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }
    g_win32_hooks_installed = true;
}

void UninstallWin32Hooks()
{
    g_win32_mask.store(0);
    std::lock_guard<std::mutex> lock(g_win32_mu);
    if (!g_win32_hooks_installed)
        return;
    for (auto it = g_win32_backups.rbegin(); it != g_win32_backups.rend(); ++it)
    {
        DWORD old_prot = 0;
        if (VirtualProtect(it->slot, sizeof(void *), PAGE_READWRITE, &old_prot))
        {
            *it->slot = it->orig;
            VirtualProtect(it->slot, sizeof(void *), old_prot, &old_prot);
        }
    }
    g_win32_backups.clear();
    g_orig_CreateFileW = nullptr;
    g_orig_DeleteFileW = nullptr;
    g_orig_LoadLibraryW = nullptr;
    g_orig_LoadLibraryExW = nullptr;
    g_orig_GetProcAddress = nullptr;
    g_orig_CreateProcessW = nullptr;
    g_orig_GetEnvironmentVariableW = nullptr;
    g_orig_SetEnvironmentVariableW = nullptr;
    g_orig_FindWindowW = nullptr;
    g_orig_SendMessageW = nullptr;
    g_orig_PostMessageW = nullptr;
    g_orig_SendMessageTimeoutW = nullptr;
    g_orig_CreateWindowExW = nullptr;
    g_orig_ShowWindow = nullptr;
    g_orig_SetTimer = nullptr;
    g_orig_KillTimer = nullptr;
    g_orig_RegisterHotKey = nullptr;
    g_orig_SetWindowsHookExW = nullptr;
    g_orig_SendInput = nullptr;
    g_orig_RegOpenKeyExW = nullptr;
    g_orig_RegQueryValueExW = nullptr;
    g_orig_RegSetValueExW = nullptr;
    g_orig_ShellExecuteExW = nullptr;
    g_orig_CLSIDFromProgID = nullptr;
    g_orig_CoCreateInstance = nullptr;
    g_win32_hooks_installed = false;
}

void ReconfigureRingLocked(uint32_t cap, bool clear_logs)
{
    g_ring_reconfiguring.store(true, std::memory_order_seq_cst);
    while (g_ring_writers.load(std::memory_order_seq_cst) > 0)
        YieldProcessor();
    g_ring.assign(cap, TraceEvent{});
    g_ring_data = g_ring.data();
    g_ring_mask = cap - 1;
    if (clear_logs)
    {
        g_log_texts.clear();
        g_win32_details.clear();
    }
    g_seq.store(0, std::memory_order_release);
    g_ring_reconfiguring.store(false, std::memory_order_seq_cst);
}

void RebuildRuleMaskLocked()
{
    uint64_t mask = 0;
    bool any = false;
    for (const auto &kv : g_rules_by_line)
    {
        if (!kv.second.empty())
        {
            any = true;
            mask |= (1ULL << (kv.first & 63u));
        }
    }
    g_rule_line_mask.store(mask, std::memory_order_release);
    g_has_any_rules.store(any, std::memory_order_release);
}

} // namespace

bool Initialize(const discovery::TargetLayout &layout, bool trace_enabled,
                uint32_t ring_capacity, bool fast_bypass)
{
    g_layout = layout;
    QueryPerformanceFrequency(&g_qpc_freq);
    g_safepoint_done_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    {
        std::lock_guard<std::mutex> lock(g_prof_mu);
        g_fast_prof.assign(kFastProfLines, LineProf{});
        g_prof.clear();
        g_func_prof.clear();
        g_call_stack.clear();
        g_prev_depth.store(0, std::memory_order_relaxed);
        g_last_prof_ptr = nullptr;
        g_last_qpc = 0;
    }

    uint32_t cap = NextPow2(ring_capacity ? ring_capacity : 262144u);
    {
        std::lock_guard<std::mutex> lock(g_ring_mu);
        ReconfigureRingLocked(cap, true);
    }
    g_trace_enabled.store(trace_enabled);
    g_fast_bypass.store(fast_bypass);

    if (!layout.fn_pre_exec_line)
        return false;

    void *detour = nullptr;
#ifdef _WIN64
    if (layout.pre_exec_abi == discovery::PreExecAbi::RcxOnly)
        detour = (void *)&Detour_PreExec_Rcx;
    else if (layout.pre_exec_abi == discovery::PreExecAbi::RdxLine)
        detour = (void *)&Detour_PreExec_Rdx;
#else
    if (layout.pre_exec_abi == discovery::PreExecAbi::Stdcall1)
        detour = (void *)&Detour_PreExec_Stdcall1;
    else if (layout.pre_exec_abi == discovery::PreExecAbi::FastcallRcx)
        detour = (void *)&Detour_PreExec_FastcallRcx;
#endif

    if (!detour)
        return false;

    if (!hook::Install(layout.fn_pre_exec_line, detour, &g_orig_pre_exec, g_pre_exec_hook))
        return false;

#ifdef _WIN64
    if (layout.fn_pre_throw)
        hook::Install(layout.fn_pre_throw, (void *)&Detour_PreThrow, &g_orig_pre_throw, g_pre_throw_hook);
#endif

    g_initialized.store(true);
    return true;
}

void Shutdown()
{
    g_trace_enabled.store(false);
    g_fast_bypass.store(false);
    UninstallWin32Hooks();
    if (g_pre_throw_hook.active)
        hook::Remove(g_pre_throw_hook);
    if (g_pre_exec_hook.active)
        hook::Remove(g_pre_exec_hook);
    g_initialized.store(false);
    {
        std::lock_guard<std::mutex> lock(g_ring_mu);
        g_ring_reconfiguring.store(true, std::memory_order_seq_cst);
        while (g_ring_writers.load(std::memory_order_seq_cst) > 0)
            YieldProcessor();
        g_ring_data = nullptr;
        g_ring_reconfiguring.store(false, std::memory_order_seq_cst);
    }
    {
        std::lock_guard<std::mutex> lock(g_sp_mu);
        g_sp_queue.clear();
        g_safepoint_req.store(false, std::memory_order_release);
    }
    if (g_safepoint_done_ev)
    {
        CloseHandle(g_safepoint_done_ev);
        g_safepoint_done_ev = nullptr;
    }
    DWORD tls_idx = g_probe_tls_idx;
    if (tls_idx != TLS_OUT_OF_INDEXES)
    {
        if (InterlockedCompareExchange((volatile LONG *)&g_probe_tls_idx,
                                       (LONG)TLS_OUT_OF_INDEXES, (LONG)tls_idx) == (LONG)tls_idx)
        {
            TlsFree(tls_idx);
        }
    }
}

void SetFastBypass(bool enable)
{
    g_fast_bypass.store(enable);
}

void Control(bool enabled, bool clear, uint32_t new_capacity)
{
    if (clear)
    {
        {
            std::lock_guard<std::mutex> lock(g_ring_mu);
            uint32_t cap = new_capacity ? NextPow2(new_capacity) : (uint32_t)g_ring.size();
            if (cap == 0) cap = 262144u;
            ReconfigureRingLocked(cap, true);
        }
        {
            std::lock_guard<std::mutex> lock(g_prof_mu);
            std::fill(g_fast_prof.begin(), g_fast_prof.end(), LineProf{});
            g_prof.clear();
            g_func_prof.clear();
            g_call_stack.clear();
            g_prev_depth.store(0, std::memory_order_relaxed);
            g_last_prof_ptr = nullptr;
            g_last_qpc = 0;
        }
    }
    else if (new_capacity > 0)
    {
        std::lock_guard<std::mutex> lock(g_ring_mu);
        uint32_t cap = NextPow2(new_capacity);
        ReconfigureRingLocked(cap, false);
    }
    g_trace_enabled.store(enabled);
}

void SetBreakpointRule(const BreakpointRule &rule_in)
{
    BreakpointRule rule = rule_in;
    rule.file_lower = enc::ToLowerAscii(rule.file_lower);
    if (rule.file_lower.empty())
        rule.match_any_file = true;
    else
    {
        // Resolve matching file_index if already loaded
        std::vector<std::string> files = GetAllSourceFiles();
        bool matched = false;
        for (size_t i = 0; i < files.size(); ++i)
        {
            if (enc::ToLowerAscii(files[i]) == rule.file_lower)
            {
                rule.file_index = (uint32_t)i;
                matched = true;
                break;
            }
        }
        if (!matched)
            rule.match_any_file = true;
    }
    CompileRuleCondition(rule);

    std::lock_guard<std::mutex> lock(g_rules_mu);
    auto &vec = g_rules_by_line[rule.line_number];
    for (auto &existing : vec)
    {
        if (existing.bp_id == rule.bp_id)
        {
            existing = std::move(rule);
            RebuildRuleMaskLocked();
            return;
        }
    }
    vec.push_back(std::move(rule));
    RebuildRuleMaskLocked();
}

void RemoveBreakpointRule(int bp_id)
{
    std::lock_guard<std::mutex> lock(g_rules_mu);
    for (auto it = g_rules_by_line.begin(); it != g_rules_by_line.end(); )
    {
        auto &vec = it->second;
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [bp_id](const BreakpointRule &r) { return r.bp_id == bp_id; }),
                  vec.end());
        if (vec.empty())
            it = g_rules_by_line.erase(it);
        else
            ++it;
    }
    RebuildRuleMaskLocked();
}

void RecordExternalEvent(EventKind kind, uint32_t file_index, uint32_t line_number,
                         uint16_t stack_depth, uint32_t aux, const std::string &log_text)
{
    PushRingEvent(kind, file_index, line_number, stack_depth, aux, log_text);
}

void QueueAsyncSafepoint(SafepointFn fn, void *ctx)
{
    if (!fn)
        return;
    std::lock_guard<std::mutex> lock(g_sp_mu);
    g_sp_queue.push_back(QueuedSafepoint{fn, ctx, nullptr});
    g_safepoint_req.store(true, std::memory_order_release);
}

bool PollAndRunSafepoint()
{
    if (!g_safepoint_req.load(std::memory_order_acquire))
        return false;
    bool ran_any = false;
    for (;;)
    {
        QueuedSafepoint item;
        {
            std::lock_guard<std::mutex> lock(g_sp_mu);
            if (g_sp_queue.empty())
            {
                g_safepoint_req.store(false, std::memory_order_release);
                break;
            }
            item = g_sp_queue.front();
            g_sp_queue.pop_front();
            if (g_sp_queue.empty())
                g_safepoint_req.store(false, std::memory_order_release);
        }
        ran_any = true;
        if (item.fn)
            item.fn(item.ctx);
        if (item.done_ev)
        {
            SetEvent(item.done_ev);
            CloseHandle(item.done_ev);
        }
    }
    return ran_any;
}

void SetSafepointBypass(bool enable)
{
    g_safepoint_bypass.store(enable, std::memory_order_release);
}

bool RequestSafepoint(SafepointFn fn, void *ctx, DWORD timeout_ms)
{
    if (!fn)
        return false;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev)
        return false;
    HANDLE dup_ev = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), ev, GetCurrentProcess(), &dup_ev, 0, FALSE, DUPLICATE_SAME_ACCESS))
    {
        CloseHandle(ev);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_sp_mu);
        g_sp_queue.push_back(QueuedSafepoint{fn, ctx, dup_ev});
        g_safepoint_req.store(true, std::memory_order_release);
    }
    DWORD w = WaitForSingleObject(ev, timeout_ms);
    CloseHandle(ev);
    return w == WAIT_OBJECT_0;
}

void SetWin32CategoriesMask(uint32_t mask)
{
    mask &= kWin32All;
    if (mask != 0)
        EnsureWin32HooksInstalled();
    g_win32_mask.store(mask, std::memory_order_release);
}

void SetWin32Categories(const std::vector<std::string> &categories)
{
    uint32_t mask = 0;
    for (const std::string &c : categories)
    {
        std::string low = enc::ToLowerAscii(c);
        if (low == "all") mask |= kWin32All;
        else if (low == "file") mask |= kWin32File;
        else if (low == "window") mask |= kWin32Window;
        else if (low == "registry") mask |= kWin32Registry;
        else if (low == "dll") mask |= kWin32Dll;
        else if (low == "process") mask |= kWin32Process;
        else if (low == "com") mask |= kWin32Com;
    }
    SetWin32CategoriesMask(mask);
}

void SetTraceCalls(bool enable)
{
    g_trace_calls.store(enable, std::memory_order_release);
}

bool SafeReadBytes(const void *addr, void *out, size_t sz)
{
    return SafeReadPtr(addr, out, sz);
}

bool SafeWriteBytes(void *addr, const void *src, size_t sz)
{
    return SafeWritePtr(addr, src, sz);
}

bool SafeCopyWide(const wchar_t *src, wchar_t *dst, size_t max_chars)
{
    return SafeCopyWideZ(src, dst, max_chars);
}

bool IsInsideSafeProbe()
{
    DWORD idx = g_probe_tls_idx;
    if (idx == TLS_OUT_OF_INDEXES)
        return false;
    return (intptr_t)TlsGetValue(idx) > 0;
}

void GetCurrentLocation(uint32_t &out_file_idx, uint32_t &out_line_num, uint16_t &out_depth)
{
    out_file_idx = t_cur_file_idx;
    out_line_num = t_cur_line_num;
    out_depth = ReadStackDepthSafe();
    if (!g_layout.addr_m_curr_line)
        return;
    BYTE *line = nullptr;
    if (!SafeReadPtr(g_layout.addr_m_curr_line, &line, sizeof(line)) || !line)
        return;
    uint16_t fi = 0;
    uint32_t ln = 0;
    if (SafeReadPtr(line + g_layout.off_line_file_index, &fi, sizeof(fi)))
        out_file_idx = fi;
    if (SafeReadPtr(line + g_layout.off_line_line_number, &ln, sizeof(ln)))
        out_line_num = ln;
}

std::string GetSourceFilePath(uint32_t file_index)
{
    return ReadSourceFileSafe(file_index);
}

std::vector<std::string> GetAllSourceFiles()
{
    std::vector<std::string> out;
    if (!g_layout.addr_s_source_file)
        return out;
    for (uint32_t i = 0; i < 512; ++i)
    {
        std::string s = ReadSourceFileSafe(i);
        if (s.empty())
            break;
        out.push_back(std::move(s));
    }
    return out;
}

json::Value ReadTraceJson(uint64_t since_seq, size_t max_events,
                          const std::string &file_filter, int kind_filter)
{
    std::vector<std::string> files = GetAllSourceFiles();
    std::string f_low = enc::ToLowerAscii(file_filter);
    if (max_events == 0)
        max_events = 200;

    std::vector<TraceEvent> collected;
    std::vector<std::string> logs_copy;
    std::unordered_map<uint32_t, Win32CallDetail> details_copy;
    uint64_t total_seq = 0;
    uint64_t oldest_seq = 0;
    {
        std::lock_guard<std::mutex> lock(g_ring_mu);
        total_seq = g_seq.load(std::memory_order_acquire);
        uint64_t cap = g_ring.size();
        oldest_seq = (total_seq > cap) ? (total_seq - cap + 1) : 1;
        uint64_t start_seq = since_seq > oldest_seq ? since_seq : oldest_seq;
        if (total_seq >= start_seq && cap > 0)
        {
            if (kind_filter <= 0 && f_low.empty() && (total_seq - start_seq + 1) > max_events)
                start_seq = total_seq - max_events + 1;

            collected.reserve(max_events < 4096 ? max_events : 4096);
            if (kind_filter > 0 || !f_low.empty())
            {
                for (uint64_t s = total_seq; ; --s)
                {
                    const size_t idx = (size_t)(s - 1) & g_ring_mask;
                    const volatile uint64_t *seq_ptr = &g_ring[idx].seq;
                    uint64_t s1 = *seq_ptr;
                    std::atomic_thread_fence(std::memory_order_acquire);
                    const TraceEvent ev = g_ring[idx];
                    std::atomic_thread_fence(std::memory_order_acquire);
                    uint64_t s2 = *seq_ptr;
                    if (s1 == s && s2 == s &&
                        (kind_filter <= 0 || ev.kind == (uint16_t)kind_filter) &&
                        (f_low.empty() || ev.file_index >= files.size() ||
                         enc::ToLowerAscii(files[ev.file_index]).find(f_low) != std::string::npos))
                    {
                        collected.push_back(ev);
                        if (collected.size() >= max_events)
                            break;
                    }
                    if (s <= start_seq)
                        break;
                }
                std::reverse(collected.begin(), collected.end());
            }
            else
            {
                for (uint64_t s = start_seq; s <= total_seq; ++s)
                {
                    const size_t idx = (size_t)(s - 1) & g_ring_mask;
                    const volatile uint64_t *seq_ptr = &g_ring[idx].seq;
                    uint64_t s1 = *seq_ptr;
                    std::atomic_thread_fence(std::memory_order_acquire);
                    const TraceEvent ev = g_ring[idx];
                    std::atomic_thread_fence(std::memory_order_acquire);
                    uint64_t s2 = *seq_ptr;
                    if (s1 != s || s2 != s)
                        continue;
                    collected.push_back(ev);
                }
            }
        }
        logs_copy = g_log_texts;
        details_copy = g_win32_details;
    }

    if (collected.size() > max_events)
        collected.erase(collected.begin(), collected.end() - max_events);

    double us_scale = g_qpc_freq.QuadPart > 0 ? (1000000.0 / (double)g_qpc_freq.QuadPart) : 0.0;
    uint64_t base_qpc = collected.empty() ? 0 : collected[0].qpc_tick;

    json::Value arr = json::Value::Array();
    for (const auto &ev : collected)
    {
        json::Value o = json::Value::Object();
        o.Set("seq", json::Value::Int((int64_t)ev.seq));
        o.Set("tUs", json::Value::Double((double)(ev.qpc_tick - base_qpc) * us_scale));
        o.Set("fileIndex", json::Value::Int((int64_t)ev.file_index));
        if (ev.file_index < files.size())
            o.Set("file", json::Value::String(files[ev.file_index]));
        o.Set("line", json::Value::Int((int64_t)ev.line_number));
        o.Set("depth", json::Value::Int((int64_t)ev.stack_depth));
        const char *kname = "line";
        if (ev.kind == (uint16_t)EventKind::Logpoint) kname = "logpoint";
        else if (ev.kind == (uint16_t)EventKind::BreakpointHit) kname = "breakpoint";
        else if (ev.kind == (uint16_t)EventKind::Throw) kname = "throw";
        else if (ev.kind == (uint16_t)EventKind::Watchpoint) kname = "watchpoint";
        else if (ev.kind == (uint16_t)EventKind::Win32Call) kname = "win32";
        else if (ev.kind == (uint16_t)EventKind::CallEnter) kname = "call_enter";
        else if (ev.kind == (uint16_t)EventKind::CallLeave) kname = "call_leave";
        o.Set("kind", json::Value::String(kname));
        if ((ev.kind == (uint16_t)EventKind::Logpoint ||
             ev.kind == (uint16_t)EventKind::Throw ||
             ev.kind == (uint16_t)EventKind::Watchpoint ||
             ev.kind == (uint16_t)EventKind::Win32Call) &&
            ev.aux < logs_copy.size())
        {
            o.Set("message", json::Value::String(logs_copy[ev.aux]));
            if (ev.kind == (uint16_t)EventKind::Win32Call)
            {
                auto dit = details_copy.find(ev.aux);
                if (dit != details_copy.end())
                {
                    o.Set("api", json::Value::String(dit->second.api));
                    o.Set("args", json::Value::String(dit->second.args));
                    o.Set("ret", json::Value::String(dit->second.ret_str));
                    o.Set("lastError", json::Value::Int((int64_t)dit->second.last_error));
                    o.Set("durationUs", json::Value::Double(dit->second.duration_us));
                }
            }
        }
        else if (ev.aux != 0)
        {
            o.Set("aux", json::Value::Int((int64_t)ev.aux));
        }
        arr.Push(std::move(o));
    }

    json::Value files_arr = json::Value::Array();
    for (const auto &f : files)
        files_arr.Push(json::Value::String(f));

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("enabled", json::Value::Bool(g_trace_enabled.load()));
    out.Set("totalEvents", json::Value::Int((int64_t)total_seq));
    out.Set("oldestAvailableSeq", json::Value::Int((int64_t)oldest_seq));
    out.Set("files", std::move(files_arr));
    out.Set("events", std::move(arr));
    return out;
}

json::Value GetProfileJson()
{
    std::vector<std::string> files = GetAllSourceFiles();
    double us_scale = g_qpc_freq.QuadPart > 0 ? (1000000.0 / (double)g_qpc_freq.QuadPart) : 0.0;

    struct Row {
        uint32_t file_idx;
        uint32_t line;
        uint64_t hits;
        double us;
    };
    std::vector<Row> rows;
    uint64_t total_hits = 0;
    double total_us = 0.0;

    struct CallRow {
        uint32_t file_idx;
        uint32_t entry_line;
        uint64_t calls;
        double inclusive_us;
        uint16_t max_depth;
    };
    std::vector<CallRow> call_rows;
    uint64_t now_qpc = QpcNow();

    {
        std::lock_guard<std::mutex> lock(g_prof_mu);
        rows.reserve(g_prof.size() + 64);
        for (size_t ln = 0; ln < g_fast_prof.size(); ++ln)
        {
            if (g_fast_prof[ln].hits == 0)
                continue;
            double us = (double)g_fast_prof[ln].qpc_ticks * us_scale;
            rows.push_back(Row{0u, (uint32_t)ln, g_fast_prof[ln].hits, us});
            total_hits += g_fast_prof[ln].hits;
            total_us += us;
        }
        for (const auto &kv : g_prof)
        {
            uint32_t fi = (uint32_t)(kv.first >> 32);
            uint32_t ln = (uint32_t)(kv.first & 0xFFFFFFFFu);
            double us = (double)kv.second.qpc_ticks * us_scale;
            rows.push_back(Row{fi, ln, kv.second.hits, us});
            total_hits += kv.second.hits;
            total_us += us;
        }
        std::unordered_map<uint64_t, uint64_t> active_ticks;
        for (const auto &cf : g_call_stack)
        {
            if (now_qpc >= cf.enter_qpc)
            {
                uint64_t fkey = ((uint64_t)cf.file_idx << 32) | (uint64_t)cf.entry_line;
                active_ticks[fkey] += (now_qpc - cf.enter_qpc);
            }
        }
        call_rows.reserve(g_func_prof.size());
        for (const auto &kv : g_func_prof)
        {
            uint64_t ticks = kv.second.inclusive_ticks;
            auto it = active_ticks.find(kv.first);
            if (it != active_ticks.end())
                ticks += it->second;
            call_rows.push_back(CallRow{
                (uint32_t)(kv.first >> 32),
                (uint32_t)(kv.first & 0xFFFFFFFFu),
                kv.second.calls,
                (double)ticks * us_scale,
                kv.second.max_depth
            });
        }
    }

    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
        if (a.hits != b.hits) return a.hits > b.hits;
        return a.us > b.us;
    });
    std::sort(call_rows.begin(), call_rows.end(), [](const CallRow &a, const CallRow &b) {
        if (a.inclusive_us != b.inclusive_us) return a.inclusive_us > b.inclusive_us;
        return a.calls > b.calls;
    });

    json::Value hotspots = json::Value::Array();
    std::unordered_map<uint32_t, std::vector<int64_t>> covered_by_file;
    for (size_t i = 0; i < rows.size(); ++i)
    {
        covered_by_file[rows[i].file_idx].push_back((int64_t)rows[i].line);
        if (i < 200)
        {
            json::Value r = json::Value::Object();
            r.Set("fileIndex", json::Value::Int((int64_t)rows[i].file_idx));
            if (rows[i].file_idx < files.size())
                r.Set("file", json::Value::String(files[rows[i].file_idx]));
            r.Set("line", json::Value::Int((int64_t)rows[i].line));
            r.Set("hits", json::Value::Int((int64_t)rows[i].hits));
            r.Set("exclusiveUs", json::Value::Double(rows[i].us));
            hotspots.Push(std::move(r));
        }
    }

    json::Value call_hotspots = json::Value::Array();
    for (size_t i = 0; i < call_rows.size() && i < 100; ++i)
    {
        json::Value r = json::Value::Object();
        r.Set("fileIndex", json::Value::Int((int64_t)call_rows[i].file_idx));
        if (call_rows[i].file_idx < files.size())
            r.Set("file", json::Value::String(files[call_rows[i].file_idx]));
        r.Set("entryLine", json::Value::Int((int64_t)call_rows[i].entry_line));
        r.Set("calls", json::Value::Int((int64_t)call_rows[i].calls));
        r.Set("inclusiveUs", json::Value::Double(call_rows[i].inclusive_us));
        r.Set("maxDepth", json::Value::Int((int64_t)call_rows[i].max_depth));
        call_hotspots.Push(std::move(r));
    }

    json::Value coverage = json::Value::Object();
    for (auto &kv : covered_by_file)
    {
        std::sort(kv.second.begin(), kv.second.end());
        json::Value lines_arr = json::Value::Array();
        for (int64_t ln : kv.second)
            lines_arr.Push(json::Value::Int(ln));
        std::string fname = kv.first < files.size() ? files[kv.first] : ("file#" + std::to_string(kv.first));
        coverage.Set(fname, std::move(lines_arr));
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("totalLineExecutions", json::Value::Int((int64_t)total_hits));
    out.Set("totalMeasuredUs", json::Value::Double(total_us));
    out.Set("uniqueLinesExecuted", json::Value::Int((int64_t)rows.size()));
    out.Set("hotspots", std::move(hotspots));
    out.Set("callHotspots", std::move(call_hotspots));
    out.Set("coveredLinesByFile", std::move(coverage));
    return out;
}

json::Value GetLastEventsForCrash(size_t max_events)
{
    json::Value res = ReadTraceJson(0, max_events, std::string(), 0);
    if (const json::Value *evs = res.find("events"))
        return *evs;
    return json::Value::Array();
}

} // namespace tracer
