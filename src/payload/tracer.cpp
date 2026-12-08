// In-process execution flight recorder, line profiler, and fast breakpoint engine.

#include "tracer.h"
#include "../common/encoding.h"

#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace tracer {

namespace {

discovery::TargetLayout g_layout;
hook::InlineHook g_pre_exec_hook;
void *g_orig_pre_exec = nullptr;

std::atomic<bool> g_initialized{false};
std::atomic<bool> g_trace_enabled{false};
std::atomic<bool> g_fast_bypass{false};
std::atomic<uint64_t> g_seq{0};
std::atomic<uint64_t> g_line_counter{0};

// Ring buffer (mutex-free single/multi-writer fast path via writer counter + seq release fence)
std::mutex g_ring_mu;
std::vector<TraceEvent> g_ring;
TraceEvent *g_ring_data = nullptr;
uint32_t g_ring_mask = 0;
std::atomic<bool> g_ring_reconfiguring{false};
std::atomic<int32_t> g_ring_writers{0};
std::vector<std::string> g_log_texts;

// Per-(file_index, line_number) profiler stats: flat O(1) array for file 0 lines < 16384
constexpr size_t kFastProfLines = 16384;
struct LineProf {
    uint64_t hits = 0;
    uint64_t qpc_ticks = 0;
};
std::vector<LineProf> g_fast_prof;
std::mutex g_prof_mu;
std::unordered_map<uint64_t, LineProf> g_prof;
uint64_t g_last_qpc = 0;
LineProf *g_last_prof_ptr = nullptr;
LARGE_INTEGER g_qpc_freq{};

// Fast breakpoint rules keyed by line_number -> vector of rules + 64-bit line bloom mask
std::mutex g_rules_mu;
std::unordered_map<uint32_t, std::vector<BreakpointRule>> g_rules_by_line;
std::atomic<bool> g_has_any_rules{false};
std::atomic<uint64_t> g_rule_line_mask{0};

// Safepoint synchronization for Phase 4
std::atomic<bool> g_safepoint_req{false};
std::atomic<bool> g_safepoint_bypass{false};
SafepointFn g_safepoint_fn = nullptr;
void *g_safepoint_ctx = nullptr;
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
    g_ring_writers.fetch_add(1, std::memory_order_acq_rel);
    if (!g_ring_reconfiguring.load(std::memory_order_acquire) && g_ring_data)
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
    g_ring_writers.fetch_sub(1, std::memory_order_release);
}

void PushRingEvent(EventKind kind, uint32_t file_idx, uint32_t line_num,
                   uint16_t depth, uint32_t aux, const std::string &log_text)
{
    uint64_t now = QpcNow();
    uint64_t seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;

    std::lock_guard<std::mutex> lock(g_ring_mu);
    if (g_ring_data)
    {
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
    if (aLine)
        SafeReadLineInfo(aLine, file_idx, line_num, bp_ptr);

    if (g_trace_enabled.load(std::memory_order_relaxed) && aLine)
    {
        uint64_t now = QpcNow();
        uint16_t depth = ReadStackDepthSafe();
        PushLineEventFast(now, file_idx, line_num, depth);

        LineProf *lp = nullptr;
        if (file_idx == 0 && line_num < kFastProfLines && !g_fast_prof.empty())
        {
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

// Opt-in Win32 / DllCall boundary IAT tracing
constexpr uint32_t kWin32File = 1u;
constexpr uint32_t kWin32Window = 2u;
constexpr uint32_t kWin32Registry = 4u;
constexpr uint32_t kWin32Dll = 8u;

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
typedef HWND(WINAPI *FindWindowWFn)(LPCWSTR, LPCWSTR);
typedef LRESULT(WINAPI *SendMessageWFn)(HWND, UINT, WPARAM, LPARAM);
typedef LSTATUS(APIENTRY *RegOpenKeyExWFn)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
typedef HMODULE(WINAPI *LoadLibraryWFn)(LPCWSTR);
typedef HMODULE(WINAPI *LoadLibraryExWFn)(LPCWSTR, HANDLE, DWORD);

CreateFileWFn g_orig_CreateFileW = nullptr;
FindWindowWFn g_orig_FindWindowW = nullptr;
SendMessageWFn g_orig_SendMessageW = nullptr;
RegOpenKeyExWFn g_orig_RegOpenKeyExW = nullptr;
LoadLibraryWFn g_orig_LoadLibraryW = nullptr;
LoadLibraryExWFn g_orig_LoadLibraryExW = nullptr;

void EmitWin32Call(const std::string &summary)
{
    uint32_t fi = 0, ln = 0;
    uint16_t dp = 0;
    GetCurrentLocation(fi, ln, dp);
    PushRingEvent(EventKind::Win32Call, fi, ln, dp, 0, summary);
}

HANDLE WINAPI Hook_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                               LPSECURITY_ATTRIBUTES lpSec, DWORD dwCreation, DWORD dwFlags, HANDLE hTpl)
{
    if ((g_win32_mask.load(std::memory_order_relaxed) & kWin32File) && !t_in_win32)
    {
        t_in_win32 = true;
        wchar_t buf[260]{};
        if (SafeCopyWideZ(lpFileName, buf, _countof(buf)))
            EmitWin32Call("CreateFileW(" + enc::WideToUtf8(buf) + ")");
        t_in_win32 = false;
    }
    return g_orig_CreateFileW
               ? g_orig_CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSec, dwCreation, dwFlags, hTpl)
               : INVALID_HANDLE_VALUE;
}

HWND WINAPI Hook_FindWindowW(LPCWSTR cls, LPCWSTR title)
{
    if ((g_win32_mask.load(std::memory_order_relaxed) & kWin32Window) && !t_in_win32)
    {
        t_in_win32 = true;
        wchar_t cbuf[128]{}, tbuf[128]{};
        SafeCopyWideZ(cls, cbuf, _countof(cbuf));
        SafeCopyWideZ(title, tbuf, _countof(tbuf));
        EmitWin32Call("FindWindowW(" + enc::WideToUtf8(cbuf) + ", " + enc::WideToUtf8(tbuf) + ")");
        t_in_win32 = false;
    }
    return g_orig_FindWindowW ? g_orig_FindWindowW(cls, title) : nullptr;
}

LRESULT WINAPI Hook_SendMessageW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if ((g_win32_mask.load(std::memory_order_relaxed) & kWin32Window) && !t_in_win32)
    {
        t_in_win32 = true;
        char b[96];
        snprintf(b, sizeof(b), "SendMessageW(0x%llX, 0x%X)", (unsigned long long)(uintptr_t)hwnd, (unsigned)msg);
        EmitWin32Call(b);
        t_in_win32 = false;
    }
    return g_orig_SendMessageW ? g_orig_SendMessageW(hwnd, msg, wp, lp) : 0;
}

LSTATUS APIENTRY Hook_RegOpenKeyExW(HKEY hk, LPCWSTR subkey, DWORD opts, REGSAM sam, PHKEY res)
{
    if ((g_win32_mask.load(std::memory_order_relaxed) & kWin32Registry) && !t_in_win32)
    {
        t_in_win32 = true;
        wchar_t buf[256]{};
        SafeCopyWideZ(subkey, buf, _countof(buf));
        EmitWin32Call("RegOpenKeyExW(" + enc::WideToUtf8(buf) + ")");
        t_in_win32 = false;
    }
    return g_orig_RegOpenKeyExW ? g_orig_RegOpenKeyExW(hk, subkey, opts, sam, res) : ERROR_FILE_NOT_FOUND;
}

HMODULE WINAPI Hook_LoadLibraryW(LPCWSTR name)
{
    if ((g_win32_mask.load(std::memory_order_relaxed) & kWin32Dll) && !t_in_win32)
    {
        t_in_win32 = true;
        wchar_t buf[260]{};
        if (SafeCopyWideZ(name, buf, _countof(buf)))
            EmitWin32Call("LoadLibraryW(" + enc::WideToUtf8(buf) + ")");
        t_in_win32 = false;
    }
    return g_orig_LoadLibraryW ? g_orig_LoadLibraryW(name) : nullptr;
}

HMODULE WINAPI Hook_LoadLibraryExW(LPCWSTR name, HANDLE hf, DWORD flags)
{
    if ((g_win32_mask.load(std::memory_order_relaxed) & kWin32Dll) && !t_in_win32)
    {
        t_in_win32 = true;
        wchar_t buf[260]{};
        if (SafeCopyWideZ(name, buf, _countof(buf)))
            EmitWin32Call("LoadLibraryExW(" + enc::WideToUtf8(buf) + ")");
        t_in_win32 = false;
    }
    return g_orig_LoadLibraryExW ? g_orig_LoadLibraryExW(name, hf, flags) : nullptr;
}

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
                    _strnicmp(dll, "api-ms-win-core-libraryloader-", 30) == 0);
        bool u32 = (_stricmp(dll, "user32.dll") == 0);
        bool adv = (_stricmp(dll, "advapi32.dll") == 0 ||
                    _strnicmp(dll, "api-ms-win-core-registry-", 25) == 0);
        if (!k32 && !u32 && !adv)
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
                else if (strcmp(fn, "LoadLibraryW") == 0) PatchWin32Slot(slot, (void *)&Hook_LoadLibraryW, (void **)&g_orig_LoadLibraryW);
                else if (strcmp(fn, "LoadLibraryExW") == 0) PatchWin32Slot(slot, (void *)&Hook_LoadLibraryExW, (void **)&g_orig_LoadLibraryExW);
            }
            else if (u32)
            {
                if (strcmp(fn, "FindWindowW") == 0) PatchWin32Slot(slot, (void *)&Hook_FindWindowW, (void **)&g_orig_FindWindowW);
                else if (strcmp(fn, "SendMessageW") == 0) PatchWin32Slot(slot, (void *)&Hook_SendMessageW, (void **)&g_orig_SendMessageW);
            }
            else if (adv)
            {
                if (strcmp(fn, "RegOpenKeyExW") == 0) PatchWin32Slot(slot, (void *)&Hook_RegOpenKeyExW, (void **)&g_orig_RegOpenKeyExW);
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
    g_win32_hooks_installed = false;
}

void ReconfigureRingLocked(uint32_t cap, bool clear_logs)
{
    g_ring_reconfiguring.store(true, std::memory_order_release);
    while (g_ring_writers.load(std::memory_order_acquire) > 0)
        YieldProcessor();
    g_ring.assign(cap, TraceEvent{});
    g_ring_data = g_ring.data();
    g_ring_mask = cap - 1;
    if (clear_logs)
        g_log_texts.clear();
    g_seq.store(0, std::memory_order_release);
    g_ring_reconfiguring.store(false, std::memory_order_release);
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

    g_initialized.store(true);
    return true;
}

void Shutdown()
{
    g_trace_enabled.store(false);
    g_fast_bypass.store(false);
    UninstallWin32Hooks();
    if (g_pre_exec_hook.active)
        hook::Remove(g_pre_exec_hook);
    g_initialized.store(false);
    {
        std::lock_guard<std::mutex> lock(g_ring_mu);
        g_ring_reconfiguring.store(true, std::memory_order_release);
        while (g_ring_writers.load(std::memory_order_acquire) > 0)
            YieldProcessor();
        g_ring_data = nullptr;
        g_ring_reconfiguring.store(false, std::memory_order_release);
    }
    if (g_safepoint_done_ev)
    {
        CloseHandle(g_safepoint_done_ev);
        g_safepoint_done_ev = nullptr;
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
    g_safepoint_fn = fn;
    g_safepoint_ctx = ctx;
    g_safepoint_req.store(true, std::memory_order_release);
}

bool PollAndRunSafepoint()
{
    if (!g_safepoint_req.exchange(false, std::memory_order_acq_rel))
        return false;
    SafepointFn fn = g_safepoint_fn;
    void *ctx = g_safepoint_ctx;
    if (fn)
        fn(ctx);
    if (g_safepoint_done_ev)
        SetEvent(g_safepoint_done_ev);
    return true;
}

void SetSafepointBypass(bool enable)
{
    g_safepoint_bypass.store(enable, std::memory_order_release);
}

bool RequestSafepoint(SafepointFn fn, void *ctx, DWORD timeout_ms)
{
    if (!g_safepoint_done_ev)
        return false;
    ResetEvent(g_safepoint_done_ev);
    g_safepoint_fn = fn;
    g_safepoint_ctx = ctx;
    g_safepoint_req.store(true, std::memory_order_release);
    DWORD w = WaitForSingleObject(g_safepoint_done_ev, timeout_ms);
    if (w == WAIT_OBJECT_0)
        return true;
    g_safepoint_req.store(false, std::memory_order_release);
    return false;
}

void SetWin32Categories(const std::vector<std::string> &categories)
{
    uint32_t mask = 0;
    for (const std::string &c : categories)
    {
        std::string low = enc::ToLowerAscii(c);
        if (low == "all") mask |= (kWin32File | kWin32Window | kWin32Registry | kWin32Dll);
        else if (low == "file") mask |= kWin32File;
        else if (low == "window") mask |= kWin32Window;
        else if (low == "registry") mask |= kWin32Registry;
        else if (low == "dll") mask |= kWin32Dll;
    }
    if (mask != 0)
        EnsureWin32HooksInstalled();
    g_win32_mask.store(mask, std::memory_order_release);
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
    out_file_idx = 0;
    out_line_num = 0;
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
                    const TraceEvent ev = g_ring[(size_t)(s - 1) & g_ring_mask];
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (ev.seq == s &&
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
                    const TraceEvent ev = g_ring[(size_t)(s - 1) & g_ring_mask];
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (ev.seq != s)
                        continue;
                    collected.push_back(ev);
                }
            }
        }
        logs_copy = g_log_texts;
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
        o.Set("kind", json::Value::String(kname));
        if ((ev.kind == (uint16_t)EventKind::Logpoint ||
             ev.kind == (uint16_t)EventKind::Watchpoint ||
             ev.kind == (uint16_t)EventKind::Win32Call) &&
            ev.aux < logs_copy.size())
        {
            o.Set("message", json::Value::String(logs_copy[ev.aux]));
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
    }

    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
        if (a.hits != b.hits) return a.hits > b.hits;
        return a.us > b.us;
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
