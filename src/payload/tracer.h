// In-process execution flight recorder, line profiler, and fast breakpoint engine.
// Hooks Debugger::PreExecLine cleanly across x64 & x86 ABIs.

#pragma once

#include "../common/json.h"
#include "discovery.h"
#include "trampoline.h"

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace tracer {

enum class EventKind : uint16_t {
    Line = 1,
    Logpoint = 2,
    BreakpointHit = 3,
    Throw = 4,
    Watchpoint = 5,
    Win32Call = 6,
    CallEnter = 7,
    CallLeave = 8
};

#pragma pack(push, 8)
struct TraceEvent {
    uint64_t seq;
    uint64_t qpc_tick;
    uint32_t file_index;
    uint32_t line_number;
    uint16_t kind;
    uint16_t stack_depth;
    uint32_t aux;
};
#pragma pack(pop)

struct BreakpointRule {
    enum class CondOp { None, Eq, Ne, Ge, Le, Gt, Lt };

    int bp_id = 0;
    uint32_t file_index = 0;
    bool match_any_file = false;
    std::string file_lower;
    uint32_t line_number = 0;
    bool is_logpoint = false;
    std::string log_message;
    std::string hit_condition; // "", "==", ">=", "%"
    int64_t hit_value = 0;
    std::string condition;     // e.g. "i == 42"
    uint64_t hit_count = 0;

    // Pre-parsed fast condition & cached Var* for zero-scan loop checks
    CondOp cond_op = CondOp::None;
    bool cond_compiled = false;
    bool cond_fallback = false;
    std::string cond_lhs;
    bool cond_rhs_is_str = false;
    int64_t cond_rhs_int = 0;
    std::string cond_rhs_str;
    BYTE *cached_var_ptr = nullptr;
    size_t cached_attrib_off = 0;
};

using SafepointFn = void (*)(void *ctx);

bool Initialize(const discovery::TargetLayout &layout, bool trace_enabled,
                uint32_t ring_capacity, bool fast_bypass);
void Shutdown();

void SetFastBypass(bool enable);
void Control(bool enabled, bool clear, uint32_t new_capacity);

// Breakpoint rule management (called from IPC thread)
void SetBreakpointRule(const BreakpointRule &rule);
void RemoveBreakpointRule(int bp_id);

// Record custom events (used by veh_guard watchpoints and Win32 tracer in Phase 5)
void RecordExternalEvent(EventKind kind, uint32_t file_index, uint32_t line_number,
                         uint16_t stack_depth, uint32_t aux, const std::string &log_text = std::string());

// Safepoint hook for Phase 4 main-thread memory snapshots
bool RequestSafepoint(SafepointFn fn, void *ctx, DWORD timeout_ms = 2000);
void QueueAsyncSafepoint(SafepointFn fn, void *ctx);
bool PollAndRunSafepoint();
void SetSafepointBypass(bool enable);

// Opt-in Win32 / COM / DllCall boundary IAT tracing ("file", "window", "registry", "dll", "process", "com", "all", "none")
void SetWin32Categories(const std::vector<std::string> &categories);
void SetWin32CategoriesMask(uint32_t mask);
void SetTraceCalls(bool enable);

// SEH-safe variable read / write helpers shared with inspector & eval_bridge
bool SafeReadBytes(const void *addr, void *out, size_t sz);
bool SafeWriteBytes(void *addr, const void *src, size_t sz);
bool SafeCopyWide(const wchar_t *src, wchar_t *dst, size_t max_chars);
bool IsInsideSafeProbe();

// Queries
json::Value ReadTraceJson(uint64_t since_seq, size_t max_events,
                          const std::string &file_filter, int kind_filter);
json::Value GetProfileJson();
json::Value GetLastEventsForCrash(size_t max_events);

// Returns current AHK (file_index, line_number) and stack depth safely.
void GetCurrentLocation(uint32_t &out_file_idx, uint32_t &out_line_num, uint16_t &out_depth);
std::string GetSourceFilePath(uint32_t file_index);
std::vector<std::string> GetAllSourceFiles();

} // namespace tracer
