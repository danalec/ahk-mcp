// 3-Tier clean-room symbol & layout discovery for unmodified AutoHotkey targets.
// Tier 1: Verified JSON profile matched by SHA-256 or (timestamp, bits).
// Tier 2: Dynamic in-memory PE/.rdata/.text XRef scanner.
// Tier 3: Capability bitmap for safe graceful degradation.

#pragma once

#include "../common/json.h"
#include "../common/pe_info.h"

#include <windows.h>
#include <cstdint>
#include <map>
#include <string>

namespace discovery {

enum class PreExecAbi {
    Unknown,
    RcxOnly,      // x64 LTCG: Line* in RCX
    RdxLine,      // x64: this in RCX (or unused), Line* in RDX
    Stdcall1,     // x86: Line* at [ESP+4]
    FastcallRcx   // x86 LTCG: Line* in ECX
};

struct Capabilities {
    bool dbgp = false;
    bool iat_dialogs = false;
    bool veh_crash = false;
    bool mem_trace = false;
    bool mem_symbols = false;
    bool hw_watchpoints = false;
    bool live_attach = false;
    bool validate_hook = false;
    bool eval = false;
};

struct TargetLayout {
    BYTE *module_base = nullptr;
    size_t image_size = 0;
    int bits = 64;
    bool profile_matched = false;
    std::string profile_name;

    // Discovered code addresses (VA in current process)
    void *fn_pre_exec_line = nullptr;
    PreExecAbi pre_exec_abi = PreExecAbi::Unknown;
    void *fn_enter_break_state = nullptr;
    void *fn_leave_function = nullptr;
    void *fn_pre_throw = nullptr;
    void *fn_connect = nullptr;
    std::map<std::string, void *> dbgp_commands;

    // Discovered data addresses (VA in current process)
    void *addr_g_script = nullptr;
    bool g_script_is_ptr = false;
    void *addr_m_socket = nullptr;
    void *addr_m_curr_line = nullptr;
    void *addr_s_source_file = nullptr;
    void *addr_s_source_file_count = nullptr;
    bool is_tls_debugger = false;
    bool has_attach_msg = false;

    // Struct offsets
    size_t off_line_file_index = 2;
    size_t off_line_line_number = 4;
    size_t off_line_next_line = sizeof(void *) == 8 ? 0x20 : 0x14;
    size_t off_line_breakpoint = sizeof(void *) == 8 ? 0x38 : 0x20;
};

// Discovers TargetLayout for the host AutoHotkey module (Tier 1 -> Tier 2 -> Tier 3).
bool Initialize(const std::wstring &profiles_dir, const pe::Info &pe_info,
                TargetLayout &out_layout, Capabilities &out_caps);

json::Value CapabilitiesToJson(const Capabilities &c);

} // namespace discovery
