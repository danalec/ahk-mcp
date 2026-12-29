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

bool Install(void *target, void *detour, void **orig_out, InlineHook &out_hook);
// Restores original prologue bytes; leaves the trampoline allocated until freed.
bool Remove(InlineHook &h);

// Sets out_rip_disp_off for x64 RIP-relative ModRM, or out_rel_branch_off/out_rel_size for rel CALL/JMP/Jcc.
int DecodeInsn(const BYTE *code, bool is64,
               int *out_rip_disp_off = nullptr,
               int *out_rel_branch_off = nullptr,
               int *out_rel_size = nullptr);

} // namespace hook
