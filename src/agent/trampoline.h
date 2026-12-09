// Clean-room x64 & x86 instruction-length decoder and atomic inline hook engine.
// Supports RIP-relative relocation and near-module trampoline allocation.

#pragma once

#include <windows.h>
#include <cstdint>

namespace hook {

struct InlineHook {
    void *target = nullptr;
    void *detour = nullptr;
    void *trampoline = nullptr;
    BYTE orig_bytes[32]{};
    size_t patch_len = 0;
    bool active = false;
};

// Installs an inline hook at `target`, redirecting to `detour`.
// `*orig_out` receives the callable trampoline to invoke original code.
bool Install(void *target, void *detour, void **orig_out, InlineHook &out_hook);

// Atomically restores original prologue bytes (leaves trampoline until Free).
bool Remove(InlineHook &h);

// Decodes the length (in bytes) of one x86/x64 instruction.
// Sets `out_rip_disp_off` (>= 0) if the instruction uses x64 RIP-relative ModRM,
// or `out_rel_branch_off` (>= 0) with `out_rel_size` (1 or 4) for relative CALL/JMP/Jcc.
int DecodeInsn(const BYTE *code, bool is64,
               int *out_rip_disp_off = nullptr,
               int *out_rel_branch_off = nullptr,
               int *out_rel_size = nullptr);

} // namespace hook
